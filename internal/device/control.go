// 设备控制循环负责网络重连、可靠报告和业务消息分派。
// 可变控制状态集中在本循环，媒体后台通过事件通知变更。
// 失败重试有时间与容量边界，认证或持久化故障会停止控制。
package device

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"math/big"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
)

// 可靠报告同时限制条数、总字节和保存时长。
// 限制针对设备层持有的副本，不依赖 SDK 的离线队列。
const maxReports = 16
const maxReportBytes = 64 * 1024

// 报告过期不再承诺可靠恢复。
const maxReportAge = 24 * time.Hour

var errReportExpired = errors.New("reliable report retention budget expired; control stopped")

// queuedReport 保存一次未成功发送的可靠报告。
// queuedAt 使用本地时间计算保留时长，不改变报文原始身份。
type queuedReport struct {
	mqtt.Message
	// 入队时间独立于消息业务时间。
	queuedAt time.Time
}

// configRequest 保留一次 getConfig 请求的完整报文。
// 重试复用 id 和 body，attempts 统计实际发送次数。
type configRequest struct {
	// 配置操作的稳定请求身份。
	id string
	// 重试保持完整编码字节。
	body []byte
	// 统计实际发送调用次数。
	attempts int
}

// controller 由 Run 的单一控制循环拥有。
// pending 与确认缓存不跨 goroutine 直接修改。
// 直播后台只通过 liveCoordinator 的有界事件通道回传结果。
// 回放沿用相同观看槽，但文件读取和 RTC 发送由自己的控制器拥有。
// MQTT 循环不解析回放逐帧操作，不接触历史媒体载荷。
// 一个连接的退出必须等待观看清理，才能在新连接接纳下一次建会。
type controller struct {
	// live 仅在配置真实媒体执行器后创建。
	live   *liveCoordinator
	id     string
	topics cubee.Topics
	// inventory 是启动前校验过的实际安装清单。
	inventory Inventory
	// bootInfo 在本次进程启动时只读获取，供版本上报复用。
	bootInfo BootInformation
	// interval 初始为默认周期，匹配的 getConfig 才能更新它。
	interval time.Duration
	// 已完成请求置空后忽略迟到配置。
	request *configRequest
	// 待补发报告跨本进程重连保留。
	pending []queuedReport
	// pendingBytes 与 pending 同步维护，约束累计载荷内存。
	pendingBytes int
	// ackCache 缓存不支持命令的原始确认，重复请求保持同一结果。
	ackCache map[string][]byte
	// ackOrder 记录有限缓存的淘汰顺序。
	ackOrder []string
}

// randomDelay 在闭区间内生成抖动，分散设备同时连接或上报。
// 输入必须是非负有序区间；随机源失败向上传递。
// 使用加一后的区间宽度，确保最大端点也可能被选中。
func randomDelay(min, max time.Duration) (time.Duration, error) {
	// 非法范围不能进入随机调度。
	if min < 0 || max < min {
		return 0, errors.New("invalid delay range")
	}
	// 随机源是调度依赖，失败不能退回固定同步启动。
	// 闭区间宽度已校验为有效。
	value, err := rand.Int(rand.Reader, big.NewInt(int64(max-min)+1))
	if err != nil {
		return 0, fmt.Errorf("random schedule: %w", err)
	}
	return min + time.Duration(value.Int64()), nil
}

// pause 等待指定时长，同时响应上下文取消。
// 定时器总会停止，退出不额外等待剩余延迟。
func pause(ctx context.Context, d time.Duration) error {
	timer := time.NewTimer(d)
	defer timer.Stop()
	select {
	// 等待期间取消优先交还调用者。
	// 不执行新的业务副作用。
	case <-ctx.Done():
		return ctx.Err()
	case <-timer.C:
		return nil
	}
}

// backoff 计算重连窗口的指数增长值。
// 从 2 秒开始，较大失败次数固定上限为 120 秒。
// 实际等待还会在窗口后半段加入随机抖动。
func backoff(attempt int) time.Duration {
	// 退避饱和，避免位移越界。
	if attempt >= 6 {
		return 120 * time.Second
	}
	return (2 * time.Second) << attempt
}

// Run 管理设备的完整 MQTT 控制生命周期。
// 网络连接前先校验安装清单、真实启动证据和连接参数。
// 每次重连创建新客户端，旧连接与观看资源先完成回收。
// 父上下文控制退出；身份拒绝、报告过期和日志故障不盲目重试。
func Run(ctx context.Context, cfg config.Config) error {
	// 安装事实是正式模式前提。
	// 无法确定模块版本时禁止上线伪报。
	inv, err := loadInventory(cfg.InstalledInventoryFile)
	if err != nil {
		return err
	}
	// 每个进程捕获一次系统启动证据。
	// 重连复用快照，不生成新的 bootId。
	bootInfo, err := InspectBoot()
	if err != nil {
		return err
	}
	// 提前编码一次，发现报告预算或元数据错误。
	// 本步骤只验证，不向平台发送。
	if _, err := inv.telemetry(bootInfo, time.Now()); err != nil {
		return err
	}
	options, err := connectionOptions(cfg)
	if err != nil {
		return err
	}
	// Validate options before startup jitter or a network attempt.
	check, err := mqtt.New(options)
	if err != nil {
		return err
	}
	// 参数校验对象不建立连接。
	// 及时关闭其生命周期，避免保留无用任务。
	check.Close()
	c := controller{id: cfg.DeviceID, topics: cubee.DeviceTopics(cfg.DeviceID), inventory: inv,
		bootInfo: bootInfo, interval: 60 * time.Second, ackCache: make(map[string][]byte)}
	// 显式配置真实媒体后才接纳相关控制能力。
	// 否则命令走明确不支持路径。
	if cfg.Media.Executable != "" {
		c.live, err = newLiveCoordinator(ctx, cfg)
		if err != nil {
			return err
		}
		// 整个控制器退出时仍收口媒体资源。
		// 不是只在正常断网时才清理。
		defer c.live.close()
	}
	// 启动抖动只在本地前置校验完成后执行。
	// 取消信号可以打断等待，避免关机时仍发起连接。
	delay, err := randomDelay(0, 30*time.Second)
	if err != nil {
		return err
	}
	// 退出信号可打断启动等待。
	if err = pause(ctx, delay); err != nil {
		return err
	}
	// 重连退避状态跨失败连接保留。
	// 短暂连上不能立刻清零。
	attempts := 0
	for {
		if err := ctx.Err(); err != nil {
			return err
		}
		// 连接前检查过期，避免先建立网络再发现不能可靠恢复。
		// 过期状态不得被新报告覆盖。
		if err := c.reportsFresh(); err != nil {
			return err
		}
		client, err := mqtt.New(options)
		if err != nil {
			return err
		}
		err = client.Connect(ctx)
		// 区分握手失败与建立后中断。
		// 只有稳定运行才满足退避重置条件。
		connected := err == nil
		readyAt := time.Now()
		if err == nil {
			// 单连接会话统一消费命令与事件。
			// 返回后不复用该客户端。
			err = c.session(ctx, client)
		}
		// 每轮先关闭 MQTT，再取消当前观看并等待采集资源回收。
		// 清理失败时终止重连，防止两个服务争用同一采集通道。
		client.Close()
		if c.live != nil {
			if cleanup := c.live.controlLost(); cleanup != nil {
				return cleanup
			}
		}
		// 外部退出不继续安排重连。
		// 媒体清理在此前已经执行。
		if ctx.Err() != nil {
			return ctx.Err()
		}
		// 身份、可靠性预算和持久状态故障需要外部修复。
		// 把这些故障当普通断网重连会隐藏无法保证的业务语义。
		if errors.Is(err, mqtt.ErrAuthentication) || errors.Is(err, errReportExpired) || errors.Is(err, errControlState) {
			return err
		}
		// 连接持续稳定两分钟后才重置退避，避免短暂成功造成频繁重试。
		if connected && time.Since(readyAt) >= 120*time.Second {
			attempts = 0
		}
		// 退避先定上限，再选后半段随机时间。
		// 失败计数饱和，避免位移无限增长。
		window := backoff(attempts)
		// 失败计数在退避上限停止增长。
		if attempts < 6 {
			attempts++
		}
		delay, randomErr := randomDelay(window/2, window)
		if randomErr != nil {
			return randomErr
		}
		// 日志只记录上下文错误与延迟。
		// 认证报文和原始消息不得进入输出。
		slog.Warn("MQTT connection unavailable; retry scheduled", "error", err, "delay", delay)
		if err := pause(ctx, delay); err != nil {
			return err
		}
	}
}

// reliable 尝试发送报告，失败时在有限队列保留原始字节。
// 报告入队后仍返回发送错误，让外层进入连接恢复。
// 超出条数或字节预算时明确失败，不静默丢掉旧结果。
func (c *controller) reliable(ctx context.Context, client mqtt.Client, m mqtt.Message) error {
	if err := client.Publish(ctx, m); err != nil {
		if len(c.pending) >= maxReports || c.pendingBytes+len(m.Payload) > maxReportBytes {
			// 容量不足时拒绝继续接单，不能丢弃已保存结果。
			return errors.New("reliable report queue exhausted; no new actions admitted")
		}
		// 保存原消息及入队时刻。
		// 补发不刷新保留期限。
		c.pending = append(c.pending, queuedReport{Message: m, queuedAt: time.Now()})
		// 条数和载荷字节分别核算。
		// 不能用条数上限替代内存预算。
		c.pendingBytes += len(m.Payload)
		return err
	}
	return nil
}

// newConfigRequest 为一次新的 getConfig 操作生成随机 reqId。
// 请求体只构造一次，发送重试不刷新时间或操作身份。
// 只有新操作才替换控制器中的请求记录。
func (c *controller) newConfigRequest() error {
	// 请求身份使用 128 位随机数。
	// 不以易重复的时间戳作为 reqId。
	var identity [16]byte
	if _, err := rand.Read(identity[:]); err != nil {
		return err
	}
	id := hex.EncodeToString(identity[:])
	// 请求不包含设备密码或媒体 Token。
	body, err := json.Marshal(struct {
		SchemaVersion int      `json:"schemaVersion"`
		RequestID     string   `json:"reqId"`
		Type          string   `json:"type"`
		Timestamp     int64    `json:"ts"`
		Payload       struct{} `json:"payload"`
	}{1, id, "getConfig", time.Now().Unix(), struct{}{}})
	if err != nil {
		return err
	}
	// 请求只在完整编码成功后替换。
	// 编码失败保留已有控制状态。
	c.request = &configRequest{id: id, body: body}
	return nil
}

// sendConfig 发送已有配置请求并递增发送次数。
// 即使发布返回错误，本次也已经消耗尝试预算。
// QoS 1 只表示传输可靠性，配置成功仍须等待响应。
func (c *controller) sendConfig(ctx context.Context, client mqtt.Client) error {
	// 发送出错也消耗一次预算。
	c.request.attempts++
	return client.Publish(ctx, mqtt.Message{Topic: c.topics.Request, Payload: c.request.body, QoS: 1})
}

// reportsFresh 检查最老待发报告是否超过 24 小时。
// 队列按入队顺序维护，因此检查首项即可发现过期。
// 过期会停止控制，避免无限保留过时执行结果。
func (c *controller) reportsFresh() error {
	if len(c.pending) > 0 && time.Since(c.pending[0].queuedAt) > maxReportAge {
		// 过期需要外层终止控制。
		return errReportExpired
	}
	return nil
}

// session 处理一次已建立连接上的控制与上报。
// 先恢复持久确认和可靠报告，再请求配置与启动上报计时。
// 所有命令、媒体事件和配置更新在同一个 select 循环处理。
// 传输错误返回外层，由 Run 执行回收和有界重连。
func (c *controller) session(ctx context.Context, client mqtt.Client) error {
	// 每连接恰好一个录像报告发送者；停止后等待清理再建立下一连接。
	reportsCtx, reportsCancel := context.WithCancel(ctx)
	reportsDone := make(chan struct{})
	defer func() { reportsCancel(); <-reportsDone }()
	go func() {
		defer close(reportsDone)
		if c.live != nil {
			c.live.sendRecordingReports(reportsCtx, client)
		}
	}()

	ordinary := &ordinaryTelemetry{}
	if c.live != nil {
		ordinary = &c.live.ordinaryTelemetry
	}
	// 先订阅再采首个基线；若其间有变化，单槽通知会要求重读。
	// 会话退出即关闭监听，离线期间没有旧采样排队，重连重新识别出口。
	network := sessionNetwork(client)
	changes, stopNetwork := network.watch()
	defer stopNetwork()
	ordinary.network = network.snapshot()
	ordinary.lastOrdinary = make(map[string]json.RawMessage)
	for name, value := range ordinary.fields(c.live) {
		data, err := json.Marshal(value)
		if err != nil {
			return err
		}
		ordinary.lastOrdinary[name] = data
	}
	// 先恢复直播业务日志，再发送普通遥测。
	// 恢复失败不能继续接纳新动作。
	if c.live != nil {
		if err := c.live.connected(ctx, client); err != nil {
			return err
		}
	}
	var deletionErrors <-chan error
	if c.live != nil && c.live.deletions != nil {
		// 只在本次 MQTT 连接发送，重连必须等待旧发送者退出。
		deleteCtx, deleteCancel := context.WithCancel(ctx)
		result := make(chan error, 1)
		done := make(chan struct{})
		deletionErrors = result
		go func() {
			defer close(done)
			result <- c.live.deletions.sendPending(deleteCtx, client, c.topics)
		}()
		defer func() { deleteCancel(); <-done }()
	}
	if err := c.reportsFresh(); err != nil {
		return err
	}
	// 按原顺序补发报告；只有发送确认后才释放条目与字节预算。
	// 途中失败保留当前及后续条目，供下一连接继续。
	for len(c.pending) > 0 {
		m := c.pending[0]
		if err := client.Publish(ctx, m.Message); err != nil {
			return err
		}
		c.pending = c.pending[1:]
		// 实际出队后才释放对应字节预算。
		// 未发送项在重连时保持原序。
		c.pendingBytes -= len(m.Payload)
	}
	// 未完成且仍有预算的 getConfig 沿用原 reqId。
	// 完成或用尽预算后才建立新的配置请求。
	if c.request == nil || c.request.attempts >= 3 {
		if err := c.newConfigRequest(); err != nil {
			return err
		}
	}
	if err := c.sendConfig(ctx, client); err != nil {
		return err
	}
	// getConfig 的应用超时独立于 MQTT PUBACK。
	// 发布成功仍须等待正式配置响应。
	retry := time.NewTimer(5 * time.Second)
	defer retry.Stop()
	delay, err := randomDelay(0, 60*time.Second)
	if err != nil {
		return err
	}
	// 首个版本报告在一分钟内随机安排。
	// 后续周期使用平台值的 80% 到 120% 抖动。
	full := time.NewTimer(delay)
	defer full.Stop()
	versionSent := false

	for {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case err := <-client.Errors():
			return err
		case err := <-deletionErrors:
			return err // 传输失败触发重连，卡外原包等待下一连接。
		// 三次尝试耗尽后保留当前或默认周期。
		// 不中断已健康的控制连接。
		case <-retry.C:
			if c.request != nil {
				if c.request.attempts >= 3 {
					slog.Warn("getConfig timed out; keeping current/default interval")
					c.request = nil
				} else {
					if err := c.sendConfig(ctx, client); err != nil {
						return err
					}
					retry.Reset(5 * time.Second)
				}
			}
		// 定时生成本次版本报告。
		// 不把旧报告时间伪装成本次采集时间。
		case <-full.C:
			firstFull := !versionSent
			// 每次连接独立发送完整版本；普通周期不反复发送版本事实。
			if !versionSent {
				data, err := c.inventory.telemetry(c.bootInfo, time.Now())
				if err != nil {
					return err
				}
				if err = c.reliable(ctx, client, mqtt.Message{Topic: c.topics.Telemetry, Payload: data, QoS: 1}); err != nil {
					return err
				}
				versionSent = true
			}
			// 周期全量重读内核和解析器文件；监听丢失也能在既有周期校准。
			ordinary.network = network.snapshot()
			if err := ordinary.publish(ctx, client, c.topics.Telemetry, c.live, true); err != nil {
				return err
			}
			// 在普通快照后通过可靠遥测声明完整文件发送能力，重连后重新发布。
			if firstFull && c.live != nil && c.live.exportAvailable {
				data, err := json.Marshal(struct {
					Schema int   `json:"schemaVersion"`
					TS     int64 `json:"ts"`
					Export int   `json:"recordingExportVersion"`
				}{1, time.Now().Unix(), recordingExportVersion})
				if err != nil {
					return err
				}
				if err := c.reliable(ctx, client, mqtt.Message{Topic: c.topics.Telemetry, Payload: data, QoS: 1}); err != nil {
					return err
				}
			}
			// 每连接只记录一次包含网口快照的全量发送成功，不记录地址、载荷或平台凭据。
			if firstFull && ordinary.network != nil {
				slog.Info("ordinary telemetry published", "network_info", true)
			}
			delay, err := randomDelay(c.interval*8/10, c.interval*12/10)
			if err != nil {
				return err
			}
			// 下一周期从本轮处理完成后计时。
			full.Reset(delay)
		case <-changes:
			// 通知只携带失效信号，读取当下的完整网络属性并与已发值比较。
			ordinary.network = network.snapshot()
			if err := ordinary.publish(ctx, client, c.topics.Telemetry, c.live, false); err != nil {
				return err
			}
		// 后台不直接修改控制状态；事件统一在主循环落盘并回确认。
		case event := <-c.liveEvents():
			if err := c.live.handle(ctx, client, event); err != nil {
				return err
			}
		// 采集故障只取消依赖现场源的直播；回放使用已完成的 TF 片段。
		// playback 是否为空由控制循环冻结，故障回调不能改变观看用途。
		// 摄像头进程停止不等同于历史文件失效，不应因此取消回放。
		// 真实介质丢失由回放读取器在下一次受限读取时报告。
		// 全局 cameraEnabled 关闭仍走许可处理，不经过此故障旁路。
		// 取消只通知当前直播，资源回收与最终确认仍等待 ended 事件。
		// 没有观看时只消费故障通知，不能生成新的业务会话。
		case <-c.mediaFailures():
			if c.live != nil && !c.live.camera.Running() && c.live.watch != nil && c.live.watch.playback == nil {
				c.live.watch.cancel()
			}
		case m := <-client.Messages():
			e, err := cubee.DecodeEnvelope(m.Payload)
			if err != nil {
				continue
			} // Never log raw input or credential payloads.
			// 响应分别投递给封面授权等待者和 getConfig；观看凭据只从 cmd 读取。
			if len(e.MediaConnection) != 0 && m.Topic != c.topics.Command {
				continue
			}
			if m.Topic == c.topics.Response {
				if c.live != nil {
					c.live.resolve(e)
				}
				if c.request == nil {
					continue
				}
				cfg, err := cubee.ConfigResponse(e, c.id, c.request.id)
				if err != nil {
					continue
				}
				// 校验后的平台秒数才转为时长。
				c.interval = time.Duration(cfg.TelemetryIntervalSec) * time.Second
				// 成功应用后结束该请求身份。
				// 迟到重复响应不会再次更改状态。
				c.request = nil
				// 配置成功后撤销重试。
				retry.Stop()
				slog.Info("getConfig applied", "product_key", cfg.ProductKey, "telemetry_interval_sec", cfg.TelemetryIntervalSec)
			} else if m.Topic == c.topics.Command {
				if c.live != nil {
					// 实际能力优先分派给直播协调器。
					handled, err := c.live.command(ctx, client, e)
					if err != nil {
						return err
					}
					if handled {
						continue
					}
				}
				if err := c.unsupported(ctx, client, e); err != nil {
					return err
				}
			}
		}
	}
}

// unsupported 对没有执行器的命令返回明确业务失败。
// 带响应字段的输入不会被作为命令执行或确认。
// 重复 reqId 复用缓存结果，缓存按最多 128 项有界淘汰。
func (c *controller) unsupported(ctx context.Context, client mqtt.Client, e cubee.Envelope) error {
	if e.OK != nil || e.Code != "" || e.Message != "" {
		return nil
	}
	// 不支持命令也保持有限幂等记录。
	// 重复请求不生成新的业务时间。
	data, found := c.ackCache[e.RequestID]
	if !found {
		// No executor exists: never ACCEPTED, DONE, persist target properties,
		// reserve media, reboot, format storage or write hardware.
		code := "UNSUPPORTED"
		// 拒绝路径也检查载荷确实是对象。
		var payload map[string]json.RawMessage
		if err := json.Unmarshal(e.Payload, &payload); err != nil || payload == nil {
			code = "BAD_PAYLOAD"
		}
		var err error
		data, err = json.Marshal(cubee.CommandAck{SchemaVersion: 1, RequestID: e.RequestID,
			OK: false, Code: code, Timestamp: time.Now().Unix()})
		if err != nil {
			return err
		}
		// 缓存只服务无执行器的拒绝结果。
		// 真实动作的幂等保护使用持久日志。
		if len(c.ackOrder) >= 128 {
			delete(c.ackCache, c.ackOrder[0])
			c.ackOrder = c.ackOrder[1:]
		}
		// 保存最终编码后的确认字节，保证重复消息返回同一时间与结果。
		c.ackCache[e.RequestID] = data
		c.ackOrder = append(c.ackOrder, e.RequestID)
	}
	return c.reliable(ctx, client, mqtt.Message{Topic: c.topics.CommandAck, Payload: data, QoS: 1})
}

// liveEvents 提供可选的直播事件源。
// 没有媒体控制器时返回 nil，使对应 select 分支自动禁用。
func (c *controller) liveEvents() <-chan liveEvent {
	if c.live == nil {
		return nil
	}
	// 事件只读端交给主循环消费。
	return c.live.events
}

// mediaFailures 提供可选的真实媒体故障通道。
// nil 通道用于禁用未配置媒体时的 select 分支。
func (c *controller) mediaFailures() <-chan error {
	if c.live == nil {
		return nil
	}
	// 采集故障与 MQTT 错误分开处理。
	return c.live.camera.Errors()
}
