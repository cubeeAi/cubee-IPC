// Package mqtt 提供一轮连接尝试的有界 TLS MQTT 传输。
// 传输层只确认收件箱接纳，不代表业务已经执行。
// 重连与可靠报告由设备控制层负责，SDK 不建立离线重发队列。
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

// MaxPayload 是协议载荷上限，入站和出站共用 16 KiB 预算。
// 传输包的额外头部空间由 packetConn 另行限制。
const MaxPayload = 16 * 1024

// 哨兵错误供调用方按身份拒绝、关闭、队列溢出和包超限分类处理。
// 错误内容不包含密码、原始报文或认证响应。
var (
	ErrClosed         = errors.New("MQTT connection closed")
	ErrInboxFull      = errors.New("MQTT inbox full")
	ErrAuthentication = errors.New("MQTT authentication refused")
	ErrPacketTooLarge = errors.New("MQTT packet exceeds limit")
)

// Message 表示拥有独立载荷的一条 MQTT 消息。
// 接收者取得 Payload 所有权；发布时传输层会再复制一份。
// 本实现支持 QoS 0 或 1，业务确认不能由 QoS 数值替代。
type Message struct {
	// 完整路由按合同检查。
	Topic   string
	Payload []byte // Owned by the receiver.
	// 本实现上限为 QoS 1。
	QoS byte
}

// Client represents one connection attempt. Create a new client after Close.
// Channel consumers must also select on context cancellation or Errors.
// Client 表示一次连接尝试，不支持 Close 后复用。
// Messages 与 Errors 不通过关闭通道表达结束。
// 消费者必须同时监听上下文或错误，避免永久等候消息。
type Client interface {
	// Connect 完成认证与两个必需订阅。
	Connect(context.Context) error
	// Messages 交付已接纳的独立载荷。
	Messages() <-chan Message
	// Errors 通知故障，调用者同时监听退出。
	Errors() <-chan error
	// Publish 在有限预算内等待传输确认。
	Publish(context.Context, Message) error
	// Close 幂等取消本轮连接与待处理操作。
	Close() error
}

// Options 指定显式配置的 broker、设备身份与资源预算。
// Topics 留空时按身份生成，非空时必须严格属于同一设备。
// RootCAs 为空使用系统信任根，不能关闭证书校验。
type Options struct {
	// 显式 TLS URL，必须含端口。
	Broker string
	// 认证与 Topic 使用同一身份。
	DeviceID string
	// Secret 只在认证时传给 SDK，不用于错误或正常日志。
	Secret string
	// 可省略但不能属于另一设备。
	Topics cubee.Topics
	// InboxCapacity 默认为 8，允许范围为 1 到 64 条。
	InboxCapacity int
	// RootCAs 可指定私有 MQTT 服务的信任池。
	RootCAs *x509.CertPool
}

// client 拥有 SDK 实例、底层连接与本轮任务的停止信号。
// mu 保护连接句柄和连接尝试标记，ready 用原子值跨回调读取。
// done 与 once 保证关闭幂等，slots 限制并发发布为四个。
type client struct {
	options Options
	// SDK 管理 MQTT 编解码与保活。
	transport paho.Client
	// inbox 在 SDK 回调中非阻塞接纳消息，满时断开以等待重投。
	inbox chan Message
	// failures 单槽保存连接故障，避免回调等待上层消费。
	failures chan error
	// slots 限制同时等待发布确认的调用数量。
	slots chan struct{}
	done  chan struct{}
	// life 在关闭时取消仍在进行的拨号与握手。
	life context.Context
	// 关闭时取消底层连接任务。
	cancel context.CancelFunc
	// 保护连接与单次启动状态。
	mu sync.Mutex
	// conn 指向经过包长限制的 TLS 连接，由 mu 保护。
	conn net.Conn
	// started 保证同一实例至多进行一次 Connect。
	started bool
	// 多条清理路径共用幂等关闭。
	once sync.Once
	// ready 仅在认证及两个 QoS 1 订阅全部成功后置真。
	ready atomic.Bool
}

// New 校验显式 TLS 服务地址、身份与有界队列配置。
// 只允许带端口的 ssl/tls URL，禁止 URL 内嵌凭据和额外路径参数。
// 创建客户端不发起连接，所有超时与回调在这里统一配置。
// TLS 至少为 1.2，证书和主机名都保持正常校验。
func New(options Options) (Client, error) {
	if !cubee.ValidDeviceID(options.DeviceID) || options.Secret == "" || len(options.Secret) > 1024 {
		return nil, errors.New("invalid MQTT device identity or secret")
	}
	if len(options.Broker) > 2048 {
		return nil, errors.New("invalid MQTT broker")
	}
	// 服务地址只来自显式配置。
	// 不猜测默认端口或匿名 broker。
	endpoint, err := url.Parse(options.Broker)
	if err != nil || endpoint.Hostname() == "" || endpoint.Port() == "" ||
		(endpoint.Scheme != "ssl" && endpoint.Scheme != "tls") ||
		endpoint.User != nil || endpoint.Path != "" || endpoint.RawQuery != "" || endpoint.Fragment != "" {
		return nil, errors.New("MQTT broker must be a TLS URL with an explicit port and no credentials or path")
	}
	// 显式端口还需限制在有效 TCP 范围。
	// 零端口不能用于连接配置。
	port, err := strconv.Atoi(endpoint.Port())
	if err != nil || port < 1 || port > 65535 {
		return nil, errors.New("invalid MQTT TLS port")
	}
	// 先按身份构造唯一合同 Topic。
	// 调用者不得替换成其他设备路径。
	topics := cubee.DeviceTopics(options.DeviceID)
	if options.Topics != (cubee.Topics{}) && options.Topics != topics {
		return nil, errors.New("MQTT topics must belong to this device")
	}
	options.Topics = topics
	// 零值选择有限默认容量。
	// 不把零解释为无限收件箱。
	if options.InboxCapacity == 0 {
		options.InboxCapacity = 8
	}
	if options.InboxCapacity < 1 || options.InboxCapacity > 64 {
		return nil, errors.New("MQTT inbox capacity must be within 1..64")
	}
	// 连接实例有独立可取消生命周期。
	// Close 可打断尚未完成的拨号。
	life, cancel := context.WithCancel(context.Background())
	c := &client{options: options, inbox: make(chan Message, options.InboxCapacity),
		failures: make(chan error, 1), slots: make(chan struct{}, 4), done: make(chan struct{}),
		life: life, cancel: cancel}
	// 服务主机名同时用于 SNI 与证书身份校验。
	// 同一 TLS 配置在每次底层连接创建时克隆，避免共享修改。
	tlsConfig := &tls.Config{MinVersion: tls.VersionTLS12, ServerName: endpoint.Hostname(), RootCAs: options.RootCAs}
	opts := paho.NewClientOptions().AddBroker(options.Broker).
		SetClientID(options.DeviceID).SetUsername(options.DeviceID).SetPassword(options.Secret).
		SetProtocolVersion(4).SetCleanSession(false).SetAutoReconnect(false).SetConnectRetry(false).
		SetKeepAlive(40 * time.Second).SetPingTimeout(10 * time.Second).
		SetConnectTimeout(10 * time.Second).SetWriteTimeout(5 * time.Second).
		SetTLSConfig(tlsConfig).SetOrderMatters(true).SetAutoAckDisabled(true)
	// 自定义拨号把 TCP 与 TLS 握手绑定到可取消的十秒预算。
	// 成功后包长拦截器先于 SDK 解包，防止超长输入触发库内分配。
	opts.SetCustomOpenConnectionFn(func(uri *url.URL, _ paho.ClientOptions) (net.Conn, error) {
		ctx, cancel := context.WithTimeout(c.life, 10*time.Second)
		defer cancel()
		raw, err := (&net.Dialer{}).DialContext(ctx, "tcp", uri.Host)
		if err != nil {
			return nil, err
		}
		// TLS 建立失败必须关闭已连接 TCP。
		// 不能遗留失败认证的原始 socket。
		secured := tls.Client(raw, tlsConfig.Clone())
		if err := secured.HandshakeContext(ctx); err != nil {
			raw.Close()
			return nil, err
		}
		// 包长拦截位于 TLS 解密之后、SDK 解包之前。
		// 加密传输不替代载荷内存限制。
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
	// 入站只接纳非 retained 的 QoS 1 命令或响应。
	// 载荷必须复制，SDK 原缓冲区的有效期只覆盖回调。
	// 队列接纳成功后才发 PUBACK；满队列则断开，保留 broker 重投机会。
	opts.SetDefaultPublishHandler(func(_ paho.Client, m paho.Message) {
		if m.Retained() || m.Qos() != 1 ||
			(m.Topic() != topics.Command && m.Topic() != topics.Response) || len(m.Payload()) > MaxPayload {
			c.fail(errors.New("invalid MQTT inbound message"))
			return
		}
		// 复制 SDK 载荷取得独立所有权。
		// 回调返回后应用不借用库内缓冲。
		message := Message{Topic: m.Topic(), Payload: append([]byte(nil), m.Payload()...), QoS: m.Qos()}
		select {
		case <-c.done:
		// 有限接纳后才传输确认。
		// 业务执行由消费方稍后完成。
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

// fail 将当前连接标记不可用并投递有限故障通知。
// 关闭底层连接让 SDK 停止收发，避免继续接纳消息。
// 不在错误回调里等待控制循环或业务执行。
func (c *client) fail(err error) {
	// 故障首先撤销发布许可。
	// 并发调用不能继续依赖旧 ready 状态。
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

// wait 等待 SDK 操作令牌，同时监听调用预算与实例关闭。
// 调用超时时关闭整轮连接，防止超时操作在后台继续影响后续状态。
// 令牌完成只返回该传输操作的结果。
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

// Connect 完成认证和命令、响应两个订阅后才开放发布。
// 整个过程受父上下文与十五秒连接预算约束。
// 明确的用户名或权限拒绝映射为 ErrAuthentication。
// 任一步失败都会关闭本实例，重试应创建新客户端。
func (c *client) Connect(parent context.Context) error {
	c.mu.Lock()
	if c.started {
		c.mu.Unlock()
		return errors.New("MQTT connection attempt already used")
	}
	// 连接尝试身份只使用一次。
	// 失败重试由外层创建新实例。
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
	// 认证完成后显式订阅两个必需入口。
	// 未获 SUBACK 前不报告连接就绪。
	subscribed := c.transport.SubscribeMultiple(map[string]byte{
		c.options.Topics.Command: 1, c.options.Topics.Response: 1,
	}, nil)
	if err := c.wait(ctx, subscribed); err != nil {
		c.Close()
		return fmt.Errorf("MQTT subscribe: %w", err)
	}
	// SUBACK 成功还不够，两个 Topic 必须都获准使用 QoS 1。
	// 任何降级或拒绝都不能把连接标记为 ready。
	result := subscribed.(*paho.SubscribeToken).Result()
	if result[c.options.Topics.Command] != 1 || result[c.options.Topics.Response] != 1 {
		c.Close()
		return errors.New("MQTT broker did not grant both QoS 1 subscriptions")
	}
	c.ready.Store(true)
	return nil
}

// LocalIP 返回本次已建立连接的本地源 IP。设备端用它定位实际出口和多地址网口。
// 只复制公开地址，不对外暴露底层连接，也不为遥测另行拨号。
func (c *client) LocalIP() net.IP {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.conn != nil {
		if addr, ok := c.conn.LocalAddr().(*net.TCPAddr); ok {
			return append(net.IP(nil), addr.IP...)
		}
	}
	return nil
}

// Messages 暴露有界收件箱的只读端。
// 调用者消费载荷后负责其生命周期，且需同时监听退出。
func (c *client) Messages() <-chan Message { return c.inbox }

// Errors 暴露本轮连接的故障通知。
// 通知可能合并，连接关闭后不保证还有新错误入队。
func (c *client) Errors() <-chan error { return c.failures }

// Publish 仅允许本设备拥有的四类出站 Topic。
// 载荷非空且不超过 16 KiB，除普通遥测外必须为 QoS 1。
// 五秒预算包含等待并发槽位与等待传输确认的总时间。
// 载荷会复制，可靠业务重试仍由控制层持有原始报文。
func (c *client) Publish(parent context.Context, m Message) error {
	topics := c.options.Topics
	if m.Topic != topics.Telemetry && m.Topic != topics.CommandAck && m.Topic != topics.Request && m.Topic != topics.Event {
		return errors.New("MQTT publication topic is not owned by device")
	}
	if m.QoS > 1 || len(m.Payload) == 0 || len(m.Payload) > MaxPayload ||
		(m.Topic != topics.Telemetry && m.QoS != 1) {
		return errors.New("invalid MQTT publication")
	}
	// 发布总预算包含排队与等待确认。
	// 不因 SDK 仍在等待就无限延长。
	ctx, cancel := context.WithTimeout(parent, 5*time.Second)
	defer cancel()
	// 发布并发槽位也受同一个总预算约束。
	// 拿到槽位后用 defer 归还，所有错误路径均释放容量。
	select {
	case c.slots <- struct{}{}:
		defer func() { <-c.slots }()
	case <-ctx.Done():
		return ctx.Err()
	case <-c.done:
		return ErrClosed
	}
	// 取到槽位后重新检查连接。
	// 等待期间断开不得继续发新消息。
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

// Close 幂等结束本轮连接并取消所有底层等待。
// 先宣布关闭，再取消拨号和关闭原始 socket，最后通知 SDK 断开。
// 不等待离线报告发送，也不启动自动重连。
func (c *client) Close() error {
	// 关闭逻辑只执行一次。
	// 多个取消或清理路径可安全同时调用。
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
