// 本机 TLS/MQTT 测试使用临时证书与 loopback 端口。
// 不连接配置中的真实 broker，不使用真实设备密钥。
// 服务端按 MQTT 包交互，覆盖确认、拒绝、超时与连接回收。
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

// broker 创建只接纳一条连接的本机 TLS 测试服务。
// 证书仅对 127.0.0.1 有效，并只加入本用例信任池。
// 监听端口由系统临时分配，避免固定端口冲突。
// 服务端读写总预算五秒。
// 连接与监听器均注册测试结束清理。
// active 由互斥锁保护，避免清理与 Accept 竞争。
func broker(t *testing.T, serve func(net.Conn) error) (Options, <-chan error) {
	t.Helper()
	// 每次生成独立测试密钥。
	// 不会借用机器或设备证书。
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	// 临时证书短期有效，不写入系统证书目录。
	// 只授权服务端用途，SAN 绑定本机 IP。
	template := &x509.Certificate{SerialNumber: big.NewInt(1), Subject: pkix.Name{CommonName: "loopback-test"},
		NotBefore: time.Now().Add(-time.Hour), NotAfter: time.Now().Add(time.Hour), IsCA: true,
		BasicConstraintsValid: true, KeyUsage: x509.KeyUsageCertSign | x509.KeyUsageDigitalSignature,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth}, IPAddresses: []net.IP{net.ParseIP("127.0.0.1")}}
	// 自签证书只服务本机用例。
	// 不是生产信任设置。
	der, err := x509.CreateCertificate(rand.Reader, template, template, &key.PublicKey, key)
	if err != nil {
		t.Fatal(err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		t.Fatal(err)
	}
	// 每用例独立信任池，避免受开发机现有根证书影响。
	roots := x509.NewCertPool()
	roots.AddCert(cert)
	listener, err := tls.Listen("tcp", "127.0.0.1:0", &tls.Config{MinVersion: tls.VersionTLS12,
		Certificates: []tls.Certificate{{Certificate: [][]byte{der}, PrivateKey: key}}})
	if err != nil {
		t.Fatal(err)
	}
	// 完成通道留一个槽位，清理时不阻塞服务端退出。
	done := make(chan error, 1)
	var mu sync.Mutex
	// 记录真实已接入连接，断言提前失败时也能释放。
	var active net.Conn
	// 服务端单任务拥有一条连接。
	// 结果写入有缓冲完成通道。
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
		// 服务端也要有截止时间。
		// 客户端出错不能让测试后台永久读包。
		conn.SetDeadline(time.Now().Add(5 * time.Second))
		done <- serve(conn)
	}()
	// 先关闭监听解除 Accept，再在锁内关闭已接受连接。
	// 测试失败不应遗留后台网络任务。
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

// handshake 校验正式 MQTT CONNECT 和双 Topic 订阅。
// 设备 ID 同时用作 ClientID 与用户名。
// 密码为固定虚构数据，协议版本、保活和持久会话均需匹配。
// 命令与响应必须各订阅一次，QoS 都为 1。
// grants 控制 SUBACK 返回值，可注入订阅拒绝。
func handshake(conn net.Conn, grants ...byte) error {
	p, err := packets.ReadPacket(conn)
	if err != nil {
		return err
	}
	// 检查实际线上 CONNECT 字段，不能只相信客户端配置。
	connect, ok := p.(*packets.ConnectPacket)
	if !ok || connect.ClientIdentifier != "test-device" || connect.Username != "test-device" ||
		string(connect.Password) != "fictional-test-secret" || connect.Keepalive != 40 ||
		connect.ProtocolVersion != 4 || connect.CleanSession {
		return errors.New("invalid CONNECT identity, protocol, keepalive or session")
	}
	// 只有 CONNECT 全部符合约定才确认。
	// 认证字段错误应直接结束用例。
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
	// 集合去重保证两个不同必需 Topic 都已出现。
	// 只检查订阅条数会漏掉重复订阅。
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
	// SUBACK 必须沿用订阅包 ID。
	// 否则不能代表该订阅完成。
	response.MessageID = sub.MessageID
	// 按用例返回获准 QoS 或拒绝码，覆盖服务端降级。
	response.ReturnCodes = grants
	return response.Write(conn)
}

// send 向客户端发送指定 ID 的 QoS 1 测试包。
// 消息 Topic 与载荷由用例明确给定。
// 实际写入走 MQTT 包编码器，验证传输路径而非直接调用回调。
func send(conn net.Conn, id uint16, topic string, payload []byte) error {
	p := packets.NewControlPacket(packets.Publish).(*packets.PublishPacket)
	p.Qos = 1
	// 用例明确控制入站消息身份。
	// 用于核对对应传输 ACK。
	p.MessageID = id
	p.TopicName = topic
	p.Payload = payload
	return p.Write(conn)
}

// newConnected 创建并连接待测客户端。
// 两秒上下文限制握手与订阅等待。
// 客户端无论断言成功或失败都会关闭。
// 返回前 Connect 必须成功完成。
func newConnected(t *testing.T, options Options) Client {
	t.Helper()
	client, err := New(options)
	if err != nil {
		t.Fatal(err)
	}
	// 清理登记在网络操作前。
	// 握手失败也会关闭实例。
	t.Cleanup(func() { client.Close() })
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	if err := client.Connect(ctx); err != nil {
		t.Fatal(err)
	}
	return client
}

// TestTLSSubscriptionsAndPublish 验证收发完整流程。
// 先完成 TLS、认证与两个订阅。
// 客户端发布必须是 QoS 1 且非 retained。
// 服务端收到后返回同 ID 的 PUBACK。
// 入站消息被应用接纳后也须收到 PUBACK。
// 两方向都使用实际本机 socket。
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
		// 检查设备出站方向、载荷及非 retained 属性。
		pub, ok := packet.(*packets.PublishPacket)
		if !ok || pub.TopicName != topics.Request || pub.Qos != 1 || pub.Retain || string(pub.Payload) != `{"test":true}` {
			return errors.New("unexpected outgoing publication")
		}
		ack := packets.NewControlPacket(packets.Puback).(*packets.PubackPacket)
		// PUBACK 使用对应发布的包 ID，避免错误关联。
		// 该确认只代表传输接收，不是业务 DONE。
		ack.MessageID = pub.MessageID
		if err := ack.Write(conn); err != nil {
			return err
		}
		// 反向发送响应后等待客户端的传输确认。
		// 应用仍须通过 Messages 实际拿到消息。
		if err := send(conn, 7, topics.Response, []byte(`{"fixture":true}`)); err != nil {
			return err
		}
		packet, err = packets.ReadPacket(conn)
		if err != nil {
			return err
		}
		// 核对入站确认 ID，防止把其他控制包当成功。
		// 以包 ID 匹配入站确认。
		// 不能接受无关 PUBACK。
		incoming, ok := packet.(*packets.PubackPacket)
		if !ok || incoming.MessageID != 7 {
			return errors.New("missing inbound transport acknowledgment")
		}
		return nil
	})
	// 服务端先准备完成再发起客户端连接。
	// 避免端口监听时序影响断言。
	client := newConnected(t, options)
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	// Publish 等到服务端 PUBACK。
	// 返回值不以本机写入成功代替。
	if err := client.Publish(ctx, Message{Topic: topics.Request, Payload: []byte(`{"test":true}`), QoS: 1}); err != nil {
		t.Fatal(err)
	}
	// 消费实际收件箱，检验 Topic 与拥有的载荷。
	// 等待同时受测试上下文限制。
	select {
	case m := <-client.Messages():
		if m.Topic != topics.Response || string(m.Payload) != `{"fixture":true}` {
			t.Fatal("incorrect delivered message")
		}
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
	// 确认服务端最后的 ACK 检查也通过。
	// 不能应用拿到消息就提前结束测试。
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
}

// TestSubscriptionFailure 注入一个拒绝的订阅结果。
// 成功认证不能掩盖 SUBACK 失败。
// 任一必需 Topic 未获准就不能 ready。
// 连接必须明确返回失败。
func TestSubscriptionFailure(t *testing.T) {
	options, _ := broker(t, func(conn net.Conn) error { return handshake(conn, 1, 128) })
	client, err := New(options)
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()
	// 一个 Topic 被拒绝就整体失败。
	// 不能只检查另一个订阅成功。
	if err := client.Connect(context.Background()); err == nil {
		t.Fatal("ready after rejected subscription")
	}
}

// TestAuthenticationFailure 注入 broker 权限拒绝。
// 连接收到 CONNACK 返回码 5。
// 必须映射成可分类的 ErrAuthentication。
// 外层可据此停止无意义重连。
func TestAuthenticationFailure(t *testing.T) {
	options, _ := broker(t, func(conn net.Conn) error {
		if _, err := packets.ReadPacket(conn); err != nil {
			return err
		}
		ack := packets.NewControlPacket(packets.Connack).(*packets.ConnackPacket)
		// broker 明确拒绝权限。
		// 与 TCP 断网的错误类别不同。
		ack.ReturnCode = 5
		return ack.Write(conn)
	})
	client, err := New(options)
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()
	// 断言可供 errors.Is 分类。
	// 不依赖错误文本字符串。
	if err := client.Connect(context.Background()); !errors.Is(err, ErrAuthentication) {
		t.Fatalf("wrong authentication result: %v", err)
	}
}

// TestUntrustedTLSIsRejected 使用空信任池。
// 服务端证书格式合法但没有受信任根。
// 连接必须在 TLS 校验处失败。
// 不能通过关闭验证绕过私有 CA 配置。
func TestUntrustedTLSIsRejected(t *testing.T) {
	options, _ := broker(t, func(conn net.Conn) error { _, err := packets.ReadPacket(conn); return err })
	// 替换信任池但保留服务端配置，单独隔离根证书失败。
	options.RootCAs = x509.NewCertPool()
	client, err := New(options)
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()
	// 无受信任根时不能完成认证。
	// 配置正确设备身份也不能绕过 TLS。
	if err := client.Connect(context.Background()); err == nil {
		t.Fatal("accepted untrusted TLS")
	}
}

// TestTLSHostnameIsChecked 验证证书身份匹配。
// 信任根保持有效，只把连接主机改成 localhost。
// 证书只含 IP，不含该主机名。
// 因此连接仍必须失败。
func TestTLSHostnameIsChecked(t *testing.T) {
	options, _ := broker(t, func(conn net.Conn) error { _, err := packets.ReadPacket(conn); return err })
	// 保留同一服务端口，仅改变 TLS 主机名。
	_, port, _ := net.SplitHostPort(options.Broker[len("ssl://"):])
	options.Broker = "ssl://localhost:" + port // Certificate is for the IP only.
	client, err := New(options)
	if err != nil {
		t.Fatal(err)
	}
	defer client.Close()
	// 根证书可信仍须检查服务名。
	// 二者是独立认证条件。
	if err := client.Connect(context.Background()); err == nil {
		t.Fatal("accepted wrong TLS hostname")
	}
}

// TestInboxOverflowDisconnects 验证收件箱背压。
// 容量设为一，握手后连续发送两条命令。
// 无人消费时第二条触发 ErrInboxFull。
// 队列不能扩容，也不能静默丢消息后继续连接。
// 门闩保证超载只发生在连接就绪之后。
func TestInboxOverflowDisconnects(t *testing.T) {
	// 门闩只负责测试时序，不扩展客户端队列。
	// 收到握手成功后才让服务端发送超载输入。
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
		// 连续发送两条独立包身份。
		// 第一条占满队列，第二条制造背压。
		for i := uint16(1); i <= 2; i++ {
			if err := send(conn, i, cubee.DeviceTopics("test-device").Command, []byte(`{}`)); err != nil {
				return err
			}
		}
		_, err := packets.ReadPacket(conn)
		return err
	})
	// 一个槽位已满时第二条不能再确认并丢弃。
	// 错误触发断开，broker 才有机会重投。
	options.InboxCapacity = 1
	connection := newConnected(t, options)
	// 握手完成后放行服务端，使超载发生在正常收包阶段。
	// 客户端此时已完成两个订阅。
	// 避免把握手阶段失败误认为溢出。
	close(release)
	// 原因须明确为收件箱满。
	// 任意握手失败不能冒充正确背压。
	select {
	case err := <-connection.Errors():
		if !errors.Is(err, ErrInboxFull) {
			t.Fatal(err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("overflow did not close connection")
	}
	// 检查队列实际长度仍受限。
	// 仅收到错误不足以证明未扩容。
	if len(connection.(*client).inbox) > 1 {
		t.Fatal("inbox grew beyond capacity")
	}
}

// TestPacketLimitBeforeBody 只发送超大包的固定头。
// 不发送正文也必须识别长度超限。
// 交给上层的头字节数必须为零。
// 验证拦截发生在 SDK 分配正文之前。
func TestPacketLimitBeforeBody(t *testing.T) {
	// 内存管道只需要固定头，不产生巨大正文缓冲。
	reader, writer := net.Pipe()
	defer reader.Close()
	// 发送者只给出声明超大长度的头。
	// 不分配或传输对应正文。
	go func() { defer writer.Close(); writer.Write([]byte{0x32, 0xff, 0xff, 0x01}) }()
	conn := packetConn{Conn: reader}
	// 即使长度拦截失效，用例也会有界结束。
	// 错误类型必须仍是超长包。
	reader.SetReadDeadline(time.Now().Add(time.Second))
	// 读取输出必须为空，头部也不能提前交给解包库。
	data, err := io.ReadAll(&conn)
	// 零字节交付前就要拒绝。
	// 头已放行会让 SDK 先分配正文。
	if !errors.Is(err, ErrPacketTooLarge) || len(data) != 0 {
		t.Fatalf("oversized header was admitted: bytes=%d err=%v", len(data), err)
	}
}

// TestFourInFlightLimit 验证四个并发发布槽位。
// 服务端先接收四条但暂不返回 PUBACK。
// 第五次使用已取消上下文，必须被槽位门闩挡住。
// 释放服务端后，四个原请求都应正常完成。
// 固定通道协调次序，避免依赖任意 sleep。
func TestFourInFlightLimit(t *testing.T) {
	// 每收到一条实际发布就通知用例，确保四个槽位确实被占用。
	admitted := make(chan struct{}, 4)
	release := make(chan struct{})
	options, done := broker(t, func(conn net.Conn) error {
		if err := handshake(conn, 1, 1); err != nil {
			return err
		}
		// 先保存四个在途包身份，再统一放行确认。
		// 不能自动确认，否则无法可靠制造满槽位。
		var ids []uint16
		// 服务端先收齐四条在途请求。
		// 此时尚未发送任何 PUBACK。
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
		// 解除门闩后逐个确认原包身份。
		// 完成顺序不会改变请求归属。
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
	// 完成通道与并发数一致，不让测试 goroutine 卡在结果投递。
	completed := make(chan error, 4)
	// 四个调用共用有限测试预算。
	// 失败时也不遗留永久等待。
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	// 四个调用并发占用传输槽位。
	// 结果通道容量与调用数一致。
	for i := 0; i < 4; i++ {
		go func() {
			completed <- client.Publish(ctx, Message{Topic: cubee.DeviceTopics("test-device").Request, Payload: []byte(`{}`), QoS: 1})
		}()
	}
	// 等待四条都实际抵达 broker。
	// 不能仅凭 goroutine 已创建判断满槽位。
	for i := 0; i < 4; i++ {
		select {
		case <-admitted:
		case <-ctx.Done():
			t.Fatal(ctx.Err())
		}
	}
	// 第五次请求在等待槽位前就取消。
	// 四条原请求没有取消，释放确认后仍须成功。
	blocked, stop := context.WithCancel(context.Background())
	stop()
	if err := client.Publish(blocked, Message{Topic: cubee.DeviceTopics("test-device").Request, Payload: []byte(`{}`), QoS: 1}); !errors.Is(err, context.Canceled) {
		t.Fatalf("fifth publication escaped gate: %v", err)
	}
	// 第五条已被拒绝后才恢复确认。
	// 原来四条仍须全部正常结束。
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
	// 同时核对服务端自身过程。
	// 客户端成功不能掩盖服务端协议错误。
	if err := <-done; err != nil {
		t.Fatal(err)
	}
}

// TestRejectUnsafeOptions 验证连接参数本地拒绝。
// 明文、内嵌密码、额外路径与缺少端口均失败。
// 其他设备的 Topic 同样拒绝。
// 这些输入不能触发网络尝试。
func TestRejectUnsafeOptions(t *testing.T) {
	// 所有非法地址只走构造校验。
	// 无需连接这些示例域名。
	for _, uri := range []string{"tcp://example.invalid:1883", "ssl://user:secret@example.invalid:8883", "ssl://example.invalid:8883/path", "ssl://example.invalid"} {
		_, err := New(Options{Broker: uri, DeviceID: "test-device", Secret: "fictional"})
		if err == nil {
			t.Fatal("accepted unsafe broker")
		}
	}
	// 明确提供其他设备 Topic。
	// 即使 broker 与本机身份合法也应拒绝。
	_, err := New(Options{Broker: "ssl://example.invalid:8883", DeviceID: "test-device", Secret: "fictional", Topics: cubee.DeviceTopics("another")})
	if err == nil {
		t.Fatal("accepted another device's topics")
	}
}

// TestPublishCancellationClosesConnection 验证取消中的 QoS 1 发布。
// 服务端收到消息后故意不返回 PUBACK。
// 取消必须结束调用并关闭实际 socket。
// 服务端观察 EOF 或错误，不能继续等到全局超时。
// 同时核对调用错误与底层连接两个结果。
func TestPublishCancellationClosesConnection(t *testing.T) {
	// 用收到发布作为取消时点，覆盖真正等待 PUBACK 的阶段。
	received := make(chan struct{})
	options, done := broker(t, func(conn net.Conn) error {
		if err := handshake(conn, 1, 1); err != nil {
			return err
		}
		if _, err := packets.ReadPacket(conn); err != nil {
			return err
		}
		// 通知测试端当前包已到达，随后继续等待读取以观测断开。
		// 先收到线上发布再触发取消。
		// 覆盖等待 ACK 阶段。
		close(received)
		// Deliberately withhold PUBACK. Cancellation must abort this socket.
		_, err := packets.ReadPacket(conn)
		if err == nil {
			return errors.New("expected closed socket")
		}
		return nil
	})
	// 使用已通过认证的正常连接。
	// 不让 TLS 故障提前结束取消测试。
	connection := newConnected(t, options)
	ctx, cancel := context.WithCancel(context.Background())
	// 缓冲结果允许后台先退出。
	// 主任务由门闩控制取消时刻。
	complete := make(chan error, 1)
	// 发布在辅助任务等待确认。
	// 主任务观察取消与实际断开。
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
	// 先取消发布调用，再分别核对调用结束与服务端连接关闭。
	// 服务端已确认消息到达后才取消。
	// wait 必须主动关闭底层连接。
	cancel()
	// 核对正确取消原因和及时返回。
	// 任意网络错误不等同于取消通过。
	select {
	case err := <-complete:
		if !errors.Is(err, context.Canceled) {
			t.Fatalf("wrong cancellation: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("publication did not stop")
	}
	// 再核对服务端确实观察到断开。
	// 防止返回错误却遗留网络任务。
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(time.Second):
		t.Fatal("socket not closed")
	}
}
