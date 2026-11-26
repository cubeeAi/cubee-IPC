// 独立回放复用观看槽和持久命令日志，但不取得现场媒体引用。
// 三个新服务只处理建会、凭据及结束；播放控制由独立 WebRTC topic 执行。
package device

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"log/slog"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/playback"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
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
}

// playbackCredentials 独立解码新增字段，旧直播响应不能被误当回放授权。
// 指针区分缺少作用域、音频许可与合法的零通道、false。
// SessionCredentials 保留通用入房字段，但用途由 Purpose 单独验证。
// ViewerIdentity 来自 Core 冻结的精确观看者，不接受客户端自报。
// ActiveUntil 限制已连接会话，区别于 Token 的新入房有效期。
// Source 与 StorageID 必须匹配已接纳的原命令。
// Channel 为指针，缺字段不能被解释成合法通道零。
// AudioAllowed 为指针，缺授权不能被解释成 false 后继续。
// 整个结构只在后台短期持有，不写持久 journal 或状态快照。
type playbackCredentials struct {
	cubee.SessionCredentials
	Purpose        string `json:"purpose"`
	ViewerIdentity string `json:"viewerIdentity"`
	ActiveUntil    string `json:"activeUntil"`
	Source         string `json:"source"`
	StorageID      string `json:"storageId"`
	Channel        *int   `json:"channel"`
	AudioAllowed   *bool  `json:"audioAllowed"`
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
		SessionID string `json:"sessionId"`
		Source    string `json:"source,omitempty"`
		StorageID string `json:"storageId,omitempty"`
		Channel   *int   `json:"channel,omitempty"`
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
	scope := playbackAdmission{params.Source, params.StorageID, *params.Channel}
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
	go l.runPlayback(client, w, e.RequestID)
	return nil
}

// validatePlaybackCredentials 复核 Core 的用途、作用域、真实观看者及两个有效期。
// 失败只返回稳定诊断，不回显可能含 JWT 的 JSON 或字符串。
// 只验证来自可信 req/resp 的平台业务结果，不自行验证或签发 JWT。
// 回放房间、设备身份与 sessionId 必须全部精确匹配。
// Token 有界且具有 JWT 结构，最终签名仍由 LiveKit 校验。
// 新入房凭据最多接受三分钟窗口，避免误接长期平台凭据。
// activeUntil 必须是规范 UTC 毫秒且仍在将来。
// 已连接生命周期不依赖 Token 是否还允许再次入房。
// 用途必须为 playback，旧直播响应不能给当前读取器使用。
// 资源字段只与原已接单 scope 比较，不从 URL 或房间名授予权限。
// 观看者身份须符合十进制用户和当前 session 的正式格式。
// 缺少任何必需字段都拒绝，不以默认值放宽合同。
// 错误仅返回固定诊断，不泄露原始凭据响应。
func (l *liveCoordinator) validatePlaybackCredentials(c playbackCredentials, w *liveWatch) error {
	expires, err := time.Parse(time.RFC3339Nano, c.ExpiresAt)
	now := time.Now()
	if err != nil || !expires.After(now) || expires.After(now.Add(3*time.Minute)) || c.SessionID != w.session || c.Room != "ipc/"+l.id+"/"+w.session || c.Identity != "device:"+l.id || len(c.Token) == 0 || len(c.Token) > 8192 || strings.Count(c.Token, ".") != 2 {
		return errors.New("playback credentials do not match viewing")
	}
	until, err := time.Parse(time.RFC3339Nano, c.ActiveUntil)
	// activeUntil 限制持续观看，不因短期 JWT 仍可入房而延长。
	// 拒绝非常规时间格式，使 Core 与设备按同一毫秒合同比较。
	if err != nil || !until.After(now) || until.UnixMicro() >= recording.MaxUTCUS || until.UTC().Format("2006-01-02T15:04:05.000Z") != c.ActiveUntil || expires.UTC().Format("2006-01-02T15:04:05.000Z") != c.ExpiresAt {
		return errors.New("invalid playback authorization deadline")
	}
	if w.playback == nil || c.Purpose != "playback" || c.Source != w.playback.Source || c.StorageID != w.playback.StorageID || c.Channel == nil || *c.Channel != w.playback.Channel || c.AudioAllowed == nil || !audio.ValidViewer(c.ViewerIdentity, w.session) {
		return errors.New("invalid frozen playback scope")
	}
	return nil
}

// requestPlaybackCredentials 只申请已接纳的本次会话，不恢复旧房间。
// 单槽响应和固定三次重试与直播共用请求表，但按明确类型分别关联。
// 该方法只在当前观看后台调用，不在 MQTT 接收回调等待响应。
// 新操作随机生成 reqId，同一次重试复用完整原包。
// 先登记单槽响应再发布，避免快速平台响应早于等待注册。
// 请求表锁只保护映射，不包围 MQTT 发布或定时等待。
// 直播和回放凭据申请共享总量限制，封面请求保留独立余量。
// 最多三次十秒等待，同时受整个准备上下文约束。
// QoS1 PUBACK 只是传输确认，必须另等业务 DONE。
// 响应类型和 reqId 都匹配后才解码凭据。
// 解码失败不回显包含 Token 的数据。
// 成功、拒绝、取消和超时均移除请求入口。
// 迟到响应不能延长观看有效期或重新建立已结束房间。
func (l *liveCoordinator) requestPlaybackCredentials(ctx context.Context, client mqtt.Client, w *liveWatch) (playbackCredentials, error) {
	var c playbackCredentials
	var random [16]byte
	if _, err := rand.Read(random[:]); err != nil {
		return c, err
	}
	id := hex.EncodeToString(random[:])
	packet, err := json.Marshal(map[string]any{"schemaVersion": 1, "reqId": id, "type": "startPlaybackSession", "ts": time.Now().Unix(), "payload": map[string]string{"sessionId": w.session}})
	if err != nil {
		return c, err
	}
	request := &liveRequest{kind: "startPlaybackSession", response: make(chan cubee.Envelope, 1)}
	l.requestMu.Lock()
	credentialPending := false
	for _, pending := range l.requests {
		credentialPending = credentialPending || pending.kind == "startLiveSession" || pending.kind == "startPlaybackSession"
	}
	// 凭据请求只允许一个在途，避免重复房间及短期 Token 无界产生。
	// 请求表还服务封面上传，不能把媒体请求占满全部后台资源。
	if len(l.requests) >= 2 || credentialPending {
		l.requestMu.Unlock()
		return c, errors.New("media credential request capacity exhausted")
	}
	l.requests[id] = request
	l.requestMu.Unlock()
	defer func() { l.requestMu.Lock(); delete(l.requests, id); l.requestMu.Unlock() }()
	// 原包重投保持 reqId、ts 和 sessionId，不产生新的授权身份。
	// 所有尝试仍受同一个四十五秒准备上下文限制。
	for attempt := 0; attempt < 3; attempt++ {
		if err = client.Publish(ctx, mqtt.Message{Topic: l.topics.Request, Payload: packet, QoS: 1}); err != nil {
			return c, err
		}
		timer := time.NewTimer(10 * time.Second)
		select {
		case <-ctx.Done():
			timer.Stop()
			return c, ctx.Err()
		case response := <-request.response:
			timer.Stop()
			// 响应的业务完成与 MQTT PUBACK 分开，不能收到任意响应就入房。
			// 严格结构解码防止旧直播载荷缺少回放作用域时被默许。
			if response.Type != "startPlaybackSession" || response.RequestID != id || response.OK == nil || !*response.OK || response.Code != "DONE" || cubee.DecodeJSON(response.Payload, &c) != nil {
				return c, errors.New("playback admission request refused")
			}
			// 在创建 RTC 之前核对完整冻结作用域，避免连错房间后才发现资源不符。
			// 失败时不保留半授权信息供后续请求复用。
			if err = l.validatePlaybackCredentials(c, w); err != nil {
				return playbackCredentials{}, err
			}
			return c, nil
		case <-timer.C:
		}
	}
	return c, context.DeadlineExceeded
}

// runPlayback 不调用 camera.Acquire，不改变 Recorder、音频或全局许可。
// 仅在控制房间准备好后报告 prepared，媒体首帧由 playback.open 的 ACK 表达。
// 该任务独占当前 watch 生命周期，公共控制循环仍持有观看槽。
// 与 runWatch 不同，它不订阅现场帧或获取 Viewer 采集引用。
// 停止录像设置不会删除既有文件，也不阻止当前只读播放。
// 私有配置提供真实设备路径，data 消息不能修改这些路径。
// 即使配置有 AutoMount，回放打开也只使用现有核验挂载。
// 控制器在 Join 前创建好固定输入队列，允许快速客户端消息入队。
// SDK 断开和合法输入拥塞只取消本次观看，不执行硬件操作。
// 控制用途、精确观看者和有效期传入控制器后不再回查平台。
// Join 失败或取消始终先关闭传输，再通知公共 ended。
// prepared 仅表示控制房间可用，不能当首帧成功。
// 成功入房后清空敏感凭据对象，正常运行只保留非秘密作用域。
// Run 结束已经等待媒体读取与发送者清理，之后才关闭 w.done。
// 失败仍经公共日志路径收口，不创建第二套 MQTT ACK 机制。
func (l *liveCoordinator) runPlayback(client mqtt.Client, w *liveWatch, reqID string) {
	code := "MEDIA_ERROR"
	stage := "credentials"
	started := time.Now()
	var credentialsTime, joinTime time.Duration
	// 接单 ID 随工作者创建时冻结，诊断不读取控制循环仍在更新的等待队列。
	reportReady := func(outcome string) {
		slog.Info("playback session preparation", "session_id", w.session, "req_id", reqID,
			"stage", stage, "outcome", outcome, "elapsed_ms", time.Since(started).Milliseconds(),
			"credentials_ms", credentialsTime.Milliseconds(), "join_ms", joinTime.Milliseconds())
	}
	slog.Info("playback session preparing", "session_id", w.session, "req_id", reqID)
	var transport *rtc.PlaybackTransport
	defer func() {
		if stage != "control" {
			reportReady(playback.PreparationOutcome(w.ctx, code, false))
		}
		w.cancel()
		if transport != nil {
			_ = transport.Close()
		}
		// 清理完成才记录会话结束，不输出凭据响应和底层原始鉴权错误。
		slog.Info("playback session released", "session_id", w.session, "stage", stage, "code", code)
		close(w.done)
		select {
		case l.events <- liveEvent{kind: "ended", session: w.session, code: code}:
		case <-l.root.Done():
		}
	}()
	prepare, cancel := context.WithTimeout(w.ctx, 45*time.Second)
	defer cancel()
	credentials, err := l.requestPlaybackCredentials(prepare, client, w)
	credentialsTime = time.Since(started)
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	stage = "setup"
	// 配置只用于固定真实介质；回放关闭录制时也可读既有录像。
	// 不依据 AutoMount 执行挂载，卡未准备时由实际读取动作返回失败。
	local := l.recordingConfig
	local.Enabled, local.Mode = false, "continuous"
	options, err := local.Options(l.recordingRoot)
	if err != nil {
		return
	}
	// 同一观看串行复用最近逻辑映射，拖动不重新读取整卡索引。
	readSource := l.catalog.PlaybackSource(options.Storage)
	var control *playback.Controller
	transport = rtc.NewPlayback(rtc.PlaybackOptions{SessionID: w.session, ViewerIdentity: credentials.ViewerIdentity, OnPacket: func(sender, topic string, body []byte) {
		if !control.Request(sender, topic, body) {
			w.cancel()
		}
	}, OnDisconnected: w.cancel})
	until, _ := time.Parse(time.RFC3339Nano, credentials.ActiveUntil)
	var openAudio func(context.Context) (playback.AudioEncoder, error)
	if l.playbackMedia != "" {
		openAudio = func(ctx context.Context) (playback.AudioEncoder, error) {
			return media.NewPlaybackEncoder(ctx, l.playbackMedia)
		}
	}
	control, err = playback.New(playback.Options{OpenAudio: openAudio, DeviceID: l.id, SessionID: w.session, ViewerIdentity: credentials.ViewerIdentity, StorageID: credentials.StorageID, Channel: *credentials.Channel, ActiveUntil: until, AudioAllowed: *credentials.AudioAllowed, Transport: transport,
		Open: func(ctx context.Context, id string, at, end time.Time) (playback.Reader, error) {
			reader, err := readSource.Open(ctx, id, at, end)
			if err != nil {
				// 失败只返回真正的 nil 接口，不把类型化空指针伪装成可清理资源。
				return nil, err
			}
			return reader, nil
		}})
	if err != nil {
		return
	}
	// 只使用已核验的发布凭据，SDK 负责 SDP/ICE，不增加 MQTT 信令。
	// 错误后统一关闭传输并保留原摄像头与 Recorder 的独立生命周期。
	stage = "join"
	joinStarted := time.Now()
	err = transport.Join(prepare, credentials.SessionCredentials)
	joinTime = time.Since(joinStarted)
	if err != nil {
		if errors.Is(err, context.DeadlineExceeded) {
			code = "TIMEOUT"
		}
		return
	}
	// 敏感字段到此不再保存；控制器只保留当前授权的非秘密作用域。
	// 正常状态只需要公开作用域，不应保留可再次入房的私密字段。
	// 清空本地对象不等同于撤权，真正结束仍由生命周期及 Core 控制。
	credentials = playbackCredentials{}
	cancel()
	select {
	case l.events <- liveEvent{kind: "prepared", session: w.session}:
	case <-w.ctx.Done():
		code = "SESSION_ENDED"
		return
	}
	// 控制器返回已经经过读取与发送的取消清理，w.done 才能随后关闭。
	// 后台不直接改持久命令表，最终业务状态仍回到主控制循环。
	stage = "control"
	reportReady("completed")
	slog.Info("playback control ready", "session_id", w.session)
	err = control.Run(w.ctx)
	// 固定退出标签说明会话原因，禁止直接输出底层原始鉴权错误。
	slog.Info("playback control ended", "session_id", w.session, "reason", playback.DiagnosticReason(err))
	if err == nil || errors.Is(err, context.Canceled) {
		code = "SESSION_ENDED"
	}
}
