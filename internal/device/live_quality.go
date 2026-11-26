// 画质属于当前直播会话。此处串行切换视频源和发布轨道，录像继续消费主路。
package device

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"strconv"
	"sync/atomic"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/rtc"
)

// liveVideo 只由 runWatch 切换，副路指针额外提供给并发的 RTCP 回调。
// 摄像头 Lease 保证需要副路的同时仍由现有流程持有 C 进程。
// 主编码含 TF 写入使用的时钟，副路不能通过共享通道变更其属性。
// 媒体侧只分发实际帧，不保存业务请求。
type liveVideo struct {
	camera *media.Process
	lease  *media.Lease
	// 能力由当前主路 4M 板级配置确定，720p 旧配置仍从主路得到标准档。
	// 同一个硬编副路支持互斥档位，旧配置仅提供同规格标准档。
	multistream bool
	codec       media.VideoCodec
	extra       atomic.Pointer[media.LiveVideo]
	// frames 指向当前已经选中的源。切档失败恢复旧源后再返回观看循环。
	frames <-chan media.Frame
}

// close 停止独立的直播读取器。主路引用由原观看清理顺序释放。
func (v *liveVideo) close() {
	// 先摘除句柄，再等读任务退出和本地连接结束。
	// 换轨期间的迟到 PLI 只能落到一个仍被安全引用的对象。
	if extra := v.extra.Swap(nil); extra != nil {
		extra.Close()
	}
}

// requestIDR 转发到当前源；RTCP 不调用 SDK 或同步读写 socket。
func (v *liveVideo) requestIDR() error {
	// RTCP 通过原子视图获取当前源，无须等待播放器切档。
	// 新副路只在首个关键帧已验证后才进入该视图。
	if extra := v.extra.Load(); extra != nil {
		extra.RequestKeyframe()
	} else {
		v.camera.RequestKeyframe()
	}
	return nil
}

// open 交接独占副路，等新源产出首个完整 IDR。编码及尺寸匹配时可复用主路。
func (v *liveVideo) open(ctx context.Context, quality media.VideoQuality) (media.Frame, error) {
	// 设备的接受线程在处理下一连接前归还上一副路 SDK 资源。
	// 依次执行只会占用一个副路 VENC，包括失败恢复时的重开。
	v.close()
	main := v.camera.VideoFormat()
	profile, _ := quality.Profile()
	if main.Codec != v.codec || main.Width != profile.Width || main.Height != profile.Height {
		// 停止把主路 AU 排入无人消费的 Viewer 队列。
		// Recorder 原有队列不参与切换，持续收到原 PTS 序列。
		v.lease.SelectPrimaryVideo(false)
		stream, err := v.camera.OpenLiveVideo(ctx, quality, v.codec)
		if err != nil {
			return media.Frame{}, err
		}
		// 打开失败时不会发布半成品句柄，调用者可以重试恢复上一个档位。
		// 副路关闭和主路引用释放由观看工作者的清理路径分别执行。
		v.extra.Store(stream)
		v.frames = stream.Frames
		return stream.First, nil
	}
	// 切回主路时只重置当前观看者的参考状态。
	// 主录像接收来自同一编码器，旧文件无需重新创建。
	v.lease.SelectPrimaryVideo(true)
	v.frames = v.lease.Frames
	select {
	// 新轨不能在首个完整 IDR 到来前宣称就绪。
	// 等待期限由调用者的准备或恢复预算提供。
	case frame, ok := <-v.frames:
		if ok && frame.Flags == media.FlagKeyframe {
			return frame, nil
		}
		return media.Frame{}, errors.New("primary camera did not produce an IDR")
	case <-ctx.Done():
		return media.Frame{}, ctx.Err()
	}
}

// startFrame 等待 RTC 建立后收到的首个完整 IDR，避免推送入房前数秒的旧帧。
// 读取与发布均由观看工作者串行执行；准备期限同时约束等待和会话取消。
func (v *liveVideo) startFrame(ctx context.Context) (media.Frame, error) {
	ready := time.Now()
	_ = v.requestIDR()
	for {
		select {
		case <-ctx.Done():
			return media.Frame{}, ctx.Err()
		case frame, ok := <-v.frames:
			if !ok {
				return media.Frame{}, errors.New("live encoder stopped before fresh IDR")
			}
			if frame.Flags == media.FlagKeyframe && !frame.ObservedAt.Before(ready) {
				return frame, nil
			}
		}
	}
}

// liveQualityState 保存实际发布的轨道和编码尺寸，generation 只在成功换轨后递增。
// Quality 与实际轨道 SID 在同一提交点更新。
// 客户端不能仅根据新建轨道名称选择显示对象。
// FPS 来自验证后的样本时长，端侧实际收到的帧率需要测量。
// Generation 便于客户端忽略切档之前的延迟回执。
// 板级资源限制在受理切档时判断，回执只描述实际生效的轨道。
type liveQualityState struct {
	Quality       media.VideoQuality `json:"quality"`
	Width         uint16             `json:"width"`
	Height        uint16             `json:"height"`
	FPS           uint32             `json:"fps"`
	VideoTrackSID string             `json:"videoTrackSid"`
	VideoCodec    media.VideoCodec   `json:"videoCodec"`
	Generation    uint64             `json:"generation"`
}

// update 根据首个已交付的样本提交事实，不把切档意图提前报为生效。
func (s *liveQualityState) update(f media.Frame, quality media.VideoQuality, sid string) {
	s.Quality, s.Width, s.Height = quality, f.Width, f.Height
	// 轮次首个媒体样本已经通过源与 RTC 验证，时长为非零。
	// 对 15 或 30 fps 的整数微秒舍入不会使回执少报一帧。
	s.FPS = (1_000_000 + f.DurationUS/2) / f.DurationUS
	s.VideoTrackSID = sid
	s.VideoCodec = media.VideoCodecForKind(f.Kind)
	s.Generation++
}

// liveQualityPacket 的发送者由 LiveKit SDK 提供，正文只标记目标设备和会话。
// 入队时由 SDK 重新分配包载荷的字节，工作者不借 SDK 内部内存。
// 身份文本必须来自 SDK 参与者，协议封装中的来源字样仅作交叉校验。
type liveQualityPacket struct {
	sender string
	body   []byte
}

// liveQualityRequest 记录已校验的动作语义，重试可以调整 JSON 键顺序。
// 相同 ID 的有效重试必须保留序号、时效和实际档位。
// 原包重试允许无语义影响的 JSON 字段顺序变化。
// 请求结构只保留对切档和幂等判断有用的字段。
type liveQualityRequest struct {
	seq         uint64
	ts, expires float64
	quality     media.VideoQuality
}

// liveQualityReply 保存最终的原始 ACK。即使过期或有更新序号，原包仍可重放。
// 缓存存的是最终回执，不在重试时用新的状态覆写旧结果。
// ACK 编号、时刻和代次保持原样，避免迟到的重投混入新轨道状态。
type liveQualityReply struct {
	request    liveQualityRequest
	packet     []byte
	acceptedAt time.Time
}

// liveQualityControl 和视频源共用一个观看工作者，网络回调不能直接修改这些状态。
// 只有 runWatch 工作者访问这些字段和设备媒体操作。
// SDK 线程仅复制有限的可信输入，没有调用编码器或磁盘的路径。
type liveQualityControl struct {
	// state 经过首帧提交后才更新。ACK 的序号单调递增，原包重放沿用原序号。
	// 同一 ACK 同时携带发行代次和实际轨道，不返回另一个会话的分辨率。
	state liveQualityState
	// 设备回执的顺序与客户端请求序号、视频代次分别维护。
	// 选择当前的画质不产生新轨，也不推进视频代次。
	ackSequence uint64
	// 水位覆盖整场，已淘汰的请求仍不能再动硬件。缓存最多保留 32 条一分钟回执。
	viewers map[string]uint64
	replies map[[2]string]liveQualityReply
}

// switchQuality 先确认新源可用再换轨；编码准备失败时重新打开旧源并补发 IDR。
func (v *liveVideo) switchQuality(ctx context.Context, transport rtc.Client, s *liveQualityState, quality media.VideoQuality) (string, error) {
	// 五秒准备预算覆盖取得源与新轨就绪，起点为本机接单时刻。
	// 旧轨在换轨提交前仍留在原 LiveKit 房间，可用于恢复。
	// 单路硬编在交接中可能短暂停画，主录像线程不等待换轨。
	prepare, cancel := context.WithTimeout(ctx, 5*time.Second)
	frame, err := v.open(prepare, quality)
	if err == nil {
		err = transport.ReplaceVideo(prepare, frame)
		if err != nil {
			err = fmt.Errorf("publish replacement live track: %w", err)
		}
	} else {
		err = fmt.Errorf("open replacement encoder: %w", err)
	}
	cancel()
	if err == nil {
		// 此时新轨已经成功交付首个可恢复样本。
		// 同一个房间中的音频控制对象与已订阅音轨不需要重建。
		s.update(frame, quality, transport.VideoSID())
		return "COMPLETED", nil
	}
	// 会话取消优先，不在退出过程中重新申请资源。
	// 信令状态不确定时，退房保证撤销可能留下的轨道。
	if ctx.Err() != nil || errors.Is(err, rtc.ErrDisconnected) {
		return "MEDIA_ERROR", err
	}
	// 新编码/发布失败只回滚本次观看。主录像仍由原通道交付。
	restore, stop := context.WithTimeout(ctx, 3*time.Second)
	defer stop()
	// 在原轨恢复时仍使用原始编码规格和采集时钟。
	// 跨本地编码器实例的 PTS 若回退，RTC 会拒绝该恢复。
	// 旧源也不可用时交给观看退出路径释放设备资源。
	old, restoreErr := v.open(restore, s.Quality)
	if restoreErr == nil {
		restoreErr = transport.PublishVideo(restore, old)
	}
	if restoreErr != nil {
		return "MEDIA_ERROR", errors.Join(err, fmt.Errorf("restore previous live source: %w", restoreErr))
	}
	slog.Warn("live quality restored previous track", "requested_quality", quality,
		"restored_quality", s.Quality, "error", err)
	return "MEDIA_ERROR", nil
}

// decodeLiveQuality 只接受共享协议的对象 payload、序号和有效期。
func decodeLiveQuality(wire audio.ControlEnvelope) (liveQualityRequest, string) {
	// 有效期用 Unix 秒，与 SDK 采集 PTS 和 RTP 时钟独立。
	// 序号用客户端可精确表示的正整数，避免浮点转换改变水位。
	seq, ts, expires, valid := wire.RequestTiming()
	if !valid {
		return liveQualityRequest{}, "BAD_PAYLOAD"
	}
	// 输入对象只留下用于执行与幂等的语义，不在会话日志保留原包。
	req := liveQualityRequest{seq: seq, ts: ts, expires: expires}
	// 档位使用固定线枚举。参数必须是对象且包含非空的档位名。
	var payload map[string]json.RawMessage
	if json.Unmarshal(wire.Payload, &payload) != nil ||
		json.Unmarshal(payload["quality"], &req.quality) != nil || req.quality == "" {
		return req, "BAD_PAYLOAD"
	}
	return req, ""
}

// receive 串行处理画质控制。先重放原 ACK，再判断新请求的时效和序号。
func (c *liveQualityControl) receive(ctx context.Context, packet liveQualityPacket, device, session string,
	video *liveVideo, transport rtc.Client) error {
	// 入队和执行之间参与者可能已离开，在这里复核 SDK 的房间事实。
	// 不能从 payload 内的身份文本授予已离房的设备控制权。
	if !transport.LiveViewerPresent(packet.sender) {
		return nil
	}
	// 共用已对音频控制上线的信封验证，协议版本和 topic 一致。
	// 非法字节、重复键及方向不匹配时不接单也不返回任意状态。
	wire, ok := audio.DecodeControlEnvelope(packet.body)
	if !ok || wire.Type != "live.quality.set" {
		return nil
	}
	// 有可信当前发送者但目标不符时回复可关联的失败码。
	// 该包既不执行媒体操作也不占后续新请求的序号。
	if wire.Device != device || wire.Session != session {
		return c.reply(ctx, transport, packet.sender, device, session, wire.ID, "SESSION_MISMATCH", &c.state, nil)
	}
	req, code := decodeLiveQuality(wire)
	// 按真实发送者隔离重投语义，防止另一位观看者命中原始回执。
	// 边界内只比较有限长度的已验证标识。
	key := [2]string{packet.sender, wire.ID}
	now := time.Now()
	// 固定容量允许直接扫描过期结果，不额外保留清理任务。
	// 淘汰使用带单调信息的时间，与线协议墙钟判断无关。
	for id, reply := range c.replies {
		if now.Sub(reply.acceptedAt) >= time.Minute {
			delete(c.replies, id)
		}
	}
	// 缓存命中在时间和水位检查之前，允许确认已成功但 ACK 丢失的动作。
	// 同 ID 携带不同语义不能覆盖或再次执行原动作。
	if old, recorded := c.replies[key]; recorded {
		if code == "" && req == old.request {
			return sendLiveQuality(ctx, transport, packet.sender, session, wire.ID, old.packet)
		}
		code = "BAD_PAYLOAD"
	}
	// 即使最终回执已过期，当前会话水位仍防止旧序号重做。
	// 只为实际处理过的观看者登记状态，数量固定。
	watermark, known := c.viewers[packet.sender]
	nowSeconds := float64(now.UnixNano()) / 1e9
	switch {
	case code != "":
	// 新请求过期和时钟异常超前使用正式错误码。
	// 接单期限只限制启动动作，不能撤销已开始的硬件清理。
	case req.expires <= nowSeconds || req.expires > nowSeconds+10:
		code = "EXPIRED"
	case req.seq <= watermark:
		code = "STALE_SEQ"
	// 容量不足明确拒绝，本次不打开编码器，也不占用其他观看的权限。
	case len(c.replies) >= 32 || !known && len(c.viewers) >= 8:
		code = "BUSY"
	default:
		// 已接单的序号即使媒体执行失败也消费。同一时刻最多有一项切换。
		// 在源切换前登记水位，避免转码失败后由乱序请求悄悄覆盖新意图。
		c.viewers[packet.sender] = req.seq
		// 校验协议枚举和本板实际能力。720p 配置仅支持标准档。
		// App 固定展示四档，资源或板型限制由这次切档回执告知。
		slog.Info("live quality request received", "session_id", session,
			"req_id", wire.ID, "quality", req.quality)
		_, supported := req.quality.Profile()
		var switchErr error
		switch {
		case !supported || !video.multistream && req.quality != media.QualityStandard:
			code = "UNSUPPORTED_QUALITY"
		case req.quality == c.state.Quality:
			// 同档重复设置正常完成，避免无意义地消耗 SID 或切断画面。
			code = "COMPLETED"
		default:
			// 改变规格须经过真实的源准备与新轨首帧确认。
			code, switchErr = video.switchQuality(ctx, transport, &c.state, req.quality)
		}
		// 无法恢复时先尝试返回失败码。旧轨实际状态不确定，省略状态以免绑定错误 SID。
		state := &c.state
		if switchErr != nil {
			slog.Warn("live quality switch interrupted", "session_id", session,
				"req_id", wire.ID, "quality", req.quality, "error", switchErr)
			state = nil
		}
		replyErr := c.reply(ctx, transport, packet.sender, device, session, wire.ID, code, state,
			&liveQualityReply{request: req, acceptedAt: now})
		return errors.Join(switchErr, replyErr)
	}
	// 不被接纳的请求不保留可执行状态。
	return c.reply(ctx, transport, packet.sender, device, session, wire.ID, code, &c.state, nil)
}

// reply 关联原 reqId。状态只在可以确认仍生效时返回。
func (c *liveQualityControl) reply(ctx context.Context, transport rtc.Client, to, device, session, ackOf, code string,
	state *liveQualityState, save *liveQualityReply) error {
	// ACK 自身有编号，客户端用 ackOf 匹配发出的业务请求。
	// 失败回执的尺寸和 SID 仍描述当前设备事实，而非请求希望切到的档。
	c.ackSequence++
	// 与音频协议复用字段定义，分别保留本控制类自身的回执序号。
	body, err := json.Marshal(audio.ControlResponse{
		Schema: 1, Topic: audio.Topic, Type: "ack", ID: "live-" + strconv.FormatUint(c.ackSequence, 10), AckOf: ackOf,
		Session: session, Device: device, Source: "device", Target: "viewer", Sequence: c.ackSequence,
		Timestamp: float64(time.Now().UnixNano()) / 1e9,
		Payload: struct {
			OK    bool              `json:"ok"`
			Code  string            `json:"code"`
			State *liveQualityState `json:"state,omitempty"`
		}{code == "COMPLETED", code, state},
	})
	if err != nil {
		return err
	}
	// 先登记结果再执行可能失败的发送。
	// 同一请求不会因为临时数据发送失败再次占用硬编。
	if save != nil {
		slog.Info("live quality result", "session_id", session, "req_id", ackOf, "code", code)
		save.packet = body
		c.replies[[2]string{to, ackOf}] = *save
	}
	// 发送与源切换串行收口，当前包确认前不会触发后一个切档。
	return sendLiveQuality(ctx, transport, to, session, ackOf, body)
}

// sendLiveQuality 避免向已经离开房间的观看者发结果。暂时发送失败可用原包重试。
func sendLiveQuality(ctx context.Context, transport rtc.Client, to, session, ackOf string, body []byte) error {
	// 发送 SDK 调用前复核受众，避免向已退房的观看者广播。
	// 底层错误只记阶段和会话，不写原始协议或凭据。
	if !transport.LiveViewerPresent(to) {
		slog.Warn("live quality ACK recipient left", "session_id", session, "req_id", ackOf)
		return nil
	}
	if err := transport.SendLiveData(ctx, to, body); err != nil {
		slog.Warn("live quality ACK send failed", "session_id", session, "req_id", ackOf, "error", err)
		if errors.Is(err, rtc.ErrDisconnected) {
			return err
		}
		return nil
	}
	slog.Info("live quality ACK sent", "session_id", session, "req_id", ackOf)
	return nil
}
