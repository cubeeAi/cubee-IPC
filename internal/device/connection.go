// 连接诊断与正式控制复用同一组 TLS、身份和 getConfig 校验。
// 诊断单独拥有连接，结束后关闭，不启动摄像头或版本上报。
package device

import (
	"context"
	"crypto/x509"
	"errors"
	"io"
	"os"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
)

// connectionOptions 从配置和环境构造经过认证的 MQTT 参数。
// 密钥只从指定环境变量读取，不从样例或服务端错误中补齐。
// 自定义 CA 最多读取 256 KiB，并且必须含可解析的 PEM 证书。
// 未指定 CA 时保留系统信任库，TLS 校验不会关闭。
func connectionOptions(cfg config.Config) (mqtt.Options, error) {
	// 变量不存在与内容为空都无法进行设备认证。
	// 错误不附带变量内容。
	secret, ok := os.LookupEnv(cfg.MQTT.SecretEnv)
	if !ok || secret == "" {
		return mqtt.Options{}, errors.New("MQTT device secret environment variable is missing")
	}
	// 私有服务可以显式指定 CA；此信任池只用于 MQTT 客户端。
	// 这里不写入系统证书目录，也不改变其他应用的信任范围。
	var roots *x509.CertPool
	if cfg.MQTT.CACertFile != "" {
		// 只读取显式指定的证书文件。
		// 不从网络自动下载未知信任根。
		caFile, err := os.Open(cfg.MQTT.CACertFile)
		if err != nil {
			return mqtt.Options{}, errors.New("cannot read MQTT CA certificate file")
		}
		data, err := io.ReadAll(io.LimitReader(caFile, 256*1024+1))
		// 证书数据复制后及时释放文件句柄。
		caFile.Close()
		if err != nil || len(data) > 256*1024 {
			return mqtt.Options{}, errors.New("cannot read MQTT CA certificate file within budget")
		}
		// 私有 CA 替代本连接信任池。
		// PEM 没有任何可用证书时必须失败。
		roots = x509.NewCertPool()
		if !roots.AppendCertsFromPEM(data) {
			return mqtt.Options{}, errors.New("invalid MQTT CA certificate file")
		}
	}
	return mqtt.Options{Broker: cfg.MQTT.Broker, DeviceID: cfg.DeviceID, Secret: secret, RootCAs: roots}, nil
}

// Probe verifies the configured control endpoint without claiming hardware state.
// It owns exactly one connection, sends no telemetry or media, and always closes.
// Probe 执行一次不额外保活的 MQTT 诊断。
// 返回平台配置只表示认证、订阅与请求响应校验成功。
// 连接创建、关闭及所有失败路径由 ProbeFor 统一管理。
func Probe(parent context.Context, cfg config.Config) (cubee.Configuration, error) {
	return ProbeFor(parent, cfg, 0)
}

// MaxProbeHold 限制诊断连接的最长观察时间。
// 持续观看和正式控制不使用这个诊断预算。
const MaxProbeHold = 10 * time.Minute

// ProbeFor observes the same authenticated connection after getConfig.
// Transport keepalives remain active; no inventory or hardware state is sent.
// ProbeFor 建立独立连接，完成 getConfig 后可继续观察指定时长。
// 总预算为握手及请求预留 30 秒，再加观察时长。
// 调用方取消或传输出错都会提前结束，连接始终关闭。
func ProbeFor(parent context.Context, cfg config.Config, hold time.Duration) (cubee.Configuration, error) {
	if hold < 0 || hold > MaxProbeHold {
		return cubee.Configuration{}, errors.New("MQTT diagnostic hold must be within 0..10m")
	}
	// 诊断预算在所有准备与网络步骤间共用。
	ctx, cancel := context.WithTimeout(parent, 30*time.Second+hold)
	defer cancel()
	// 先检查本地认证和证书，再发起网络连接。
	// 减少配置错误进入长时间握手等待。
	options, err := connectionOptions(cfg)
	if err != nil {
		return cubee.Configuration{}, err
	}
	client, err := mqtt.New(options)
	if err != nil {
		return cubee.Configuration{}, err
	}
	// 成功、取消和错误都结束这条诊断连接。
	defer client.Close()
	// Connect 成功已包含两个正式订阅确认。
	if err = client.Connect(ctx); err != nil {
		return cubee.Configuration{}, err
	}
	return probeConfigFor(ctx, client, cfg.DeviceID, hold)
}

// probeConfig 是不保留观察窗口的协议诊断入口。
// 它接受已建立的客户端，便于使用主机测试替身。
func probeConfig(ctx context.Context, client mqtt.Client, id string) (cubee.Configuration, error) {
	return probeConfigFor(ctx, client, id, 0)
}

// probeConfigFor 发送固定 reqId 的配置请求并等待匹配结果。
// 每 5 秒重试一次，累计最多发送三次。
// 收到其他命令只回复不支持，不执行硬件动作。
// 成功配置只在有观察需求时进入后续连接观察循环。
func probeConfigFor(ctx context.Context, client mqtt.Client, id string, hold time.Duration) (cubee.Configuration, error) {
	// 局部控制器仅承载本次诊断的请求和拒绝确认缓存。
	// 其生命周期不与正式 Run 控制器共享。
	c := controller{id: id, topics: cubee.DeviceTopics(id), ackCache: make(map[string][]byte)}
	// 本次诊断独立请求身份，避免与旧连接关联。
	if err := c.newConfigRequest(); err != nil {
		return cubee.Configuration{}, err
	}
	if err := c.sendConfig(ctx, client); err != nil {
		return cubee.Configuration{}, err
	}
	// 定时器只驱动应用请求重试。
	// MQTT keepalive 由传输层独立处理。
	retry := time.NewTimer(5 * time.Second)
	defer retry.Stop()
	for {
		select {
		case <-ctx.Done():
			return cubee.Configuration{}, ctx.Err()
		// 传输失败立即结束诊断，不能等到窗口结束报告通过。
		case err := <-client.Errors():
			return cubee.Configuration{}, err
		case <-retry.C:
			// 超过重试次数即失败，避免把持续保活误认为请求已成功。
			if c.request.attempts >= 3 {
				return cubee.Configuration{}, errors.New("getConfig diagnostic response timed out")
			}
			if err := c.sendConfig(ctx, client); err != nil {
				return cubee.Configuration{}, err
			}
			// 每次重发后重新计时，始终沿用原请求内容。
			retry.Reset(5 * time.Second)
		case m := <-client.Messages():
			// 入站也需正式协议校验，坏消息不影响已应用配置。
			envelope, err := cubee.DecodeEnvelope(m.Payload)
			if err != nil {
				continue
			}
			// 响应须同时匹配 Topic、reqId 和类型。
			// 业务字段的成功条件继续交给 ConfigResponse 检查。
			if m.Topic == c.topics.Response && envelope.RequestID == c.request.id && envelope.Type == "getConfig" {
				cfg, err := cubee.ConfigResponse(envelope, id, c.request.id)
				// 响应失败时不进入观察。
				// 没有观察需求时立即结束连接。
				if err != nil || hold == 0 {
					return cfg, err
				}
				// 观察只延长该已验证连接的生命周期。
				// 不新建第二条连接来冒充连续稳定。
				return c.observeProbe(ctx, client, cfg, hold)
			}
			if m.Topic == c.topics.Command {
				if err := c.unsupported(ctx, client, envelope); err != nil {
					return cubee.Configuration{}, err
				}
			}
		}
	}
}

// observeProbe 在既有连接上等待观察窗口结束。
// 保活包由 MQTT SDK 发送；诊断本身不产生遥测。
// 观察期间仍消费命令并明确拒绝，防止收件箱被无人处理的消息占满。
func (c *controller) observeProbe(ctx context.Context, client mqtt.Client, cfg cubee.Configuration, hold time.Duration) (cubee.Configuration, error) {
	// 观察计时从 getConfig 成功之后开始。
	// 定时器、父上下文与传输错误中最先到达者决定返回。
	timer := time.NewTimer(hold)
	defer timer.Stop()
	for {
		select {
		case <-ctx.Done():
			return cubee.Configuration{}, ctx.Err()
		case err := <-client.Errors():
			return cubee.Configuration{}, err
		// 只有完整观察窗口结束才返回原平台配置。
		case <-timer.C:
			return cfg, nil
		case m := <-client.Messages():
			// 观察期忽略无关响应，不重新配置或扩大诊断职责。
			if m.Topic != c.topics.Command {
				continue
			}
			envelope, err := cubee.DecodeEnvelope(m.Payload)
			if err == nil {
				if err := c.unsupported(ctx, client, envelope); err != nil {
					return cubee.Configuration{}, err
				}
			}
		}
	}
}
