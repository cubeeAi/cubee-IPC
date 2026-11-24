// 观看后台依次完成真实采集、平台按次授权、入房和首帧发布。
// 后台拥有传输对象与帧订阅，清理后再通知控制循环释放观看容量。
// 日志只记录阶段与统计，不记录短期凭据和媒体内容。
package device

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"log/slog"
	"strings"
	"sync/atomic"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/rtc"
)

// requestCredentials 为本次 session 请求平台短期发布凭据。
// 单个请求使用一个随机 reqId，最多发送三次且复用同一报文。
// 请求表容量为一，响应还须匹配房间、设备身份与三分钟有效期。
// 返回前总会移除请求表条目，迟到响应无法延长授权生命周期。
func (l *liveCoordinator) requestCredentials(ctx context.Context, client mqtt.Client, session string) (cubee.SessionCredentials, error) {
	// 每次新授权生成独立请求身份。
	// 同次重试继续复用它。
	var random [16]byte
	if _, err := rand.Read(random[:]); err != nil {
		return cubee.SessionCredentials{}, err
	}
	// 请求标识不包含设备密钥。
	// 使用固定长度便于关联响应。
	id := hex.EncodeToString(random[:])
	// 授权请求只携带本次 sessionId。
	// 不通过 MQTT 转发 SDP 或 ICE。
	packet, err := json.Marshal(struct {
		Schema    int    `json:"schemaVersion"`
		ID        string `json:"reqId"`
		Kind      string `json:"type"`
		Timestamp int64  `json:"ts"`
		Payload   struct {
			Session string `json:"sessionId"`
		} `json:"payload"`
	}{1, id, "startLiveSession", time.Now().Unix(), struct {
		Session string `json:"sessionId"`
	}{session}})
	if err != nil {
		return cubee.SessionCredentials{}, err
	}
	// 先登记响应入口，再发 MQTT 请求，避免快速响应先于等待注册。
	// 请求表由主循环与观看后台共享，所有增删都使用同一把锁。
	request := &liveRequest{kind: "startLiveSession", response: make(chan cubee.Envelope, 1)}
	l.requestMu.Lock()
	// 限制同时在途授权为一个。
	// 不能让等待中的短期 Token 请求无限增长。
	credentialPending := false
	for _, pending := range l.requests {
		credentialPending = credentialPending || pending.kind == "startLiveSession"
	}
	if len(l.requests) >= 2 || credentialPending {
		l.requestMu.Unlock()
		return cubee.SessionCredentials{}, errors.New("media credential request capacity exhausted")
	}
	// 完成注册后才发送请求。
	// 锁外网络操作不占用请求表锁。
	l.requests[id] = request
	l.requestMu.Unlock()
	// 成功、拒绝、超时与取消都移除等待身份。
	// 迟到响应随后会被忽略。
	defer func() { l.requestMu.Lock(); delete(l.requests, id); l.requestMu.Unlock() }()
	// 每次等待最多十秒，同时受观看准备上下文限制。
	// 发布失败直接返回，超时重试不会生成新的操作身份。
	for attempt := 0; attempt < 3; attempt++ {
		// QoS 1 成功只代表请求送达。
		// 仍需等待匹配的业务 DONE。
		if err := client.Publish(ctx, mqtt.Message{Topic: l.topics.Request, Payload: packet, QoS: 1}); err != nil {
			return cubee.SessionCredentials{}, err
		}
		// 单轮等待受十秒与准备总预算共同约束。
		// 定时器在提前返回时停止。
		timer := time.NewTimer(10 * time.Second)
		select {
		// 停止观看立即取消取凭据等待。
		// 不为了重试继续占用平台授权资源。
		case <-ctx.Done():
			timer.Stop()
			return cubee.SessionCredentials{}, ctx.Err()
		// 通道内容还要重新检查成功条件。
		// 分派匹配不能替代业务校验。
		case response := <-request.response:
			timer.Stop()
			if response.RequestID != id || response.Type != "startLiveSession" || response.OK == nil || !*response.OK || response.Code != "DONE" {
				return cubee.SessionCredentials{}, errors.New("media admission request refused")
			}
			// 授权载荷严格解码，不接受未知扩展字段。
			// 失败错误不回显可能包含 Token 的内容。
			var credentials cubee.SessionCredentials
			if err := cubee.DecodeJSON(response.Payload, &credentials); err != nil {
				return credentials, errors.New("invalid media admission response")
			}
			// 仅接受当前设备、当前 session 与正式房间命名的凭据。
			// 过期或过长授权窗口都拒绝，Token 只作长度及结构边界检查。
			// 真正的签名和房间权限仍由 LiveKit 服务验证。
			expires, err := time.Parse(time.RFC3339, credentials.ExpiresAt)
			if err != nil || !expires.After(time.Now()) || expires.After(time.Now().Add(3*time.Minute)) || credentials.SessionID != session || credentials.Room != "ipc/"+l.id+"/"+session || credentials.Identity != "device:"+l.id || len(credentials.Token) > 8192 || strings.Count(credentials.Token, ".") != 2 {
				return cubee.SessionCredentials{}, errors.New("media admission response does not match this viewing")
			}
			// 校验只授予当前调用者本次使用。
			// 不得保存为后续观看的长期身份。
			return credentials, nil
		case <-timer.C:
		}
	}
	return cubee.SessionCredentials{}, context.DeadlineExceeded
}

// runWatch 管理单次观看的采集、授权和媒体传输。
// 准备阶段总预算 45 秒；首帧发出后转入观看生命周期。
// 所有返回路径都先关闭消费链路、释放观看采集引用，再关闭 done。
// 仍有录像引用时保持同一 C/MPP 通道运行，最后一位消费者负责停机。
// 通过 prepared 和 ended 事件通知控制循环，后台不直接写日志状态。
func (l *liveCoordinator) runWatch(client mqtt.Client, w *liveWatch) {
	// 异常路径默认媒体失败。
	// 只有明确取消或超时才改成对应终态。
	code := "MEDIA_ERROR"
	phase := "capture"
	slog.Info("viewing preparation started", "session_id", w.session)
	defer func() {
		slog.Info("viewing resources released", "session_id", w.session, "last_phase", phase, "code", code)
	}()
	// 资源变量先定义为空，使统一清理兼容任一准备阶段失败。
	// 已获取的资源按实际存在性释放。
	var audioControl *audio.Controller
	var transport rtc.Client
	var capture *media.Lease
	lifetime := make(chan struct{})
	// 清理顺序先断开消费链路，再释放本观看的媒体生产引用。
	// 独立清理上下文允许在观看已经取消后继续回收 SDK 资源。
	// done 关闭后才发送 ended，等待停止的命令可以据此确认已释放。
	defer func() {
		// 先撤销全局入口，旧观看不能接收下一观看的属性操作。
		if audioControl != nil {
			l.audio.CompareAndSwap(audioControl, nil)
		}
		close(lifetime)

		if transport != nil {
			_ = transport.Close()
		}
		stop, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		if capture != nil {
			if err := capture.Release(stop); err != nil {
				slog.Warn("viewing camera reference cleanup failed")
			}
		}
		cancel()
		close(w.done)
		select {
		case l.events <- liveEvent{kind: "ended", session: w.session, code: code}:
		case <-l.root.Done():
		}
	}()
	// 准备时限覆盖采集、授权、入房和首帧。
	// 不让每个阶段各自追加完整预算。
	prepare, cancelPrepare := context.WithTimeout(w.ctx, 45*time.Second)
	defer cancelPrepare()
	// 先确认真实采集能力，再请求平台发布资格。
	// Start 本身等待有效关键帧。
	var err error
	capture, err = l.camera.Acquire(prepare, media.Viewer)
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	// 阶段只用于诊断，不作为授权依据。
	// 实际凭据仍来自可信 req/resp。
	phase = "credentials"
	format := l.camera.VideoFormat()
	slog.Info("real camera ready", "h264_profile", format.Profile, "width", format.Width, "height", format.Height)
	// 平台拒绝或取凭据超时都会结束本观看。
	// 不回退到设备自行签 Token。
	credentials, err := l.requestCredentials(prepare, client, w.session)
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	// SDK 回调只投递有限事件或设置原子故障标志。
	// 硬件 IDR 请求也只入队，由媒体控制线程实际执行。
	// 这样避免在回调中等待网络、磁盘或硬件。
	viewers := make(chan int, 8)
	// 断开回调与观看后台并发访问故障标志。
	// 原子值区分正常停止和传输断开。
	var failed atomic.Bool
	transport, err = rtc.New(rtc.Options{Audio: &rtc.AudioOptions{Context: w.ctx, DeviceID: l.id, Open: l.sharedAudio.Open, OnController: func(control *audio.Controller) error {
		audioControl = control
		return l.attachAudio(control)
	}}, H264Profile: format.Profile, VideoWidth: format.Width, VideoHeight: format.Height, OnKeyframeRequest: func() error { l.camera.RequestKeyframe(); return nil }, OnViewers: func(count int) {
		select {
		case viewers <- count:
		default:
		}
	}, OnDisconnected: func() { failed.Store(true); w.cancel() }})
	if err != nil {
		return
	}
	// 观看取消时主动关闭 RTC，让阻塞中的传输操作尽快退出。
	// lifetime 在后台正常退出时解除此辅助任务的等待。
	go func(t rtc.Client) {
		select {
		// 普通取消映射 SESSION_ENDED。
		// 连接故障标志为真时保留 MEDIA_ERROR。
		case <-w.ctx.Done():
			_ = t.Close()
		case <-lifetime:
		}
	}(transport)
	// 入房使用同一准备上下文。
	// 网络超时不能留下无限期观看。
	phase = "join"
	if err = transport.Join(prepare, credentials); err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	slog.Info("LiveKit publisher connected", "session_id", w.session)
	phase = "first_frame"
	// Do not retain the short-lived token in coordinator state or normal logs.
	// 完成 Join 后立即清空本地凭据引用。
	// 正常协调状态只保留 session 等非秘密字段。
	credentials = cubee.SessionCredentials{}
	// 订阅从可恢复的 IDR 开始，媒体层负责一帧队列与溢出恢复。
	// 本后台只转交完整 H.264 access unit，不在 Go 中解码或重编码。
	// 引用已在准备开始时创建自己的单槽订阅。
	// 录像消费者使用另一队列，观看退出只释放本引用。
	frames := capture.Frames
	// 第一帧成功发送前仍属于准备阶段。
	// 不能仅凭连接成功就向平台报告 DONE。
	prepared := false
	seenViewer := false
	var viewerTimer *time.Timer
	var waitingViewer <-chan time.Time
	// 用可置 nil 的通道禁用准备超时分支。
	// 首帧后不让 cancelPrepare 误结束持续观看。
	prepareDone := prepare.Done()
	defer func() {
		// 退出总会停止观看者等待计时器。
		// 不留下脱离会话的计时工作。
		if viewerTimer != nil {
			viewerTimer.Stop()
		}
	}()
	for {
		select {
		case <-w.ctx.Done():
			code = "SESSION_ENDED"
			if failed.Load() {
				code = "MEDIA_ERROR"
			}
			return
		// 首帧前预算耗尽明确报告 TIMEOUT。
		// 资源仍经同一 defer 路径回收。
		case <-prepareDone:
			code = "TIMEOUT"
			return
		// 首帧后无人进入超时则释放采集容量。
		// 不在空房间无限持续推流。
		case <-waitingViewer:
			code = "SESSION_ENDED"
			return
		// 曾经出现观看者后，最后一个观看者离开即结束观看。
		// 首帧后仍无观看者时最多等待 30 秒，避免无人房间永久占用采集。
		case count := <-viewers:
			// 观察到合格 viewer 后取消首人等待计时。
			// 观看者数来自当前 session 的 SDK 事件。
			if count > 0 {
				seenViewer = true
				if viewerTimer != nil {
					viewerTimer.Stop()
					waitingViewer = nil
				}
			}
			// 曾有人观看再归零，表示本次观看结束。
			// 不等待新观看者复用旧授权。
			if count == 0 && seenViewer {
				code = "SESSION_ENDED"
				return
			}
		// 订阅关闭说明采集或退订已经结束。
		// 关闭通道不能当作零值帧继续发布。
		case frame, ok := <-frames:
			if !ok {
				return
			}
			// 发布失败立即收口整次观看。
			// 不缓存无限帧或在这里重新编码补救。
			if err := transport.PublishH264(w.ctx, frame); err != nil {
				return
			}
			// 第一次成功写入媒体轨道后，才发出 prepared。
			// 关闭准备计时分支，后续持续观看由 session 取消或连接故障控制。
			// 该事件完成 startLive 的 DONE，观看本身仍保持运行。
			if !prepared {
				prepared = true
				phase = "streaming"
				slog.Info("first real H264 sample transmitted", "session_id", w.session, "frame_bytes", len(frame.Payload))
				prepareDone = nil
				cancelPrepare()
				if !seenViewer {
					viewerTimer = time.NewTimer(30 * time.Second)
					waitingViewer = viewerTimer.C
				}
				select {
				case l.events <- liveEvent{kind: "prepared", session: w.session}:
				case <-w.ctx.Done():
					return
				}
			}
		}
	}
}
