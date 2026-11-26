// 观看后台依次完成真实采集、平台按次授权、入房和首帧发布。
// 后台拥有传输对象与帧订阅，清理后再通知控制循环释放观看容量。
// 日志只记录阶段与统计，不记录短期凭据和媒体内容。
package device

import (
	"context"
	"errors"
	"log/slog"
	"sync/atomic"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/rtc"
)

// runWatch 管理单次观看的采集、授权和媒体传输。
// 入房授权在接单时已经核验，准备期间如有会话截止时间则一并约束资源寿命。
// 准备阶段总预算 45 秒；首帧发出后转入观看生命周期。
// 所有返回路径都先关闭消费链路、释放观看采集引用，再关闭 done。
// 仍有录像引用时保持同一 C/MPP 通道运行，最后一位消费者负责停机。
// 通过 prepared 和 ended 事件通知控制循环，后台不直接写日志状态。
func (l *liveCoordinator) runWatch(w *liveWatch, connection mediaConnection) {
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
	var video *liveVideo
	lifetime := make(chan struct{})
	// 清理顺序先断开消费链路，再释放本观看的媒体生产引用。
	// 独立清理上下文允许在观看已经取消后继续回收 SDK 资源。
	// done 关闭后才发送 ended，等待停止的命令可以据此确认已释放。
	defer func() {
		close(lifetime)
		// Close 会等待异步音频初始化退出，之后才读取本次登记的控制器引用。
		if transport != nil {
			_ = transport.Close()
		}
		if audioControl != nil {
			l.audio.CompareAndSwap(audioControl, nil)
		}
		// 视频源清理先关副路 Unix，再释放共用摄像头引用，保证 C 不在副路取流时退出。
		if video != nil {
			video.close()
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
	// 准备时限覆盖采集、入房和首帧。
	// 不让每个阶段各自追加完整预算。
	prepare, cancelPrepare := context.WithTimeout(w.ctx, 45*time.Second)
	defer cancelPrepare()
	// 先确认真实采集和编码能力，SDK 才能发布匹配实际格式的轨道。
	// Start 本身等待有效关键帧。
	var err error
	capture, err = l.camera.Acquire(prepare, media.Viewer)
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	// 主路引用用于必要的 UHD 复用；准备期停用录像 AU 排队，避免额外请求主路 IDR。
	capture.SelectPrimaryVideo(false)
	phase = "video_source"
	// 从首帧验证后的主路规格判断板级能力。
	mainFormat := l.camera.VideoFormat()
	video = &liveVideo{camera: l.camera, lease: capture, multistream: mainFormat.Width == 2560 && mainFormat.Height == 1440, codec: w.codec}
	// 默认标准。只在已经选好经校验的源后才为它建立 SDP 和视频轨道。
	first, err := video.open(prepare, media.QualityStandard)
	if err != nil {
		if prepare.Err() == context.DeadlineExceeded {
			code = "TIMEOUT"
		}
		slog.Warn("standard live video source unavailable", "session_id", w.session)
		return
	}
	// 轨道能力取自实际首个 AU。远程能力声明只用于选择编码器。
	key, profile, err := media.InspectVideo(first)
	if err != nil || !key {
		return
	}
	format := media.VideoFormat{Codec: media.VideoCodecForKind(first.Kind), Profile: profile, Width: first.Width, Height: first.Height, DurationUS: first.DurationUS}
	slog.Info("real camera ready", "video_codec", format.Codec, "width", first.Width, "height", first.Height)
	// SDK 回调只投递有限事件或设置原子故障标志。
	// 硬件 IDR 请求也只入队，由媒体控制线程实际执行。
	// 这样避免在回调中等待网络、磁盘或硬件。
	viewers := make(chan int, 8)
	// 固定容量允许同一观看内有少量并发控制包。
	// 输入端不阻塞 SDK，幂等客户端可重投原包。
	controls := make(chan liveQualityPacket, 4)
	// 断开回调与观看后台并发访问故障标志。
	// 原子值区分正常停止和传输断开。
	var failed atomic.Bool
	transport, err = rtc.New(rtc.Options{Audio: &rtc.AudioOptions{Context: w.ctx, DeviceID: l.id, Open: l.sharedAudio.Open, OnController: func(control *audio.Controller) error {
		audioControl = control
		return l.attachAudio(control)
	}}, Video: format, OnKeyframeRequest: video.requestIDR,
		OnLiveData: func(sender string, body []byte) {
			select {
			case controls <- liveQualityPacket{sender, body}:
			default:
			}
		}, OnViewers: func(count int) {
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
	err = transport.Join(prepare, connection.SessionCredentials)
	connection = mediaConnection{} // SDK 入房结束后即丢弃凭据引用。
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	slog.Info("LiveKit publisher connected", "session_id", w.session)
	// 成功写首帧之前 MQTT 并未报告观看准备完成。
	phase = "first_frame"
	// 入房前的 IDR 只用于声明格式。等本源的新 IDR 再开始发送和确认建会。
	first, err = video.startFrame(prepare)
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		slog.Warn("live fresh keyframe unavailable", "session_id", w.session, "error", err)
		return
	}
	if err := transport.PublishVideo(prepare, first); err != nil {
		slog.Warn("live first frame publish failed", "session_id", w.session, "error", err)
		return
	}
	// 取消局部计时而非观看 lifetime，房间与副路继续受 w.ctx 统一约束。
	cancelPrepare()
	phase = "streaming"
	slog.Info("first real video sample transmitted", "session_id", w.session, "frame_bytes", len(first.Payload))
	select {
	case l.events <- liveEvent{kind: "prepared", session: w.session}:
	case <-w.ctx.Done():
		code = "SESSION_ENDED"
		return
	}
	// 首条轨道和标准档一起提交，为后续切档及失败回执保留实际状态。
	var state liveQualityState
	state.update(first, media.QualityStandard, transport.VideoSID())
	// 新观看的序号、水位与缓存均为本次实例。
	// 同一硬件过往观看的档位不会被自动继承。
	qualityControl := liveQualityControl{state: state, viewers: make(map[string]uint64, 8), replies: make(map[[2]string]liveQualityReply, 32)}
	seenViewer := false
	viewerTimer := time.NewTimer(30 * time.Second)
	defer viewerTimer.Stop()
	// 30 秒只用于首次等待观看者，与画质切换和 MQTT 按次授权时间独立。
	waitingViewer := viewerTimer.C
	var sending liveSendStats
	defer func() { sending.reportUHD(w.session, qualityControl.state) }()
	for {
		select {
		case <-w.ctx.Done():
			code = "SESSION_ENDED"
			if failed.Load() {
				code = "MEDIA_ERROR"
				slog.Warn("livekit connection interrupted", "session_id", w.session)
			}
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
				viewerTimer.Stop()
				waitingViewer = nil
			}
			// 曾有人观看再归零，表示本次观看结束。
			// 不等待新观看者复用旧授权。
			if count == 0 && seenViewer {
				code = "SESSION_ENDED"
				return
			}
		// SDK 回调只投递控制；切换编码、换轨和发送结果由同一观看工作者处理。
		// 切档保持同房间及音频对象。
		// 在切换过程中旧源或 SDK 不可恢复时结束此观看。
		case packet := <-controls:
			previous := qualityControl.state
			if err := qualityControl.receive(w.ctx, packet, l.id, w.session, video, transport); err != nil {
				return
			}
			if previous.Generation != qualityControl.state.Generation {
				sending.reportUHD(w.session, previous)
				sending = liveSendStats{}
			}
		// 视频源以完整 AU 交付。通道关闭或 RTC 失败经统一清理结束观看。
		case frame, ok := <-video.frames:
			if !ok {
				slog.Warn("live encoder stream closed", "session_id", w.session, "quality", qualityControl.state.Quality)
				return
			}
			started := time.Now()
			if err := transport.PublishVideo(w.ctx, frame); err != nil {
				slog.Warn("live sample publication interrupted", "session_id", w.session,
					"quality", qualityControl.state.Quality, "error", err)
				return
			}
			sending.observe(w.session, qualityControl.state, frame, started)
		}
	}
}

// liveSendStats 由观看工作者维护，按当前档位比较尝试送达 SDK 的帧率与名义帧率。
// 这里只记录本机观察，实际到达服务器及手机的帧率由各自的 RTP 统计确认。
type liveSendStats struct {
	start, last                time.Time
	first                      time.Time // 本次档位连续发送的起点，跨采样窗口保留。
	peakGap                    time.Duration
	totalFrames                int
	frames, keys               int
	slowFrameBytes             int
	slowFrameKey               bool
	maxWrite, maxQueue, maxGap time.Duration
	reportedStable             bool
}

// observe 按五秒收口发送、帧间隔和队列等待，只有异常窗口产生日志。
func (s *liveSendStats) observe(session string, state liveQualityState, frame media.Frame, started time.Time) {
	now := time.Now()
	if s.start.IsZero() {
		s.start, s.last, s.first = started, started, started
	}
	s.frames++
	s.totalFrames++
	key := frame.Flags&media.FlagKeyframe != 0
	if key {
		s.keys++
	}
	// 将最慢一次写入与该 AU 的体积和帧类型一起记录，便于判断是否仍由大帧触发。
	if write := now.Sub(started); write > s.maxWrite {
		s.maxWrite, s.slowFrameBytes, s.slowFrameKey = write, len(frame.Payload), key
	}
	gap := now.Sub(s.last)
	s.maxGap = max(s.maxGap, gap)
	s.peakGap = max(s.peakGap, gap)
	s.last = now
	if !frame.ObservedAt.IsZero() {
		s.maxQueue = max(s.maxQueue, started.Sub(frame.ObservedAt))
	}
	elapsed := now.Sub(s.start)
	if elapsed < 5*time.Second {
		return
	}
	fps := float64(s.frames) / elapsed.Seconds()
	steady := fps >= float64(state.FPS)*0.85 && s.maxGap < 200*time.Millisecond
	if !steady || !s.reportedStable {
		level, message := slog.LevelWarn, "live publishing below target"
		if steady {
			level, message = slog.LevelInfo, "live publishing stable"
			s.reportedStable = true
		}
		slog.Log(context.Background(), level, message, "session_id", session, "quality", state.Quality, "video_codec", state.VideoCodec,
			"frames", s.frames, "keyframes", s.keys, "window_ms", elapsed.Milliseconds(),
			"max_frame_gap_ms", s.maxGap.Milliseconds(), "max_write_ms", s.maxWrite.Milliseconds(),
			"max_write_frame_bytes", s.slowFrameBytes, "max_write_keyframe", s.slowFrameKey,
			"max_queue_ms", s.maxQueue.Milliseconds())
	}
	*s = liveSendStats{
		start: now, last: now, reportedStable: s.reportedStable,
		first: s.first, peakGap: s.peakGap, totalFrames: s.totalFrames,
	}
}

// reportUHD 在切出超高清或关闭直播时记录完整样本，包含不足五秒的最后一段。
func (s *liveSendStats) reportUHD(session string, state liveQualityState) {
	if state.Quality != media.QualityUHD || s.totalFrames == 0 {
		return
	}
	slog.Info("live UHD publish summary", "session_id", session, "video_codec", state.VideoCodec, "frames", s.totalFrames,
		"duration_ms", s.last.Sub(s.first).Milliseconds(), "max_frame_gap_ms", s.peakGap.Milliseconds())
}
