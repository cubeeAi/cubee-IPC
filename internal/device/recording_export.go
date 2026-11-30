package device

import (
	"context"
	"errors"
	"log/slog"
	"strings"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"github.com/cubeeAi/cubee-IPC/internal/rtc"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// recordingExportVersion 继续通过首连增量和全量遥测发布原有的能力值。
const recordingExportVersion = 1

// recordingExportRequest 绑定本会话可使用的卡槽、卷和 Core 冻结清单。
// WebRTC 提交的选片须在读盘前与可信 MQTT 命令中的摘要一致。
// 它给设备的只是授权承诺和条目数，录像 ID 与保存记录随后由指定浏览器提交。
// 仅有可入房的 Token 仍不能从设备读取授权清单以外的录像。
type recordingExportRequest struct {
	Session      string `json:"sessionId"`    // Core 签发的逻辑会话，不能使用文件编号代替。
	Storage      string `json:"storageId"`    // 本设备可授权的逻辑卡槽，不作为磁盘路径。
	Volume       string `json:"volumeId"`     // 当前 FAT 卷序列，防止旧索引读取另一张卡。
	ItemCount    int    `json:"itemCount"`    // 未经端侧重新协商的冻结条目数。
	ManifestHash string `json:"manifestHash"` // 绑定卡槽和有序录像范围的授权摘要。
}

// recordingExportConnection 区分短期入房凭据和已获准会话的运行期限。
// Viewer 来自 Core，实际控制包仍须由该 SDK 参与者发出。
// 入房到期和会话到期采用文档固定的 UTC 毫秒精度，避免不同端产生不同边界。
// 设备身份以本机配置为准，浏览器 JWT 及提交的 JSON 都不参与重新推定身份。
type recordingExportConnection struct {
	cubee.SessionCredentials
	Purpose     string `json:"purpose"`        // 专房用途，禁止拿直播凭据访问导出。
	Viewer      string `json:"viewerIdentity"` // Core 授权的实际 LiveKit 接收身份。
	ActiveUntil string `json:"activeUntil"`    // 已入房工作的绝对截止时间。
}

// recordingExportJob 只由 MQTT 控制循环交接，取消后的槽位一直保留到后台归还文件和房间。
// cancel 只撤销继续工作资格。读盘和 RTC 都收口之后才关闭 done，硬件维护据此判断。
// 就绪和失败事件只关联 MQTT 请求身份，不能携带凭据到主循环的日志。
type recordingExportJob struct {
	done   chan struct{}      // 读取者和房间均已归还。
	cancel context.CancelFunc // 撤销后续读盘与发布。
}

// exportAdmission 校验一次建会的连接参数，返回解出的绝对运行截止时间。
// 卡卷及文件实际存在与否由发送工作者在读盘时复核。
func (l *liveCoordinator) exportAdmission(e cubee.Envelope) (recordingExportRequest, recordingExportConnection, time.Time, string) {
	// 拒绝无效连接优先于分配后台容量。当前 IPC 只把受控的 sd0 映射到本地配置。
	// 卷序列用 Core 规范化后的大写串，摘要计算过程不再尝试容错归一化。
	var req recordingExportRequest
	// 展平标准连接字段，专用用途和有效期仍需显式声明。
	var conn recordingExportConnection
	// 旧逐文件请求会被严格命令解码器拒绝，没有第二条接入路径。
	if cubee.DecodeJSON(e.Payload, &req) != nil || !validLiveSession(req.Session) ||
		req.Storage != "sd0" || !storage.ValidVolumeID(req.Volume) || strings.ToUpper(req.Volume) != req.Volume ||
		!rtc.ValidExportSelection(req.ItemCount, req.ManifestHash) {
		return req, conn, time.Time{}, "BAD_PAYLOAD"
	}
	// 媒体凭据从可信启动信封单独读取，不接受实时控制内重新授权。
	if cubee.DecodeJSON(e.MediaConnection, &conn) != nil || conn.SessionID != req.Session ||
		conn.Purpose != "recordingExport" || conn.Room != "ipc/export/"+req.Session || conn.Identity != "device:"+l.id ||
		!audio.ValidViewer(conn.Viewer, req.Session) || !hasJWTParts(conn.Token) {
		return req, recordingExportConnection{}, time.Time{}, "BAD_PAYLOAD"
	}
	// 已连入房间后 JWT 过期不会自动退房，整个任务另受 activeUntil 约束。
	// 使用一个墙钟快照判断两条绝对边界，过期和报文不合法使用不同错误码。
	expires, expiryErr := time.Parse(rtc.ExportTimeLayout, conn.ExpiresAt)
	active, activeErr := time.Parse(rtc.ExportTimeLayout, conn.ActiveUntil)
	if expiryErr != nil || activeErr != nil {
		return req, recordingExportConnection{}, time.Time{}, "BAD_PAYLOAD"
	}
	// 到期判断受本机 UTC 时钟约束，已接单后的取消由上下文传播。
	now := time.Now()
	if !expires.After(now) || !active.After(now) {
		return req, recordingExportConnection{}, time.Time{}, "EXPIRED"
	}
	// 通用凭据验证还检查 WSS、可用主机和 JWT 字节边界。
	if rtc.ValidateCredentials(conn.SessionCredentials) != nil {
		return req, recordingExportConnection{}, time.Time{}, "BAD_PAYLOAD"
	}
	// 返回绝对有效期，发送期不延用入房的短 JWT 截止时间。
	return req, conn, active, ""
}

// exportBusy 保留物理发送槽位，格式化和新导出不能与尚未释放的读取者并行。
func (l *liveCoordinator) exportBusy() bool {
	if l.export == nil {
		return false
	}
	// 这是非阻塞事实查询，格式化接单不能在命令入口等待旧 RTC 工作者。
	select {
	case <-l.export.done:
		return false
	default:
		return true
	}
}

// exportCommand 记录一次启动，成功发送 ACCEPTED 后才启动独立房间。
// 公共命令入口负责按 MQTT reqId 重放回执，重投不会创建第二个工作者。
func (l *liveCoordinator) exportCommand(ctx context.Context, client mqtt.Client, e cubee.Envelope) error {
	// 只有本地录像存储配置完整时才接收导出命令。
	if !l.exportAvailable {
		return l.final(ctx, client, e, "", false, "UNSUPPORTED")
	}
	req, credentials, active, code := l.exportAdmission(e)
	if code != "" {
		return l.final(ctx, client, e, "", false, code)
	}
	// 格式化使用同一物理介质，控制循环拥有双方的接单顺序。
	// 拒绝另一个任务不能取消正在发送的房间，重新导出须等原读取者退出。
	if l.deletions.formatting() || l.exportBusy() {
		return l.final(ctx, client, e, "", false, "BUSY")
	}
	// 同一房间只接受一次逻辑启动。相同 reqId 已由公共入口重放，另一 reqId 不恢复旧会话。
	// Session 关联也存在卡外日志中；正常退房不会立即丢失这一证据。
	for _, saved := range l.journal.Commands {
		if saved.Kind == "startRecordingExport" && saved.Session == req.Session {
			return l.final(ctx, client, e, "", false, "SESSION_ENDED")
		}
	}
	// 记录 ACCEPTED 同时为最终回执预留持久空间。日志中仅保留授权信封的摘要。
	// 可靠回执发送失败时没有后台启动，断线收口会完成已登记的未启动命令。
	if err := l.journal.record(e, req.Session, true, "ACCEPTED"); err != nil {
		return err
	}
	// 首次发布错误时主控保留持久接单结果，重连时处理未启动任务。
	if err := l.flush(ctx, client); err != nil {
		return err
	}
	// 使用设备根上下文而不是单次命令发布的上下文，某次 MQTT 发布返回不影响导出。
	// 主循环在 MQTT 连接失效时显式撤销这个任务并等待释放，避免跨授权继续发送。
	work, cancel := context.WithDeadline(l.root, active)
	job := &recordingExportJob{done: make(chan struct{}), cancel: cancel}
	// 槽位在 goroutine 执行前登记，避免同一循环接纳另一个启动命令。
	l.export = job
	// 后台收到独立的命令身份及凭据副本，不访问可替换的导出槽位。
	go l.runRecordingExport(work, job, e.RequestID, credentials, req)
	return nil
}

// runRecordingExport 把磁盘操作留在 RTC 会话工作者，只向主循环投递启动结果。
// 入房成功即可结算 MQTT 启动命令，后续文件结果只经定向 WebRTC 消息交付。
func (l *liveCoordinator) runRecordingExport(ctx context.Context, job *recordingExportJob, request string,
	credentials recordingExportConnection, req recordingExportRequest) {
	// 房间阶段错误没有可信远端收件人，仍由原 MQTT 请求通知 Core。
	// 完成入房后源文件、额度和保存结果才有独立的 WebRTC 回执。
	joined := false
	// 就绪投递须听取本次会话取消。断线收口可能正在等待 done，无人排空事件队列。
	report := func(wait context.Context, code string) bool {
		select {
		case l.events <- liveEvent{kind: "export-start", request: request, code: code}:
			return true
		case <-wait.Done():
			return false
		}
	}
	// 未能通知就绪的任务最终经同一个原始请求结算启动失败。
	// 结束通知依赖同一个持久请求槽，不新造与启动命令无关的回执。
	defer func() {
		// 先释放槽位再送失败事件，避免断线清理等待事件消费者自身。
		// 记录真实结束原因后才主动取消本地上下文，保留截止时间错误。
		cause := ctx.Err()
		job.cancel()
		close(job.done)
		if !joined {
			code := "MEDIA_ERROR"
			switch cause {
			case context.DeadlineExceeded:
				code = "TIMEOUT"
			case context.Canceled:
				code = "SESSION_ENDED"
			}
			report(l.root, code)
		}
	}()
	// 文件的挂载位置和索引读取参数取自本机配置，Core 只能选择已映射的卷。
	// 授权确认之前不会调用 OpenExport，避免已入房的客户端直接触发读卡。
	options, err := l.recordingConfig.Options(l.recordingRoot)
	if err != nil {
		return
	}
	settings := rtc.RecordingExportSettings{
		Credentials: credentials.SessionCredentials, Receiver: credentials.Viewer, Device: l.id,
		Storage: req.Storage, Volume: req.Volume, ItemCount: req.ItemCount, ManifestHash: req.ManifestHash,
	}
	err = rtc.SendRecordingExport(ctx, settings, func(room context.Context) {
		joined = report(room, "DONE")
	}, func(ctx context.Context, item rtc.RecordingExportItem, limit uint64) (rtc.RecordingExportSource, string) {
		// scope 只引用经过授权摘要核对的逻辑身份，文件路径由现有索引层解析。
		// 每段继承会话剩余预算，读者保持上下文引用以响应取消和卡卷变化。
		scope := recording.ExportScope{ID: item.ID, Volume: req.Volume, Start: item.Start, End: item.End,
			Revision: item.Revision, MaxBytes: limit}
		// 删除、覆盖与卷变化统一用来源不可用收敛。遥测及回执无需包含真实路径。
		// 读者创建成功后的生存期完全交给 RTC 文件工作者，设备层不再跟踪句柄。
		source, err := l.catalog.OpenExport(ctx, options.Storage, scope)
		// 只在成功返回时转移源所有权，调用者负责等待实际 Close。
		switch {
		case err == nil:
			return source, ""
		case errors.Is(err, recording.ErrExportSource):
			return nil, "SOURCE_UNAVAILABLE"
		case errors.Is(err, recording.ErrExportTooLarge):
			return nil, "TOO_LARGE"
		default:
			return nil, "MEDIA_ERROR"
		}
	})
	// 日志只记录会话身份和终止类别，避免暴露地址、文件路径或 Token。
	slog.Info("recording export session released", "session_id", req.Session, "failed", err != nil)
}

// stopRecordingExport 等待读取和退房实际结束，再收口未收到最终回执的启动命令。
func (l *liveCoordinator) stopRecordingExport() error {
	// 用户停止、服务掉线或到期都使用同一个取消入口。
	// 一旦清理等待超时，应停止本次重连，避免把仍占用介质的任务当作已退出。
	if l.export != nil {
		l.export.cancel()
		timer := time.NewTimer(12 * time.Second)
		defer timer.Stop()
		select {
		case <-l.export.done:
			l.export = nil
		// 不能把取消信号当成已释放的证据，否则格式化可能和读盘重叠。
		case <-timer.C:
			return errors.New("recording export cleanup exceeded reconnect budget")
		}
	}
	// 若在接单后断线，旧凭据与命令不能在下一个 MQTT 连接恢复入房。
	for _, cmd := range l.journal.Commands {
		// 仅结算启动命令。已确认入房的原回执不因下载之后断开而改写。
		if cmd.Kind == "startRecordingExport" && cmd.Pending {
			if err := l.journal.finish(cmd.ID, false, "SESSION_ENDED"); err != nil {
				return err
			}
		}
	}
	return nil
}
