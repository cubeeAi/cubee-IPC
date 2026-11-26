// 回放诊断只记录协议白名单元数据，不记录完整报文、鉴权字段或媒体。
// 状态字段只由控制循环读取，发送者只解析已编码的独立输出快照。
package playback

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"time"
)

// log 返回本会话的结构化日志，测试可以注入独立捕获器。
// Logger 配置在建会后只读，发送者与控制循环可并发使用。
// 会话身份用于关联一次观看，不携带平台 Token 或观看者用户身份。
// 调用者取得带固定会话字段的新日志视图，不修改原 Logger。
// 发送者只访问冻结 options，因此不会借诊断读取 actor 可变状态。
// 输出目标沿用应用的受限日志轮转，不建立新的文件或网络服务。
func (c *Controller) log() *slog.Logger {
	logger := c.options.Logger
	if logger == nil {
		logger = slog.Default()
	}
	return logger.With("session_id", c.options.SessionID)
}

// diagnosticType 只输出正式类型，未知外部字符串不能直接进入日志。
// 请求的长度上限仍由协议检查负责，本函数不修改接单语义。
// ACK、状态及缺口事件同样采用明确白名单，进度由发送日志单独节流。
// 白名单比较不使用客户端自报的权限信息。
// 未知请求仍由协议返回原来的错误码，这里仅限制日志展示。
func diagnosticType(kind string) string {
	switch kind {
	case "playback.state.get", "playback.open", "playback.seek", "playback.pause", "playback.resume", "playback.stop", "playback.ping", "ack", "playback.state", "playback.progress", "playback.discontinuity":
		return kind
	default:
		return "unknown"
	}
}

// traceInput 在可信会话关联后记录控制元数据，不打印 payload。
// reqId 是已校验长度的业务关联身份，seq 与 generation 分别保留。
// 此处只由状态循环调用，不能从 SDK 回调直接读 c.state。
// 未知控制类型显示为 unknown，不能通过长字符串污染日志。
// 后续参数失败仍会生成 ACK 日志，收包记录不等于接受执行。
// 同一个 reqId 重投会再次出现收包记录，并由重放记录说明没有重做。
func (c *Controller) traceInput(r request) {
	c.log().Info("playback control received", "type", diagnosticType(r.Type), "req_id", r.ID, "seq", r.Seq, "generation", c.state.Generation)
}

// traceRejected 限制无法关联报文的日志频率，避免坏包占满输出。
// 只记录固定原因和字节数，不记录非法身份、原包或未知字段。
// lastRejectedLog 由唯一控制循环拥有，不需要与发送者共享同步。
// 拒绝原因由本地固定标签给出，不允许外部正文选择日志模板。
// 节流只影响诊断，所有输入仍经过原来的协议门禁。
// 此方法在工作者之外调用，不能把日志频率当成媒体读取频率。
func (c *Controller) traceRejected(reason string, size int) {
	now := time.Now()
	if now.Sub(c.lastRejectedLog) < time.Second {
		return
	}
	c.lastRejectedLog = now
	c.log().Warn("playback control dropped", "reason", reason, "bytes", size)
}

// traceAck 说明业务回执已经入发送队列，不把入队说成 SDK 已发送。
// 失败码和实际状态同时记录，便于区分参数拒绝与后台执行失败。
// 原动作代次可以低于当前状态代次，日志分别列出以排查拖动覆盖。
// 只由控制循环调用，避免与媒体工作者读写同一状态。
// ack_of 关联客户端原请求，设备 ACK 自身身份将在发送记录中出现。
// ok=false 是业务失败，网络成功发送该失败回执也不能改成播放成功。
// 记录 phase 可区分 preparing、paused 和 playing 的实际阶段。
func (c *Controller) traceAck(r request, ok bool, code string, generation uint64) {
	c.log().Info("playback control ACK", "stage", "queued", "type", diagnosticType(r.Type), "ack_of", r.ID, "ok", ok, "code", code, "generation", generation, "state_generation", c.state.Generation, "phase", c.state.Phase)
}

// traceState 只在完整状态变化时记录，不对每个视频帧写日志。
// 位置和 SID 都来自已提交的状态快照，不包含文件字节与物理路径。
// 可选字段存在时才加入，避免把空值或地址当作真实游标。
// 状态携带的业务录像身份可能尚未通过文件验证，因此不在此输出。
// 录像文件名不属于协议状态，不能因排查方便加入这一层日志。
// position_at 使用已经规范化的 UTC 毫秒文本，上海时区不改变其含义。
func (c *Controller) traceState() {
	args := []any{"generation", c.state.Generation, "phase", c.state.Phase, "code", c.state.ErrorCode, "reason", c.state.Reason}
	if c.state.PositionAt != nil {
		args = append(args, "position_at", *c.state.PositionAt)
	}
	if c.state.VideoTrackSID != nil {
		args = append(args, "video_track_sid", *c.state.VideoTrackSID)
	}
	c.log().Info("playback state changed", args...)
}

// traceOutput 由唯一发送者调用，只读已编码的独立报文。
// 它不能读取可变 c.state，避免诊断自身引入数据竞态。
// 成功日志表示 SDK 调用返回，不宣称客户端已解码或业务已完成。
// ACK 的错误码从该份输出快照取值，不能借后来状态覆盖旧结果。
// 正常进度每秒可有一条，但不进入控制日志，防止无用刷屏。
// 发送失败只记固定分类与 Go 错误类型，不输出 SDK 原始鉴权错误。
// 只解析设备自身构造的输出，未知可选请求字段不会进入这个结构。
// ACK 使用 ack_of 收口，不能仅按发送顺序判断客户端动作完成。
// 正常进度省略日志不省略网络发送，也不改变客户端游标。
// 失败分类只从 context 标志生成，不把错误字符串当成可信标签。
// 同一输出重放时序号保持原值，日志可据此识别幂等补发。
func (c *Controller) traceOutput(body []byte, reliable bool, err error) {
	var packet struct {
		Type    string
		ReqID   string
		AckOf   string
		Seq     uint64
		Payload struct {
			Code       string
			Generation uint64
		}
	}
	if json.Unmarshal(body, &packet) != nil {
		c.log().Warn("playback output diagnostic parse failed")
		return
	}
	if err == nil && packet.Type == "playback.progress" {
		return
	}
	args := []any{"stage", "sent", "type", diagnosticType(packet.Type), "req_id", packet.ReqID, "ack_of", packet.AckOf, "seq", packet.Seq, "code", packet.Payload.Code, "generation", packet.Payload.Generation, "reliable", reliable}
	if err != nil {
		reason := "transport"
		if errors.Is(err, context.DeadlineExceeded) {
			reason = "deadline"
		}
		if errors.Is(err, context.Canceled) {
			reason = "canceled"
		}
		args = append(args, "reason", reason, "error_type", fmt.Sprintf("%T", err))
		c.log().Warn("playback data send failed", args...)
		return
	}
	c.log().Info("playback data sent", args...)
}

// DiagnosticReason 将控制退出转换为固定诊断标签，不输出原始 SDK 错误。
// 生命周期日志可区分心跳超时、授权到期和发送失败。
// 未知错误保留为统一分类，不能把可能包含鉴权的原文拼入日志。
// 固定消息只用于匹配本地已知错误，未知内容不会回显。
// 该分类不改变协议错误码，媒体动作的 ACK 仍以原执行结果为准。
func DiagnosticReason(err error) string {
	if errors.Is(err, context.Canceled) {
		return "canceled"
	}
	if errors.Is(err, context.DeadlineExceeded) {
		return "deadline"
	}
	if err == nil {
		return "completed"
	}
	switch err.Error() {
	case "playback viewer heartbeat expired":
		return "viewer_heartbeat_timeout"
	case "playback authorization expired":
		return "authorization_expired"
	case "playback control transmission timed out":
		return "data_send_timeout"
	case "playback data publication failed":
		return "data_publish_failed"
	case "playback reliable output queue full":
		return "output_queue_full"
	case "playback media cleanup failed":
		return "media_cleanup_failed"
	default:
		return "controller_error"
	}
}

// bindingDiagnostic 只解释已经被原协议门禁拒绝的绑定问题。
// 它不决定是否授权，也不打印错误的设备、会话或来源原值。
// 不同固定标签可直接区分请求身份过长和会话字段不匹配。
// 原始授权判断仍在 handle，诊断不会放宽任何绑定条件。
// 序号和有效期在后续独立校验，不能被这个标签提前替代。
func (c *Controller) bindingDiagnostic(r request) string {
	switch {
	case r.ID == "":
		return "empty_req_id"
	case len(r.ID) > 39:
		return "req_id_too_long"
	case r.Device != c.options.DeviceID:
		return "device_mismatch"
	case r.Session != c.options.SessionID:
		return "session_mismatch"
	case r.Source != "viewer":
		return "source_mismatch"
	case r.Target != "device":
		return "target_mismatch"
	default:
		return "binding_mismatch"
	}
}

// PreparationOutcome 输出有限的诊断结果，取消与超时保持可区分。
// 已经确认成功的动作即使随后换轨被取消，也保留成功准备的事实。
func PreparationOutcome(ctx context.Context, code string, success bool) string {
	if success {
		return "completed"
	}
	if ctx.Err() == context.Canceled && code != "PREPARE_TIMEOUT" {
		return "canceled"
	}
	return "failed"
}
