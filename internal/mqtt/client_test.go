package mqtt

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"errors"
	"io"
	"math/big"
	"net"
	"sync"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/eclipse/paho.mqtt.golang/packets"
)

func broker(t *testing.T, serve func(net.Conn) error) (Options, <-chan error) {
	t.Helper()
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	template := &x509.Certificate{SerialNumber: big.NewInt(1), Subject: pkix.Name{CommonName: "loopback-test"},
		NotBefore: time.Now().Add(-time.Hour), NotAfter: time.Now().Add(time.Hour), IsCA: true,
		BasicConstraintsValid: true, KeyUsage: x509.KeyUsageCertSign | x509.KeyUsageDigitalSignature,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth}, IPAddresses: []net.IP{net.ParseIP("127.0.0.1")}}
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		t.Fatal(err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatal(err)
	}
	roots := x509.NewCertPool()
	roots.AddCert(cert)
	listener, err := tls.Listen("tcp", "127.0.0.1:0", &tls.Config{MinVersion: tls.VersionTLS12,
		Certificates: []tls.Certificate{{Certificate: [][]byte{der}, PrivateKey: key}}})
	if err != nil {
		t.Fatal(err)
	}
	done := make(chan error, 1)
	var mu sync.Mutex
	var active net.Conn
	go func() {
		conn, err := listener.Accept()
		if err != nil {
			done <- err
			return
		}
		mu.Lock()
		active = conn
		mu.Unlock()
		defer conn.Close()
		conn.SetDeadline(time.Now().Add(5 * time.Second))
		done <- serve(conn)
	}()
	t.Cleanup(func() {
		listener.Close()
		mu.Lock()
		if active != nil {
			active.Close()
		}
		mu.Unlock()
	})
	return Options{Broker: "ssl://" + listener.Addr().String(), DeviceID: "test-device",
		Secret: "fictional-test-secret", RootCAs: roots}, done
}
func handshake(conn net.Conn, grants ...byte) error {
	p, err := packets.ReadPacket(conn)
	if err != nil {
		return err
	}
	connect, ok := p.(*packets.ConnectPacket)
	if !ok || connect.ClientIdentifier != "test-device" || connect.Username != "test-device" ||
		string(connect.Password) != "fictional-test-secret" || connect.Keepalive != 40 ||
		connect.ProtocolVersion != 4 || connect.CleanSession {
		return errors.New("invalid CONNECT identity, protocol, keepalive or session")
	}
	ack := packets.NewControlPacket(packets.Connack).(*packets.ConnackPacket)
	if err := ack.Write(conn); err != nil {
		return err
	}
	p, err = packets.ReadPacket(conn)
	if err != nil {
		return err
	}
	sub, ok := p.(*packets.SubscribePacket)
	if !ok || len(sub.Topics) != 2 {
		return errors.New("expected two subscriptions")
	}
	topics := cubee.DeviceTopics("test-device")
	found := map[string]bool{}
	for i, topic := range sub.Topics {
		if (topic != topics.Command && topic != topics.Response) || sub.Qoss[i] != 1 {
			return errors.New("unexpected topic or QoS")
		}
		found[topic] = true
	}
	if len(found) != 2 {
		return errors.New("missing subscription")
	}
	response := packets.NewControlPacket(packets.Suback).(*packets.SubackPacket)
	response.MessageID = sub.MessageID
	response.ReturnCodes = grants
	return response.Write(conn)
}
func send(conn net.Conn, id uint16, topic string, payload []byte) error {
	p := packets.NewControlPacket(packets.Publish).(*packets.PublishPacket)
	p.Qos = 1
	p.MessageID = id
	p.TopicName = topic
	p.Payload = payload
	return p.Write(conn)
}
func newConnected(t *testing.T, options Options) Client {
	t.Helper()
	client, err := New(options)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { client.Close() })
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	if err := client.Connect(ctx); err != nil {
		t.Fatal(err)
	}
	return client
}

func TestTLSSubscriptionsAndPublish(t *testing.T) {
	topics := cubee.DeviceTopics("test-device")
	options, done := broker(t, func(conn net.Conn) error {
		if err := handshake(conn, 1, 1); err != nil {
			return err
		}
		packet, err := packets.ReadPacket(conn)
		if err != nil {
			return err
		}
		pub, ok := packet.(*packets.PublishPacket)
		if !ok || pub.TopicName != topics.Request || pub.Qos != 1 || pub.Retain || string(pub.Payload) != `{"test":true}` {
			return errors.New("unexpected outgoing publication")
		}
		ack := packets.NewControlPacket(packets.Puback).(*packets.PubackPacket)
		ack.MessageID = pub.MessageID
		if err := ack.Write(conn); err != nil {
			return err
		}
		if err := send(conn, 7, topics.Response, []byte(`{"fixture":true}`)); err != nil {
			return err
		}
		packet, err = packets.ReadPacket(conn)
		if err != nil {
			return err
		}
		incoming, ok := packet.(*packets.PubackPacket)
		if !ok || incoming.MessageID != 7 {
			return errors.New("missing inbound transport acknowledgment")
		}
		return nil
	})
	client := newConnected(t, options)
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	if err := client.Publish(ctx, Message{Topic: topics.Request, Payload: []byte(`{"test":true}`), QoS: 1}); err != nil {
		t.Fatal(err)
	}
	select {
	case m := <-client.Messages():
		if m.Topic != topics.Response || string(m.Payload) != `{"fixture":true}` {
			t.Fatal("incorrect delivered message")
		}
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
}

func TestSubscriptionFailure(t *testing.T) {
	options, _ := broker(t, func(conn net.Conn) error { return handshake(conn, 1, 128) })
	client, err := New(options)
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()
	if err := client.Connect(context.Background()); err == nil {
		t.Fatal("ready after rejected subscription")
	}
}
func TestAuthenticationFailure(t *testing.T) {
	options, _ := broker(t, func(conn net.Conn) error {
		if _, err := packets.ReadPacket(conn); err != nil {
			return err
		}
		ack := packets.NewControlPacket(packets.Connack).(*packets.ConnackPacket)
		ack.ReturnCode = 5
		return ack.Write(conn)
	})
	client, err := New(options)
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()
	if err := client.Connect(context.Background()); !errors.Is(err, ErrAuthentication) {
		t.Fatalf("wrong authentication result: %v", err)
	}
}
func TestUntrustedTLSIsRejected(t *testing.T) {
	options, _ := broker(t, func(conn net.Conn) error { _, err := packets.ReadPacket(conn); return err })
	options.RootCAs = x509.NewCertPool()
	client, err := New(options)
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()
	if err := client.Connect(context.Background()); err == nil {
		t.Fatal("accepted untrusted TLS")
	}
}
func TestTLSHostnameIsChecked(t *testing.T) {
	options, _ := broker(t, func(conn net.Conn) error { _, err := packets.ReadPacket(conn); return err })
	_, port, _ := net.SplitHostPort(options.Broker[len("ssl://"):])
	options.Broker = "ssl://localhost:" + port // Certificate is for the IP only.
	client, err := New(options)
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()
	if err := client.Connect(context.Background()); err == nil {
		t.Fatal("accepted wrong TLS hostname")
	}
}
func TestInboxOverflowDisconnects(t *testing.T) {
	release := make(chan struct{})
	options, _ := broker(t, func(conn net.Conn) error {
		if err := handshake(conn, 1, 1); err != nil {
			return err
		}
		select {
		case <-release:
		case <-time.After(3 * time.Second):
			return errors.New("test gate timed out")
		}
		for i := uint16(1); i <= 2; i++ {
			if err := send(conn, i, cubee.DeviceTopics("test-device").Command, []byte(`{}`)); err != nil {
				return err
			}
		}
		_, err := packets.ReadPacket(conn)
		return err
	})
	options.InboxCapacity = 1
	connection := newConnected(t, options)
	close(release)
	select {
	case err := <-connection.Errors():
		if !errors.Is(err, ErrInboxFull) {
			t.Fatal(err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("overflow did not close connection")
	}
	if len(connection.(*client).inbox) > 1 {
		t.Fatal("inbox grew beyond capacity")
	}
}
func TestPacketLimitBeforeBody(t *testing.T) {
	reader, writer := net.Pipe()
	defer reader.Close()
	go func() { defer writer.Close(); writer.Write([]byte{0x32, 0xff, 0xff, 0x01}) }()
	conn := packetConn{Conn: reader}
	reader.SetReadDeadline(time.Now().Add(time.Second))
	data, err := io.ReadAll(&conn)
	if !errors.Is(err, ErrPacketTooLarge) || len(data) != 0 {
		t.Fatalf("oversized header was admitted: bytes=%d err=%v", len(data), err)
	}
}
func TestFourInFlightLimit(t *testing.T) {
	admitted := make(chan struct{}, 4)
	release := make(chan struct{})
	options, done := broker(t, func(conn net.Conn) error {
		if err := handshake(conn, 1, 1); err != nil {
			return err
		}
		var ids []uint16
		for i := 0; i < 4; i++ {
			packet, err := packets.ReadPacket(conn)
			if err != nil {
				return err
			}
			pub, ok := packet.(*packets.PublishPacket)
			if !ok {
				return errors.New("expected publish")
			}
			ids = append(ids, pub.MessageID)
			admitted <- struct{}{}
		}
		select {
		case <-release:
		case <-time.After(3 * time.Second):
			return errors.New("test gate timed out")
		}
		for _, id := range ids {
			ack := packets.NewControlPacket(packets.Puback).(*packets.PubackPacket)
			ack.MessageID = id
			if err := ack.Write(conn); err != nil {
				return err
			}
		}
		return nil
	})
	client := newConnected(t, options)
	completed := make(chan error, 4)
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	for i := 0; i < 4; i++ {
		go func() {
			completed <- client.Publish(ctx, Message{Topic: cubee.DeviceTopics("test-device").Request, Payload: []byte(`{}`), QoS: 1})
		}()
	}
	for i := 0; i < 4; i++ {
		select {
		case <-admitted:
		case <-ctx.Done():
			t.Fatal(ctx.Err())
		}
	}
	blocked, stop := context.WithCancel(context.Background())
	stop()
	if err := client.Publish(blocked, Message{Topic: cubee.DeviceTopics("test-device").Request, Payload: []byte(`{}`), QoS: 1}); !errors.Is(err, context.Canceled) {
		t.Fatalf("fifth publication escaped gate: %v", err)
	}
	close(release)
	for i := 0; i < 4; i++ {
		select {
		case err := <-completed:
			if err != nil {
				t.Fatal(err)
			}
		case <-ctx.Done():
			t.Fatal(ctx.Err())
		}
	}
	if err := <-done; err != nil {
		t.Fatal(err)
	}
}
func TestRejectUnsafeOptions(t *testing.T) {
	for _, uri := range []string{"tcp://example.invalid:1883", "ssl://user:secret@example.invalid:8883", "ssl://example.invalid:8883/path", "ssl://example.invalid"} {
		_, err := New(Options{Broker: uri, DeviceID: "test-device", Secret: "fictional"})
		if err == nil {
			t.Fatal("accepted unsafe broker")
		}
	}
	_, err := New(Options{Broker: "ssl://example.invalid:8883", DeviceID: "test-device", Secret: "fictional", Topics: cubee.DeviceTopics("another")})
	if err == nil {
		t.Fatal("accepted another device's topics")
	}
}

func TestPublishCancellationClosesConnection(t *testing.T) {
	received := make(chan struct{})
	options, done := broker(t, func(conn net.Conn) error {
		if err := handshake(conn, 1, 1); err != nil {
			return err
		}
		if _, err := packets.ReadPacket(conn); err != nil {
			return err
		}
		close(received)
		// Deliberately withhold PUBACK. Cancellation must abort this socket.
		_, err := packets.ReadPacket(conn)
		if err == nil {
			return errors.New("expected closed socket")
		}
		return nil
	})
	connection := newConnected(t, options)
	ctx, cancel := context.WithCancel(context.Background())
	complete := make(chan error, 1)
	go func() {
		complete <- connection.Publish(ctx, Message{
			Topic: cubee.DeviceTopics("test-device").Request, Payload: []byte(`{}`), QoS: 1,
		})
	}()
	select {
	case <-received:
	case <-time.After(time.Second):
		t.Fatal("publication not sent")
	}
	cancel()
	select {
	case err := <-complete:
		if !errors.Is(err, context.Canceled) {
			t.Fatalf("wrong cancellation: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("publication did not stop")
	}
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(time.Second):
		t.Fatal("socket not closed")
	}
}
