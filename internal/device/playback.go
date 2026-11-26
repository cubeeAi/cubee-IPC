// 独立回放复用观看槽和持久命令日志，但不取得现场媒体引用。
// 建会和结束通过 MQTT 执行，播放控制走独立 WebRTC topic。
package device

import (
	"context"
	"encoding/json"
	"errors"
	"log/slog"
	"time"
	"unicode/utf8"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/playback"
	"github.com/cubeeAi/cubee-IPC/internal/rtc"
)

// playbackAdmission 是控制循环冻结的作用域，不包含凭据和录像文件名。
// 值在 startPlayback 接纳时固定，后续启动请求只能完全匹配。
// Source 首版仅 local，不能从字符串推导出已支持云录像。
// StorageID 是逻辑存储标识，不是设备节点路径。
// Channel 与录像业务索引对应，不使用直播 main/sub 枚举。
type playbackAdmission struct {
	Source    string `json:"source"`
	StorageID string `json:"storageId"`
	Channel   int    `json:"channel"`
	// Initial 在首次接纳时冻结，空值表示只建立预热会话。
	Initial playback.InitialPlayback
}

// playbackCommand 在公共幂等分派之后运行，日志确认顺序与直播保持一致。
// 成功接单前不启动后台，不让重复身份或容量拒绝产生网络副作用。
// 入口之前已执行公共方向检查及 reqId 指纹幂等门禁。
// 本函数由主 MQTT 控制循环调用，watch 与 journal 不跨 goroutine 修改。
// 字段不合法时只记录拒绝，不发送凭据请求或启动媒体。
// stopPlayback 用专用载荷再次解码，不接受启动作用域参数。
// 没有匹配会话的停止幂等完成，不会关掉后来开始的观看。
// 相同 sessionId 但用途不同必须拒绝，避免直播与回放串控制。
// 停止先持久接单再取消，done 之前继续占用观看槽。
// 启动前检查摄像头全局许可，但回放本身不改变该许可。
// 只实现 sd0/零通道，其他合法枚举明确返回未支持或存储缺失。
// 已结束身份不能靠不同 reqId 重新启动。
// 属性变更和观看准备共享接纳边界，不能绕过已有串行操作。
// 同一作用域准备中的请求可合并等待，各自保留最终 ACK。
// 已就绪合并只确认原控制房间，不重复建立连接。
// 新建会必须先把 ACCEPTED 落盘并发送，失败时不运行后台。
// 真正停止由公共 ended 路径提交关闭身份与最终结果。
func (l *liveCoordinator) playbackCommand(ctx context.Context, client mqtt.Client, e cubee.Envelope) error {
	var params struct {
		SessionID       string          `json:"sessionId"`
		Source          string          `json:"source,omitempty"`
		StorageID       string          `json:"storageId,omitempty"`
		Channel         *int            `json:"channel,omitempty"`
		InitialPlayback json.RawMessage `json:"initialPlayback,omitempty"`
	}
	if cubee.DecodeJSON(e.Payload, &params) != nil || !validLiveSession(params.SessionID) || utf8.RuneCountInString(params.SessionID) > 80 {
		return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
	}
	// 停止只作用于精确 sessionId，不接受客户端附加的任意资源路径。
	// 用途隔离必须在公共关闭入口之前检查，避免与直播互相取消。
	if e.Type == "stopPlayback" {
		var stop struct {
			SessionID string `json:"sessionId"`
		}
		if cubee.DecodeJSON(e.Payload, &stop) != nil {
			return l.final(ctx, client, e, "", false, "BAD_PAYLOAD")
		}
		w := l.watch
		if w == nil || w.session != params.SessionID {
			return l.final(ctx, client, e, params.SessionID, true, "DONE")
		}
		// 相同文字 ID 也不能跨用途复用，客户端需结束原观看再重新授权。
		// 拒绝后保留现有直播对象及其媒体引用。
		if w.playback == nil {
			return l.final(ctx, client, e, params.SessionID, false, "BAD_PAYLOAD")
		}
		if len(w.stops) >= 8 {
			return l.final(ctx, client, e, params.SessionID, false, "BUSY")
		}
		if err := l.journal.record(e, params.SessionID, true, "ACCEPTED"); err != nil {
			return err
		}
		w.stops = append(w.stops, e.RequestID)
		w.cancel()
		return l.flush(ctx, client)
	}
	if params.Source != "local" || params.Channel == nil || *params.Channel < 0 || *params.Channel > 15 || utf8.RuneCountInString(params.StorageID) < 1 || utf8.RuneCountInString(params.StorageID) > 32 {
		return l.final(ctx, client, e, params.SessionID, false, "BAD_PAYLOAD")
	}
	// 存储标识与当前真实 TF 一一对应，不能把未知标识映射到同一路径。
	// 此处拒绝不触发自动挂载或格式化。
	if params.StorageID != "sd0" {
		return l.final(ctx, client, e, params.SessionID, false, "STORAGE_ABSENT")
	}
	if *params.Channel != 0 {
		return l.final(ctx, client, e, params.SessionID, false, "UNSUPPORTED")
	}
	scope := playbackAdmission{Source: params.Source, StorageID: params.StorageID, Channel: *params.Channel}
	if len(params.InitialPlayback) != 0 {
		if cubee.DecodeJSON(params.InitialPlayback, &scope.Initial) != nil || !scope.Initial.Valid() {
			return l.final(ctx, client, e, params.SessionID, false, "BAD_PAYLOAD")
		}
	}
	// 永久录像业务身份与短期观看身份分别管理，旧 session 不续播。
	// 重新观看必须从平台取得新的会话与短期凭据。
	if l.journal.isClosed(params.SessionID) {
		return l.final(ctx, client, e, params.SessionID, false, "SESSION_ENDED")
	}
	// 按当前物模型关闭摄像功能会停止所有观看，历史回放也遵守。
	// 回放请求不能通过纯文件读取的实现绕过该全局许可。
	if !l.enabled {
		return l.final(ctx, client, e, params.SessionID, false, "CAMERA_DISABLED")
	}
	if l.changing || l.propertyChanging || l.microphoneChanging {
		return l.final(ctx, client, e, params.SessionID, false, "BUSY")
	}
	credentials, code := l.commandMediaConnection(e, params.SessionID)
	if code != "" {
		return l.final(ctx, client, e, params.SessionID, false, code)
	}
	if !credentials.matchesPlayback(scope) {
		return l.final(ctx, client, e, params.SessionID, false, "BAD_PAYLOAD")
	}
	if w := l.watch; w != nil {
		if w.session != params.SessionID {
			return l.final(ctx, client, e, params.SessionID, false, "BUSY")
		}
		if w.playback == nil || *w.playback != scope {
			return l.final(ctx, client, e, params.SessionID, false, "BAD_PAYLOAD")
		}
		// 正在清理的已准备会话不能为新启动请求重放一个新的成功。
		// 旧 reqId 仍可走公共幂等入口重放其原阶段，两个语义分开。
		if w.ctx.Err() != nil {
			return l.final(ctx, client, e, params.SessionID, false, "SESSION_ENDED")
		}
		// 这里只确认原控制房间仍就绪，不保证任何选中的录像仍在。
		// 后续 open 或 resume 仍由读取器重新核验文件。
		if w.prepared {
			return l.final(ctx, client, e, params.SessionID, true, "DONE")
		}
		// 同一会话也不能通过不断换 reqId 无界堆积准备等待者。
		// 接纳前拒绝可以保证每个已接单请求都有最终确认空间。
		if len(w.starts) >= 8 {
			return l.final(ctx, client, e, params.SessionID, false, "BUSY")
		}
		if err := l.journal.record(e, params.SessionID, true, "ACCEPTED"); err != nil {
			return err
		}
		w.starts = append(w.starts, e.RequestID)
		return l.flush(ctx, client)
	}
	watchCtx, cancel := context.WithCancel(l.root)
	w := &liveWatch{session: params.SessionID, playback: &scope, starts: []string{e.RequestID}, ctx: watchCtx, cancel: cancel, done: make(chan struct{})}
	if err := l.journal.record(e, w.session, true, "ACCEPTED"); err != nil {
		cancel()
		return err
	}
	// 持久记录成功后才占用内存槽，发送失败由连接丢失路径回收。
	// 后台创建必须晚于 ACCEPTED 成功发布，不能先做动作再补确认。
	l.watch = w
	if err := l.flush(ctx, client); err != nil {
		return err
	}
	w.started = true
	go l.runPlayback(w, e.RequestID, credentials)
	return nil
}

// runPlayback 在独立观看房间中运行回放。磁盘定位由控制器的唯一读取工作者负责。
// 冷启动与 Join 并行准备首帧；权限、停止和掉线通过同一上下文释放房间与读取器。
// w.done 在所有资源清理之后关闭，控制循环随后释放唯一观看槽。
func (l *liveCoordinator) runPlayback(w *liveWatch, reqID string, credentials mediaConnection) {
	code, stage := "MEDIA_ERROR", "setup"
	started := time.Now()
	var joinTime time.Duration
	reportReady := func(outcome string) {
		slog.Info("playback session preparation", "session_id", w.session, "req_id", reqID,
			"stage", stage, "outcome", outcome, "elapsed_ms", time.Since(started).Milliseconds(),
			"join_ms", joinTime.Milliseconds())
	}
	var transport *rtc.PlaybackTransport
	defer func() {
		if stage != "control" {
			reportReady(playback.PreparationOutcome(w.ctx, code, false))
		}
		w.cancel()
		if transport != nil {
			_ = transport.Close()
		}
		slog.Info("playback session released", "session_id", w.session, "stage", stage, "code", code)
		close(w.done)
		select {
		case l.events <- liveEvent{kind: "ended", session: w.session, code: code}:
		case <-l.root.Done():
		}
	}()

	// 存储根取自可信配置；读取既有录像不会挂载 TF、开启现场采集或修改录像配置。
	local := l.recordingConfig
	local.Enabled, local.Mode = false, "continuous"
	options, err := local.Options(l.recordingRoot)
	if err != nil {
		return
	}
	readSource := l.catalog.PlaybackSource(options.Storage)
	var control *playback.Controller
	transport = rtc.NewPlayback(rtc.PlaybackOptions{SessionID: w.session, ViewerIdentity: credentials.ViewerIdentity, OnPacket: func(sender, topic string, body []byte) {
		if !control.Request(sender, topic, body) {
			w.cancel()
		}
	}, OnDisconnected: w.cancel})
	until, _ := time.Parse(mediaUTCMillis, credentials.ActiveUntil)
	var openAudio func(context.Context) (playback.AudioEncoder, error)
	if l.playbackMedia != "" {
		openAudio = func(ctx context.Context) (playback.AudioEncoder, error) {
			return media.NewPlaybackEncoder(ctx, l.playbackMedia)
		}
	}
	ready := make(chan struct{})
	control, err = playback.New(playback.Options{Initial: w.playback.Initial, Ready: ready,
		OpenAudio: openAudio, DeviceID: l.id, SessionID: w.session, ViewerIdentity: credentials.ViewerIdentity,
		StorageID: credentials.StorageID, Channel: *credentials.Channel, ActiveUntil: until, AudioAllowed: *credentials.AudioAllowed,
		Transport: transport, Open: func(ctx context.Context, id string, at, end time.Time) (playback.Reader, error) {
			reader, err := readSource.Open(ctx, id, at, end)
			if err != nil {
				// Open 失败时不把类型化 nil 交给可能调用 Close 的工作者。
				return nil, err
			}
			return reader, nil
		}})
	if err != nil {
		return
	}
	// 控制器先开始定位；房间验证完成前不会发状态或发布媒体。
	// Join 失败也要取消并等控制器归还 TF 句柄，之后才能释放观看槽。
	done := make(chan struct{})
	var controlErr error
	go func() {
		defer close(done)
		controlErr = control.Run(w.ctx)
		w.cancel()
	}()
	defer func() { w.cancel(); <-done }()

	prepare, cancelPrepare := context.WithTimeout(w.ctx, 45*time.Second)
	defer cancelPrepare()
	stage = "join"
	joinStarted := time.Now()
	err = transport.Join(prepare, credentials.SessionCredentials)
	credentials = mediaConnection{}
	joinTime = time.Since(joinStarted)
	cancelPrepare()
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	// MQTT DONE 确认设备已加入授权房间且控制处理器已启动。选片结果随回放状态单独报告。
	select {
	case l.events <- liveEvent{kind: "prepared", session: w.session}:
	case <-w.ctx.Done():
		code = "SESSION_ENDED"
		return
	}
	stage = "control"
	reportReady("completed")
	// 观看端可能已先入房；仅给本次获授权的身份主动发状态或发布首个代次。
	viewer, cancelViewer := context.WithTimeout(w.ctx, 30*time.Second)
	defer cancelViewer()
	select {
	case <-transport.ViewerReady():
		close(ready)
	case <-viewer.Done():
		code = "SESSION_ENDED"
		return
	}
	cancelViewer()
	<-done
	slog.Info("playback control ended", "session_id", w.session, "reason", playback.DiagnosticReason(controlErr))
	if controlErr == nil || errors.Is(controlErr, context.Canceled) {
		code = "SESSION_ENDED"
	}
}
