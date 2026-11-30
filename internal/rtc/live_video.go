// 同一个直播房间内可切换硬编视频轨道，并定向传递控制状态。
package rtc

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/livekit/protocol/livekit"
	lksdk "github.com/livekit/server-sdk-go/v2"
	"github.com/pion/rtcp"
	"github.com/pion/webrtc/v4"
	sample "github.com/pion/webrtc/v4/pkg/media"
)

// installLiveCallbacks 与已安装的语音接收回调共存，控制身份来自 LiveKit 参与者。
// SDK room 回调在网络线程执行，不能等待录像文件、编码器或 DataChannel 发送。
// 先核对可靠控制的主题和固定字节上限，再读唯一的用于分路的类型。
// 现有音频接收器仍负责它自己的队列和端点撤销。
func (c *client) installLiveCallbacks(cb *lksdk.RoomCallback) {
	if c.options.OnLiveData == nil {
		return
	}
	// 保留原回调引用，安装画质分流后音频仍从相同的数据订阅进来。
	// 回调的安装在连接建立前完成。
	voice := cb.OnDataPacket
	cb.OnDataPacket = func(data lksdk.DataPacket, params lksdk.DataReceiveParams) {
		// 只处理 SDK 用户数据类型，语音活动等系统包不提供控制正文。
		// 直接检查 UserDataPacket 的 topic，避免历史 SDK 字段的不同步。
		packet, ok := data.(*lksdk.UserDataPacket)
		if !ok || packet.Topic != audio.Topic || len(packet.Payload) == 0 || len(packet.Payload) > audio.MaxPacket {
			return
		}
		// 现有音频和画质共用协议 topic，按 type 分派，避免同一请求触发两份 ACK。
		// 这里只读取路由字段，完整合法性和幂等检查留给观看工作者。
		var route struct {
			Type string `json:"type"`
		}
		if json.Unmarshal(packet.Payload, &route) != nil || route.Type != "live.quality.set" {
			// 音频消息由现有控制器检查类型和授权，画质工作者只接收自己的请求。
			voice(data, params)
			return
		}
		// 平台提供的当前房间参与者才是控制来源。
		// 来自服务端的无参与者数据不能凭 JSON 声明获得设备操作权。
		if params.Sender == nil {
			return
		}
		// SDK 两种身份表示均非空时必须相符，以免错误归属回执或硬件操作。
		// 这里使用的是当前观看房间的 SDK 实例。
		sender := params.Sender.Identity()
		if params.SenderIdentity != "" && sender != params.SenderIdentity {
			return
		}
		c.mu.Lock()
		// 在锁内取得当前会话快照，锁外才复制和投递。
		// 播放器工作者执行前会再次检查参与者是否还在房间。
		allowed := !c.closed && audio.ValidViewer(sender, c.session)
		c.mu.Unlock()
		if allowed {
			// SDK 可在回调返回后复用原始载荷内存。
			// 只复制此前确认有界的正文，回调不会在这里登记业务结果。
			c.options.OnLiveData(sender, append([]byte(nil), packet.Payload...))
		}
	}
}

// videoCapability 统一直播和回放的 RTP 能力声明。H.264 SDP 使用实际 SPS，
// H.265 使用与当前 Pion 注册一致的 HEVC 能力并通过码流传递恢复参数。
func videoCapability(format media.VideoFormat) (webrtc.RTPCodecCapability, error) {
	switch format.Codec {
	case media.CodecH265:
		return webrtc.RTPCodecCapability{MimeType: webrtc.MimeTypeH265, ClockRate: 90000}, nil
	case media.CodecH264:
		if len(format.Profile) != 6 {
			return webrtc.RTPCodecCapability{}, errors.New("actual H264 profile-level-id is required")
		}
		for _, c := range format.Profile {
			if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f') {
				return webrtc.RTPCodecCapability{}, errors.New("invalid H264 profile-level-id")
			}
		}
		return webrtc.RTPCodecCapability{MimeType: webrtc.MimeTypeH264, ClockRate: 90000,
			SDPFmtpLine: fmt.Sprintf("level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=%s", format.Profile)}, nil
	default:
		return webrtc.RTPCodecCapability{}, errors.New("unsupported RTP video codec")
	}
}

// publishVideoTrack 只在收到服务端 SID 且发送轨绑定后移交轨道所有权。
// 首次发布和切档共享相同的能力声明边界。
// 分辨率来自有效 AU，H.264 profile-level-id 从已核对的 SPS 取得。
// 轨道对象临时归本方法持有，成功返回才移交。
func (c *client) publishVideoTrack(ctx context.Context, room *lksdk.Room, f media.VideoFormat) (*lksdk.LocalTrack, string, error) {
	if err := ctx.Err(); err != nil {
		return nil, "", err
	}
	capability, err := videoCapability(f)
	if err != nil {
		return nil, "", err
	}
	// 两种视频编码使用 90 kHz 时钟。反馈回调只提示被选中的视频源。
	track, err := lksdk.NewLocalSampleTrack(capability, lksdk.WithRTCPHandler(func(packet rtcp.Packet) {
		switch packet.(type) {
		// 同一观看的 RTCP 可先于客户端收到新 SID 回来，提示只会合并到已选编码源。
		case *rtcp.PictureLossIndication, *rtcp.FullIntraRequest:
			if c.options.OnKeyframeRequest != nil {
				_ = c.options.OnKeyframeRequest()
			}
		}
	}))
	if err != nil {
		return nil, "", errors.New("cannot construct encoded video track")
	}
	// SDK 发布方法不接收 context，准备超时先断房再等待唯一辅助调用退出。
	// 无法在未知 SID 的阶段安全重放发布，重复提交可能让设备保留多条轨道。
	// 辅助任务的结果只包含实际发布对象或 SDK 错误。
	// 未取得 SID 无法安全按通道取消，必须撤销房间。
	type published struct {
		publication *lksdk.LocalTrackPublication
		err         error
	}
	// 通道容量一允许 SDK 在逻辑调用者准备退出时先提交结果。
	// 同一个观看工作者不会并发提交其他换轨。
	done := make(chan published, 1)
	go func() {
		// 轨道名称和 Camera source 沿用旧版客户端订阅习惯。
		publication, err := room.LocalParticipant.PublishTrack(track, &lksdk.TrackPublicationOptions{
			Name: "ipc-camera", Source: livekit.TrackSource_CAMERA,
			VideoWidth: int(f.Width), VideoHeight: int(f.Height),
		})
		done <- published{publication, err}
	}()
	// SDK 返回成功的发布对象前，不信任本地轨道 ID 可以在远端匹配。
	// 如果发布调用晚返回，取消路径仍等它确认退出。
	var result published
	select {
	case <-ctx.Done():
		_ = c.Close()
		<-done
		_ = track.Close()
		return nil, "", errors.Join(ErrDisconnected, ctx.Err())
	case result = <-done:
	}
	// 无法区分网络丢失答复与服务端尚未提交。
	// 返回断开分类，让上层一致撤销当前观看。
	if result.err != nil {
		_ = track.Close()
		// SDK 未返回 SID，无法确认是否已在服务端创建，结束房间以清理。
		return nil, "", ErrDisconnected
	}
	// 服务端 SID 与 PeerConnection 真实可用是两个准备阶段。
	// 轮询同时检查轨道已经绑定，防止把信令 ACK 当成首帧已可发送。
	sid := result.publication.SID()
	// 轮询时限来自已经建立的观看准备预算。
	ticker := time.NewTicker(25 * time.Millisecond)
	defer ticker.Stop()
	for {
		// 网络对象可能在房间关闭过程中变为 nil，不能只检查绑定标志。
		pc := room.LocalParticipant.GetPublisherPeerConnection()
		// 调用者取消后即使连接刚可用，仍不把新轨道提交为正常切换。
		if pc != nil && pc.ConnectionState() == webrtc.PeerConnectionStateConnected && track.IsBound() && ctx.Err() == nil {
			return track, sid, nil
		}
		select {
		case <-ctx.Done():
			if dropVideoTrack(room, track, sid) != nil {
				return nil, "", ErrDisconnected
			}
			return nil, "", ctx.Err()
		case <-ticker.C:
		}
	}
}

// dropVideoTrack 回收临时或已被替换的轨道。信令失败时调用方结束房间。
// SDK 本地 Unpublish 和轨道自身 Close 均需要调用，确保 SDK 与 Go 资源配对。
func dropVideoTrack(room *lksdk.Room, track *lksdk.LocalTrack, sid string) error {
	// SID 取自此房间已经确认的 publication，不接受外部输入标识。
	err := room.LocalParticipant.UnpublishTrack(sid)
	_ = track.Close()
	return err
}

// ReplaceVideo 在新轨道成功写入首个 IDR 后提交 SID，再撤下旧轨道。
func (c *client) ReplaceVideo(ctx context.Context, first media.Frame) error {
	// 新轨从实际编码的可恢复 IDR 开始，并沿用建会选择的编码。
	key, profile, err := media.InspectVideo(first)
	format := media.VideoFormat{Width: first.Width, Height: first.Height, Codec: media.VideoCodecForKind(first.Kind),
		DurationUS: first.DurationUS, Profile: profile}
	if err != nil || !key ||
		first.TimestampUS == 0 || first.DurationUS == 0 || !media.SupportedLiveSize(first.Width, first.Height) {
		return errors.New("invalid first video sample for live quality change")
	}
	c.mu.Lock()
	// 锁内取得旧轨和房间引用，避免与 Close 变更所有权交错。
	// 新发布必然发生在本来就可用的观看房间内。
	room, oldTrack, oldSID := c.room, c.track, c.videoSID
	ready := !c.closed && oldTrack != nil
	codec := c.videoFormat.Codec
	c.mu.Unlock()
	// 已经断开的客户不能请求新轨或修改原视频时钟。
	if !ready {
		return ErrDisconnected
	}
	if format.Codec != codec {
		return errors.New("invalid first video sample for live quality change")
	}
	// 先建立新轨，随后才撤销旧轨，保留编码准备失败时的原 SID。
	// 固定一份临时轨道使资源上界独立于切换请求次数。
	track, sid, err := c.publishVideoTrack(ctx, room, format)
	if err != nil {
		return err
	}
	// 新轨第一次 RTP 使用本场随机初始值，新 SSRC 与旧轨时间轴独立。
	// 不能将收到 SDK 发布对象等同于首帧交付。
	err = track.WriteSample(sample.Sample{Data: first.Payload, Duration: time.Duration(first.DurationUS) * time.Microsecond, PacketTimestamp: c.base}, nil)
	// 新轨已 publish 但未成功交付时只回收该轨图片资源。
	// 旧轨状态在锁内仍指向旧 SID，允许工作者按旧档恢复。
	if err != nil || ctx.Err() != nil {
		if dropVideoTrack(room, track, sid) != nil {
			return ErrDisconnected
		}
		return errors.New("replacement first video sample was not delivered")
	}
	c.mu.Lock()
	// 关闭与新轨交接串行，迟到的首帧成功不能恢复旧会话。
	if c.closed {
		c.mu.Unlock()
		_ = track.Close()
		return ErrDisconnected
	}
	// 当前轨状态由同一个锁一次更新。
	// 发布调用串行约束保证后续帧只能对应新的时间轴。
	c.track, c.videoSID = track, sid
	// 之后写入的样本仍核对这里提交的尺寸，不从外部信令猜规格。
	c.videoFormat = format
	// 首个新样本已经成功写入。
	// 后续样本按新编码 PTS 的差值映射到 90 kHz，而非复用旧档的 PTS 水位。
	c.firstPTS, c.lastPTS = first.TimestampUS, first.TimestampUS
	c.mu.Unlock()
	// 提交新 SID 后再撤旧。
	// 旧轨撤销错误不能回报正常换轨，以免客户端继续接到两条同名轨道。
	if dropVideoTrack(room, oldTrack, oldSID) != nil {
		return ErrDisconnected
	}
	return nil
}

// VideoSID 在锁内读取当前轨道 SID，未就绪或已关闭时为空。
// 状态读者无需了解底层 track publication 对象，也不会延长它们的生命周期。
func (c *client) VideoSID() string {
	c.mu.Lock()
	// SID 快照供业务回执使用，这里不持锁执行任何网络操作。
	defer c.mu.Unlock()
	return c.videoSID
}

// LiveViewerPresent 使用房间实际参与者复核当前授权，避免处理离房前排队的请求。
// 当前房间中的 viewer 资格与平台建会提供的 session 后缀同时约束控制。
// 离房复核只读取本地 SDK 参与者表，不发平台网络请求。
func (c *client) LiveViewerPresent(identity string) bool {
	c.mu.Lock()
	room := c.room
	allowed := !c.closed && c.track != nil && audio.ValidViewer(identity, c.session)
	c.mu.Unlock()
	// 先经过连接状态门禁，未 Join 的 Room 或旧房间不能凭缓存参与者继续接受控制。
	return allowed && room.GetParticipantByIdentity(identity) != nil
}

// SendLiveData 只发送定向可靠结果，发送卡住时断开房间并等 SDK 退出。
// 结果只经当前已授权房间发出，SDK 填入真实 device identity。
// 回执正文是服务端固定构造的信封，从未直接转发用户请求。
func (c *client) SendLiveData(ctx context.Context, to string, payload []byte) error {
	c.mu.Lock()
	room := c.room
	// 同一个检查阻止异房间目的地和已撤销房间发包。
	// 真正目标路由设置为单一参与者 identity。
	allowed := !c.closed && c.track != nil && audio.ValidViewer(to, c.session)
	c.mu.Unlock()
	// 校验整个控制包大小，不单独给新媒体字段扩容。
	if !allowed || len(payload) == 0 || len(payload) > audio.MaxPacket {
		return ErrDisconnected
	}
	// 发送结果在单槽返回，由当前串行的控制工作者等待。
	done := make(chan error, 1)
	go func() {
		// 状态回执走可靠 DataChannel，丢失时客户端可用原包确认。
		done <- room.LocalParticipant.PublishDataPacket(lksdk.UserData(payload),
			lksdk.WithDataPublishReliable(true), lksdk.WithDataPublishDestination([]string{to}), lksdk.WithDataPublishTopic(audio.Topic))
	}()
	// 目标通常是已加入房间的 viewer，不为发送队列占用额外长期重试任务。
	timeout := time.NewTimer(time.Second)
	defer timeout.Stop()
	select {
	// 底层 SDK 失败映射为稳定错误，业务层决定能否保留本场及缓存。
	case err := <-done:
		if err != nil {
			return errors.New("live quality control transmission failed")
		}
		return nil
	case <-ctx.Done():
	case <-timeout.C:
	}
	_ = c.Close()
	<-done
	return ErrDisconnected
}
