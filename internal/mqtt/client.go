package mqtt

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"fmt"
	"net"
	"net/url"
	"strconv"
	"sync"
	"sync/atomic"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	paho "github.com/eclipse/paho.mqtt.golang"
)

const MaxPayload = 16 * 1024

var (
	ErrClosed         = errors.New("MQTT connection closed")
	ErrInboxFull      = errors.New("MQTT inbox full")
	ErrAuthentication = errors.New("MQTT authentication refused")
	ErrPacketTooLarge = errors.New("MQTT packet exceeds limit")
)

type Message struct {
	Topic   string
	Payload []byte // Owned by the receiver.
	QoS     byte
}

// Client represents one connection attempt. Create a new client after Close.
// Channel consumers must also select on context cancellation or Errors.
type Client interface {
	Connect(context.Context) error
	Messages() <-chan Message
	Errors() <-chan error
	Publish(context.Context, Message) error
	Close() error
}

type Options struct {
	Broker        string
	DeviceID      string
	Secret        string
	Topics        cubee.Topics
	InboxCapacity int
	RootCAs       *x509.CertPool
}

type client struct {
	options   Options
	transport paho.Client
	inbox     chan Message
	failures  chan error
	slots     chan struct{}
	done      chan struct{}
	life      context.Context
	cancel    context.CancelFunc
	mu        sync.Mutex
	conn      net.Conn
	started   bool
	once      sync.Once
	ready     atomic.Bool
}

func New(options Options) (Client, error) {
	if !cubee.ValidDeviceID(options.DeviceID) || options.Secret == "" || len(options.Secret) > 1024 {
		return nil, errors.New("invalid MQTT device identity or secret")
	}
	if len(options.Broker) > 2048 {
		return nil, errors.New("invalid MQTT broker")
	}
	endpoint, err := url.Parse(options.Broker)
	if err != nil || endpoint.Hostname() == "" || endpoint.Port() == "" ||
		(endpoint.Scheme != "ssl" && endpoint.Scheme != "tls") ||
		endpoint.User != nil || endpoint.Path != "" || endpoint.RawQuery != "" || endpoint.Fragment != "" {
		return nil, errors.New("MQTT broker must be a TLS URL with an explicit port and no credentials or path")
	}
	port, err := strconv.Atoi(endpoint.Port())
	if err != nil || port < 1 || port > 65535 {
		return nil, errors.New("invalid MQTT TLS port")
	}
	topics := cubee.DeviceTopics(options.DeviceID)
	if options.Topics != (cubee.Topics{}) && options.Topics != topics {
		return nil, errors.New("MQTT topics must belong to this device")
	}
	options.Topics = topics
	if options.InboxCapacity == 0 {
		options.InboxCapacity = 8
	}
	if options.InboxCapacity < 1 || options.InboxCapacity > 64 {
		return nil, errors.New("MQTT inbox capacity must be within 1..64")
	}
	life, cancel := context.WithCancel(context.Background())
	c := &client{options: options, inbox: make(chan Message, options.InboxCapacity),
		failures: make(chan error, 1), slots: make(chan struct{}, 4), done: make(chan struct{}),
		life: life, cancel: cancel}
	tlsConfig := &tls.Config{MinVersion: tls.VersionTLS12, ServerName: endpoint.Hostname(), RootCAs: options.RootCAs}
	opts := paho.NewClientOptions().AddBroker(options.Broker).
		SetClientID(options.DeviceID).SetUsername(options.DeviceID).SetPassword(options.Secret).
		SetProtocolVersion(4).SetCleanSession(false).SetAutoReconnect(false).SetConnectRetry(false).
		SetKeepAlive(40 * time.Second).SetPingTimeout(10 * time.Second).
		SetConnectTimeout(10 * time.Second).SetWriteTimeout(5 * time.Second).
		SetTLSConfig(tlsConfig).SetOrderMatters(true).SetAutoAckDisabled(true)
	opts.SetCustomOpenConnectionFn(func(uri *url.URL, _ paho.ClientOptions) (net.Conn, error) {
		ctx, cancel := context.WithTimeout(c.life, 10*time.Second)
		defer cancel()
		raw, err := (&net.Dialer{}).DialContext(ctx, "tcp", uri.Host)
		if err != nil {
			return nil, err
		}
		secured := tls.Client(raw, tlsConfig.Clone())
		if err := secured.HandshakeContext(ctx); err != nil {
			raw.Close()
			return nil, err
		}
		bounded := &packetConn{Conn: secured, abort: raw.Close}
		c.mu.Lock()
		select {
		case <-c.done:
			c.mu.Unlock()
			secured.Close()
			return nil, ErrClosed
		default:
			c.conn = bounded
			c.mu.Unlock()
		}
		return bounded, nil
	})
	opts.SetDefaultPublishHandler(func(_ paho.Client, m paho.Message) {
		if m.Retained() || m.Qos() != 1 ||
			(m.Topic() != topics.Command && m.Topic() != topics.Response) || len(m.Payload()) > MaxPayload {
			c.fail(errors.New("invalid MQTT inbound message"))
			return
		}
		message := Message{Topic: m.Topic(), Payload: append([]byte(nil), m.Payload()...), QoS: m.Qos()}
		select {
		case <-c.done:
		case c.inbox <- message:
			m.Ack() // Transport receipt after bounded admission; never a business ACK.
		default:
			c.fail(ErrInboxFull) // No PUBACK: close so the broker can redeliver.
		}
	})
	opts.SetConnectionLostHandler(func(_ paho.Client, _ error) { c.fail(ErrClosed) })
	c.transport = paho.NewClient(opts)
	return c, nil
}

func (c *client) fail(err error) {
	c.ready.Store(false)
	select {
	case c.failures <- err:
	default:
	}
	c.mu.Lock()
	if c.conn != nil {
		c.conn.Close()
	}
	c.mu.Unlock()
}

func (c *client) wait(ctx context.Context, token paho.Token) error {
	select {
	case <-ctx.Done():
		c.Close()
		return ctx.Err()
	case <-c.done:
		return ErrClosed
	case <-token.Done():
		return token.Error()
	}
}

func (c *client) Connect(parent context.Context) error {
	c.mu.Lock()
	if c.started {
		c.mu.Unlock()
		return errors.New("MQTT connection attempt already used")
	}
	c.started = true
	c.mu.Unlock()
	ctx, cancel := context.WithTimeout(parent, 15*time.Second)
	defer cancel()
	token := c.transport.Connect()
	if err := c.wait(ctx, token); err != nil {
		if connect, ok := token.(*paho.ConnectToken); ok &&
			(connect.ReturnCode() == 4 || connect.ReturnCode() == 5) {
			c.Close()
			return ErrAuthentication
		}
		c.Close()
		return fmt.Errorf("MQTT connect: %w", err)
	}
	subscribed := c.transport.SubscribeMultiple(map[string]byte{
		c.options.Topics.Command: 1, c.options.Topics.Response: 1,
	}, nil)
	if err := c.wait(ctx, subscribed); err != nil {
		c.Close()
		return fmt.Errorf("MQTT subscribe: %w", err)
	}
	result := subscribed.(*paho.SubscribeToken).Result()
	if result[c.options.Topics.Command] != 1 || result[c.options.Topics.Response] != 1 {
		c.Close()
		return errors.New("MQTT broker did not grant both QoS 1 subscriptions")
	}
	c.ready.Store(true)
	return nil
}

func (c *client) Messages() <-chan Message { return c.inbox }
func (c *client) Errors() <-chan error     { return c.failures }

func (c *client) Publish(parent context.Context, m Message) error {
	topics := c.options.Topics
	if m.Topic != topics.Telemetry && m.Topic != topics.CommandAck && m.Topic != topics.Request && m.Topic != topics.Event {
		return errors.New("MQTT publication topic is not owned by device")
	}
	if m.QoS > 1 || len(m.Payload) == 0 || len(m.Payload) > MaxPayload ||
		(m.Topic != topics.Telemetry && m.QoS != 1) {
		return errors.New("invalid MQTT publication")
	}
	ctx, cancel := context.WithTimeout(parent, 5*time.Second)
	defer cancel()
	select {
	case c.slots <- struct{}{}:
		defer func() { <-c.slots }()
	case <-ctx.Done():
		return ctx.Err()
	case <-c.done:
		return ErrClosed
	}
	if !c.ready.Load() {
		return ErrClosed
	}
	// No offline publish queue; the control owner retains reliable report bytes.
	token := c.transport.Publish(m.Topic, m.QoS, false, append([]byte(nil), m.Payload...))
	if err := c.wait(ctx, token); err != nil {
		return fmt.Errorf("MQTT publish: %w", err)
	}
	return nil
}

func (c *client) Close() error {
	c.once.Do(func() {
		c.ready.Store(false)
		close(c.done)
		c.cancel()
		c.mu.Lock()
		if c.conn != nil {
			c.conn.Close()
		}
		c.mu.Unlock()
		c.transport.Disconnect(0)
	})
	return nil
}
