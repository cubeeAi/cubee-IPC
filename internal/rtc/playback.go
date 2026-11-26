// 回放 RTC 独立于现场直播，不在入房时发布摄像头或开启音频采集。
// 控制通道、轨道所有权与关闭由本对象管理；媒体由单个读取工作者写入。
package rtc

import (
	"context"
	"crypto/rand"
	"encoding/binary"
	"errors"
	"log/slog"
	"sync"
	"sync/atomic"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/playback"
	"github.com/livekit/protocol/livekit"
	lklog "github.com/livekit/protocol/logger"
	lksdk "github.com/livekit/server-sdk-go/v2"
	"github.com/pion/rtcp"
	"github.com/pion/webrtc/v4"
	sample "github.com/pion/webrtc/v4/pkg/media"
)

// PlaybackOptions 只包含当前观看的可信身份和轻量通知。
// 接收回调不能调用磁盘或硬件；队列满由上层取消整个观看。
// ViewerIdentity 来自可信平台凭据，不能由轨道发布者 metadata 指定。
// OnPacket 必须快速返回，上层只复制进入固定输入队列。
// OnDisconnected 只发出取消，不能等待本对象的 Close 完成。
// 音频采集与发话回调均不存在，避免继承直播的现场权限。
type PlaybackOptions struct {
	// SessionID 仅用于关联受控诊断，不能代替实际凭据和发送者验证。
	SessionID      string
	ViewerIdentity string
	OnPacket       func(string, string, []byte)
	OnDisconnected func()
}

// PlaybackTransport 只拥有一个回放房间和当前代次的一组音视频轨道。
// gen 原子门禁使迟到的旧工作者不能继续发送或提交新轨道。
// mu 只保护 SDK 对象引用和 closed 状态，不包围信令网络调用。
// room 在 Join 中登记所有权，关闭能中断仍在进行的认证。
// track 在发布前登记，失败路径也能统一回收。
// sid 只有 PublishTrack 成功后写入，不从客户端请求读取。
// done 允许并发关闭者等待首个 Close 完成。
// gen 由控制循环原子更新，媒体工作者只读取门禁。
// needKey 由 RTCP 回调设置，媒体工作者在下一 IDR 复位。
// base 是随机 RTP 起点，last 属于当前轨道的单调时钟。
// video 在 Start 从录像恢复帧确定，与当前摄像头格式独立。
// Start、Write、Stop 串行执行，Close 可以从取消路径并发调用。
type PlaybackTransport struct {
	// SDK 回调只更新原子计数，结束时再在普通工作者中输出汇总。
	// 错误 topic、包长和发送者分别计数，不保留任何原始正文。
	// 计数只覆盖本次房间，不从其他观看沿用历史值。
	// 成功收包不等于业务接受，具体 ACK 由控制循环单独记录。
	dataReceived   atomic.Uint64
	dataRejected   atomic.Uint64
	senderRejected atomic.Uint64
	options        PlaybackOptions
	mu             sync.Mutex
	room           *lksdk.Room
	track          *lksdk.LocalTrack
	sid            string
	audioTrack     *lksdk.LocalTrack
	audioSID       string
	audioBase      uint32
	audioLast      uint64
	closed         bool
	done           chan struct{}
	// viewerReady 只接纳本次授权身份；SDK 回调不等待控制或读卡工作者。
	viewerReady chan struct{}
	viewerOnce  sync.Once
	// dataReady 只由唯一发送者修改，首个主动包可能触发 SDK 发布连接协商。
	dataReady bool
	gen       atomic.Uint64
	needKey   atomic.Bool
	// base/last 只在媒体工作者串行调用 Start/Write 时访问。
	base  uint32
	last  uint64
	video media.VideoFormat
}

// NewPlayback 创建无连接对象，不猜测录像的 SPS profile。
// 实际 profile 到打开录像并获得首个 IDR 时才读取。
// 本构造不会新建任何硬件进程或访问板卡通道。
// 沿用现有受控 SDK 日志及信令拨号配置，不添加公共信令。
// 创建对象时尚不知道录像 codec，因此不发布占位视频。
// 关闭信号提前创建，未入房就取消也能正常收口。
func NewPlayback(options PlaybackOptions) *PlaybackTransport {
	quietSDK.Do(func() { lksdk.SetLogger(lklog.GetDiscardLogger()); configureSignalDialer() })
	return &PlaybackTransport{options: options, done: make(chan struct{}), viewerReady: make(chan struct{})}
}

// Invalidate 仅写入代次，不在控制循环做网络和磁盘工作。
// 这里只推进内存意图门禁，不立即执行 UnpublishTrack。
// 真正的旧轨道回收仍由唯一媒体工作者串行完成。
// 新代次在旧任务清理前不会创建第二个有效发送器。
func (p *PlaybackTransport) Invalidate(generation uint64) { p.gen.Store(generation) }

// Join 只建立控制房间，禁止自动订阅任何现场或客户端媒体。
// 取消先断房再等待 SDK 返回，不能遗留脱离观看生命周期的 Join。
// 只接收服务端签发的凭据，不从设备生成 JWT。
// wss URL、Token 长度及入房有效期先经公共校验。
// 业务会话与用途由设备层预先核对，本层再核对实际入房结果。
// SDK UserDataPacket 与接收参数提供的 identity 必须一致。
// 非回放 topic 和超预算报文在复制前丢弃。
// 只给冻结的 viewerIdentity 投递包，不接受同后缀其他用户。
// 观看者离开、重连开始和网络断开均使本次授权失效。
// 取消不能只返回 context 错误，须等待 SDK Join 真正结束。
// 控制房间没有占位摄像头轨道，startPlayback 的 DONE 不代表媒体首帧。
// 自动订阅关闭，客户端发布的任何音频都不会送到设备扬声器。
func (p *PlaybackTransport) Join(ctx context.Context, credentials cubee.SessionCredentials) error {
	// 入房前保持 TLS 与有效期检查，不为联调放宽证书或使用明文地址。
	// 凭据错误只返回受控诊断，不向日志回显 Token。
	if err := ValidateCredentials(credentials); err != nil {
		return err
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	cb := lksdk.NewRoomCallback()
	cb.OnParticipantConnected = func(participant *lksdk.RemoteParticipant) {
		p.observeViewer(participant.Identity())
	}

	cb.OnDataPacket = func(data lksdk.DataPacket, params lksdk.DataReceiveParams) {
		packet, ok := data.(*lksdk.UserDataPacket)
		// 检查在上层复制前完成，其他 data topic 不占用回放队列。
		// SDK 信令、语音退出和直播听音包不会进入历史播放状态机。
		if !ok {
			return
		}
		p.dataReceived.Add(1)
		if packet.Topic != playback.Topic || len(packet.Payload) > playback.MaxPacket {
			p.dataRejected.Add(1)
			return
		}
		sender := params.SenderIdentity
		if params.Sender != nil {
			actual := params.Sender.Identity()
			// 两个 SDK 来源若矛盾就丢弃，不从 JSON 的 source 字段补全。
			// 身份字符串必须来自当前认证连接，不能只比较 viewer 前缀。
			if sender != "" && sender != actual {
				p.senderRejected.Add(1)
				return
			}
			sender = actual
		}
		if sender == p.options.ViewerIdentity && p.options.OnPacket != nil {
			p.observeViewer(sender)
			p.options.OnPacket(sender, packet.Topic, packet.Payload)
		} else {
			p.senderRejected.Add(1)
		}
	}
	// 只有冻结的真实观看者离房才收口，其他参与者不影响本次授权。
	cb.OnParticipantDisconnected = func(participant *lksdk.RemoteParticipant) {
		if participant.Identity() == p.options.ViewerIdentity && p.options.OnDisconnected != nil {
			p.options.OnDisconnected()
		}
	}
	cb.OnDisconnected = p.options.OnDisconnected
	cb.OnReconnecting = p.options.OnDisconnected
	room := lksdk.NewRoom(cb)
	p.mu.Lock()
	// 实例只拥有一次入房尝试，失败重用可能携带旧回调或旧授权。
	// 新建观看需要新实例和新的平台会话身份。
	if p.closed || p.room != nil {
		p.mu.Unlock()
		room.Disconnect()
		return ErrDisconnected
	}
	p.room = room
	p.mu.Unlock()
	done := make(chan error, 1)
	go func() {
		done <- room.JoinWithToken(credentials.LiveKitURL, credentials.Token, lksdk.WithAutoSubscribe(false), lksdk.WithConnectTimeout(10*time.Second), lksdk.WithRetransmitBufferSize(128))
	}()
	select {
	case <-ctx.Done():
		_ = p.Close()
		<-done
		room.Disconnect()
		return ctx.Err()
	case err := <-done:
		if err != nil {
			_ = p.Close()
			return errors.New("playback authenticated join failed")
		}
	}
	if ctx.Err() != nil {
		_ = p.Close()
		return ctx.Err()
	}
	// 平台响应中的绑定还需与 LiveKit 实际结果比较。
	// 有效 JWT 不能成为加入另一房间或身份的充分条件。
	if room.Name() != credentials.Room || room.LocalParticipant.Identity() != credentials.Identity {
		_ = p.Close()
		return errors.New("playback room or identity mismatch")
	}
	// 在发布第一条轨道前限定订阅者；观看者身份来自后端本次授权。
	room.LocalParticipant.SetSubscriptionPermission(&livekit.SubscriptionPermission{TrackPermissions: []*livekit.TrackPermission{{ParticipantIdentity: p.options.ViewerIdentity, AllTracks: true}}})
	// 观看端可能先入房；补查当前参与者以覆盖已经完成的入房。
	if viewer := room.GetParticipantByIdentity(p.options.ViewerIdentity); viewer != nil {
		p.observeViewer(viewer.Identity())
	}
	return nil
}

// observeViewer 以 SDK 身份唤醒本次控制和起播，重复回调无需排队。
func (p *PlaybackTransport) observeViewer(identity string) {
	if identity == p.options.ViewerIdentity {
		p.viewerOnce.Do(func() { close(p.viewerReady) })
	}
}

// ViewerReady 在 SDK 观察到已授权观看者后关闭，调用方仍须等待本端完成 Join。
func (p *PlaybackTransport) ViewerReady() <-chan struct{} { return p.viewerReady }

// Start 从实际首帧构造编码能力，发布新 SID 并等待传输真正可写。
// 首帧由本方法交付 SDK，返回成功不等于观看端已经显示。
// 参数 first 必须为当前读取器提供的完整可恢复 IDR。
// profile-level-id 直接取自 SPS，不把固定 Baseline 文本当实际能力。
// 每次 Start 都创建新 LocalTrack，由服务器分配新 SID。
// RTP 初始值取密码学随机源，失败不回退到固定零。
// RTCP 回调只设置恢复标志，不能读取 TF 或操作摄像头。
// 发布操作不能与上一读取器的清理重叠。
// 先登记 track，再执行网络发布，让并发取消能找到半成品。
// PublishTrack 辅助调用只有一个，不随超时重复派生。
// 准备取消会断房并等待该辅助调用返回，避免迟到发布。
// 发布返回后复核代次，已过时的轨道只能取消发布。
// SID 成功不代表媒体链路就绪，还要等绑定与 PeerConnection 连接。
// 等待使用当前动作准备上下文，不能无限等待订阅。
// 首帧成功写入以后才返回实际 SID 给状态机。
// 返回错误的分支不把半初始化轨道留给后续 resume 使用。
func (p *PlaybackTransport) Start(ctx context.Context, generation uint64, first media.Frame) (string, error) {
	key, profile, err := media.InspectVideo(first)
	if err != nil || !key || first.DurationUS == 0 || first.TimestampUS == 0 || ctx.Err() != nil || p.gen.Load() != generation {
		return "", errors.New("invalid playback recovery frame or generation")
	}
	format := media.VideoFormat{Codec: media.VideoCodecForKind(first.Kind), Width: first.Width, Height: first.Height, Profile: profile}
	capability, err := videoCapability(format)
	if err != nil {
		return "", err
	}
	var seed [4]byte
	if _, err = rand.Read(seed[:]); err != nil {
		return "", err
	}
	p.base, p.last, p.video = binary.LittleEndian.Uint32(seed[:]), 0, format
	p.needKey.Store(false)
	track, err := lksdk.NewLocalSampleTrack(capability, lksdk.WithRTCPHandler(func(packet rtcp.Packet) {
		switch packet.(type) {
		case *rtcp.PictureLossIndication, *rtcp.FullIntraRequest:
			p.needKey.Store(true)
		}
	}))
	if err != nil {
		return "", errors.New("cannot construct playback video track")
	}
	publishStarted := time.Now()
	sid, err := p.publish(ctx, generation, track, &p.track, &p.sid, &lksdk.TrackPublicationOptions{Name: "playback.video", Stream: "playback", Source: livekit.TrackSource_CAMERA, VideoWidth: int(first.Width), VideoHeight: int(first.Height)})
	if err != nil {
		return "", err
	}
	// 发布对象返回还不足以完成打开，首个 IDR 必须实际交给发送 SDK。
	// 失败会先取消发布，再向控制器返回准备失败。
	writeStarted := time.Now()
	if err = p.Write(ctx, generation, first); err != nil {
		_ = p.Stop()
		return "", err
	}
	// 首个 IDR 交给 SDK 后才记录媒体发送成功，不宣称客户端已呈现。
	slog.Info("playback first IDR transmitted", "session_id", p.options.SessionID, "generation", generation, "video_track_sid", sid,
		"publish_ms", writeStarted.Sub(publishStarted).Milliseconds(), "first_idr_write_ms", time.Since(writeStarted).Milliseconds())
	return sid, nil
}

// StartAudio 创建独立的 48 kHz RTP 时钟，与同代视频使用同一个 LiveKit stream。
// 只在可信会话授权且录像含 AAC 时调用，不占用现场麦克风通道。
func (p *PlaybackTransport) StartAudio(ctx context.Context, generation uint64) (string, error) {
	var seed [4]byte
	if _, err := rand.Read(seed[:]); err != nil {
		return "", err
	}
	p.audioBase, p.audioLast = binary.LittleEndian.Uint32(seed[:]), 0
	track, err := lksdk.NewLocalSampleTrack(webrtc.RTPCodecCapability{MimeType: webrtc.MimeTypeOpus, ClockRate: 48000, Channels: 2, SDPFmtpLine: "minptime=10;useinbandfec=1;stereo=0;sprop-stereo=0"})
	if err != nil {
		return "", err
	}
	return p.publish(ctx, generation, track, &p.audioTrack, &p.audioSID, &lksdk.TrackPublicationOptions{Name: "playback.audio", Stream: "playback", Source: livekit.TrackSource_MICROPHONE, DisableDTX: true})
}

// publish 在同一锁内登记对应轨道与服务端 SID，取消即撤回可能迟到的发布。
// 等待绑定有准备期限；视频和音频都必须经同一条已连接的发布连接。
func (p *PlaybackTransport) publish(ctx context.Context, generation uint64, track *lksdk.LocalTrack, slot **lksdk.LocalTrack, sidSlot *string, options *lksdk.TrackPublicationOptions) (string, error) {
	p.mu.Lock()
	// 在登记轨道前再次复核所有权，覆盖构造期间发生的取消。
	// 若旧 track 尚未清理，不能为满足拖动请求强行覆盖指针。
	if p.closed || p.room == nil || *slot != nil || p.gen.Load() != generation {
		p.mu.Unlock()
		_ = track.Close()
		return "", ErrDisconnected
	}
	room := p.room
	*slot = track
	p.mu.Unlock()
	// SDK 发布在一个辅助调用内完成；超时断房并等待其真正退出。
	// 后续读取器必须等待此 Start 完成，不制造无限后台发布。
	type published struct {
		pub *lksdk.LocalTrackPublication
		err error
	}
	done := make(chan published, 1)
	go func() {
		pub, e := room.LocalParticipant.PublishTrack(track, options)
		done <- published{pub, e}
	}()
	var result published
	select {
	case <-ctx.Done():
		_ = p.Close()
		<-done
		return "", ctx.Err()
	case result = <-done:
	}
	// 发布失败仍可能已经取得本地 track，因此走 Stop 回收。
	// 不能向控制器返回临时 SID 或把信令发出当作成功。
	if result.err != nil {
		_ = p.Stop()
		return "", errors.New("playback track publication failed")
	}
	p.mu.Lock()
	// 服务端发布完成可能晚于用户暂停，这时只能取消发布。
	// 不能把迟到的 SDK 成功写入当前媒体状态。
	if p.closed || p.gen.Load() != generation || ctx.Err() != nil {
		p.mu.Unlock()
		_ = room.LocalParticipant.UnpublishTrack(result.pub.SID())
		_ = p.Stop()
		return "", context.Canceled
	}
	sid := result.pub.SID()
	*sidSlot = sid
	p.mu.Unlock()
	tick := time.NewTicker(20 * time.Millisecond)
	defer tick.Stop()
	for {
		pc := room.LocalParticipant.GetPublisherPeerConnection()
		// PeerConnection 对象存在不表示媒体链路已通，轨道也必须已绑定。
		// 只在两个条件均满足后向 SDK 写首个可恢复样本。
		if track.IsBound() && pc != nil && pc.ConnectionState() == webrtc.PeerConnectionStateConnected {
			break
		}
		select {
		case <-ctx.Done():
			_ = p.Stop()
			return "", ctx.Err()
		case <-tick.C:
		}
	}
	return sid, nil
}

// writeAudio 使用 Opus 的标准 48 kHz RTP 时基，采样与 AAC 解码仍是 16 kHz。
// 每个完整 20 ms 包对应 960 tick；起点按音视频共享时间线偏移。
func (p *PlaybackTransport) writeAudio(generation uint64, f media.Frame) error {
	if f.DurationUS != 20000 || f.TimestampUS <= p.audioLast || len(f.Payload) == 0 || len(f.Payload) > 1275 {
		return errors.New("invalid playback Opus sample")
	}
	p.mu.Lock()
	track := p.audioTrack
	ok := !p.closed && track != nil && track.IsBound() && p.gen.Load() == generation
	p.mu.Unlock()
	if !ok {
		return ErrDisconnected
	}
	rtp := p.audioBase + uint32((f.TimestampUS-1)*48/1000)
	if err := track.WriteSample(sample.Sample{Data: f.Payload, Duration: 20 * time.Millisecond, PacketTimestamp: rtp}, nil); err != nil {
		return errors.New("playback Opus transmission failed")
	}
	p.audioLast = f.TimestampUS
	return nil
}

// Write 在发送前核对上下文、代次、AU 与轨道，不能把任意读取块当帧。
// 首帧及丢包后的恢复帧都必须带当前文件 SPS/PPS。
// 此方法不取得载荷所有权，返回后读取器可释放当前帧。
// 每次调用都先检查动作取消与代次，不信任过去的 Start 成功。
// 当前轨道只允许原 profile，不能在旧 SDP 中静默换编码。
// 尚未发送首帧时必须收到 IDR，增量帧不能独立恢复。
// 收到 PLI/FIR 后跳过依赖帧，等待文件内下一个自带参数的 IDR。
// 恢复丢帧返回专门错误，工作者不能把被丢弃帧计为已发送。
// 媒体时钟严格递增，重复样本或回退不能压成正常 RTP。
// UTC 只用于上层时间轴，本层使用微秒相对值换算 90 kHz。
// WriteSample 执行时不持状态锁，允许取消路径关闭轨道。
// 写完后再次检查代次，旧任务不能报告新状态进度。
func (p *PlaybackTransport) Write(ctx context.Context, generation uint64, frame media.Frame) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if p.gen.Load() != generation {
		return context.Canceled
	}
	if frame.Kind == media.AudioUp {
		return p.writeAudio(generation, frame)
	}
	key, profile, err := media.InspectVideo(frame)
	if err != nil || frame.DurationUS == 0 || frame.TimestampUS == 0 {
		return errors.New("invalid complete playback frame")
	}
	if media.VideoCodecForKind(frame.Kind) != p.video.Codec || frame.Width != p.video.Width || frame.Height != p.video.Height ||
		key && profile != p.video.Profile {
		return errors.New("stored playback video format changed")
	}
	if p.last == 0 && !key {
		return errors.New("playback must start with IDR")
	}
	// PLI/FIR 只影响参考链恢复，不要求从 SD 卡复制整段重传。
	// 每个文件 GOP 都独立带参数，下一 IDR 能恢复正常发送。
	if p.needKey.Load() {
		if !key {
			return playback.ErrAwaitKeyframe
		}
		p.needKey.Store(false)
	}
	// 相同或回退的时间戳不能通过随机基值掩盖。
	// 每个新 SID 允许新起点，同一 SID 内必须单调。
	if p.last != 0 && frame.TimestampUS <= p.last {
		return errors.New("playback transport clock regressed")
	}
	p.mu.Lock()
	if p.closed || p.track == nil || !p.track.IsBound() || p.gen.Load() != generation {
		p.mu.Unlock()
		return ErrDisconnected
	}
	track := p.track
	p.mu.Unlock()
	// 每条新 SID 从随机 RTP 基值开始，先减去明确非零的本地起点。
	// 只累计实际媒体时长，UTC 缺口不制造长时间的网络等待。
	// 九十千赫换算保留微秒余数，不能先截成整秒再推算时间戳。
	delta := frame.TimestampUS - 1
	rtp := p.base + uint32(delta/1000*90+delta%1000*90/1000)
	if err = track.WriteSample(sample.Sample{Data: frame.Payload, Duration: time.Duration(frame.DurationUS) * time.Microsecond, PacketTimestamp: rtp}, nil); err != nil {
		return errors.New("playback video sample transmission failed")
	}
	if p.gen.Load() != generation {
		return context.Canceled
	}
	p.last = frame.TimestampUS
	return nil
}

// Stop 先撤销本地所有权再取消发布，返回前关闭轨道。
// 不保留旧 SID 给下一次 resume/seek 使用；控制房间仍然在线。
// 只有媒体工作者调用，关闭路径可以同时撤销对象所有权。
// 先从本对象清空 track 和 SID，后续写入立即失败。
// SDK 取消发布在锁外执行，避免信令回调重入死锁。
// 房间已经关闭时不再对失效的会话发取消发布。
// 即使 UnpublishTrack 失败也必须尝试 Close 本地轨道。
// 清理错误返回工作者，上层不能带着未知资源状态接新读取器。
func (p *PlaybackTransport) Stop() error {
	p.mu.Lock()
	track, room, sid, closed := p.track, p.room, p.sid, p.closed
	audio, audioSID := p.audioTrack, p.audioSID
	p.track, p.sid, p.audioTrack, p.audioSID = nil, "", nil, ""
	p.mu.Unlock()
	// 即使第一条取消发布失败，也必须关闭另一条，保留两次清理的错误。
	release := func(t *lksdk.LocalTrack, id string) error {
		if t == nil {
			return nil
		}
		var err error
		if room != nil && id != "" && !closed {
			err = room.LocalParticipant.UnpublishTrack(id)
		}
		return errors.Join(err, t.Close())
	}
	return errors.Join(release(track, sid), release(audio, audioSID))
}

// Send 只有一个调用者，超时或取消先断房，随后等待唯一 SDK 调用退出。
// reliable 与业务完成分开；SDK 返回成功仍需要远端收到对应 ACK。
// 该方法只允许控制器的单发送工作者调用。
// 正文已经过完整包长度校验，不再次解释业务参数。
// 定向目标固定为已授权观看者，不能广播给其他设备。
// 可靠与可丢模式由消息类型决定，不替代业务 ACK。
// SDK 首次主动发送含发布侧协商，预算五秒，后续发送仍限制为一秒。
// 超时或取消先断房，使 SDK 等待解除，再等待该调用返回。
// 不能用返回 context 错误的方式遗留后台 PublishDataPacket。
func (p *PlaybackTransport) Send(ctx context.Context, body []byte, reliable bool) error {
	started := time.Now()
	p.mu.Lock()
	room, closed := p.room, p.closed
	p.mu.Unlock()
	if closed || room == nil {
		return ErrDisconnected
	}
	done := make(chan error, 1)
	go func() {
		done <- room.LocalParticipant.PublishDataPacket(lksdk.UserData(body), lksdk.WithDataPublishReliable(reliable), lksdk.WithDataPublishDestination([]string{p.options.ViewerIdentity}), lksdk.WithDataPublishTopic(playback.Topic))
	}()
	budget := time.Second
	if !p.dataReady {
		budget = 5 * time.Second
	}
	timer := time.NewTimer(budget)
	defer timer.Stop()
	select {
	case err := <-done:
		if err != nil {
			// 不打印 SDK 原始错误，记录固定阶段与发布连接状态。
			p.traceDataFailure(room, "sdk_publish_error", started)
			return errors.New("playback data publication failed")
		}
		p.dataReady = true
		return nil
	case <-ctx.Done():
		_ = p.Close()
		<-done
		return ctx.Err()
	// 固定发送预算超时后必须停止整个观看，不能积累重试协程。
	// 等待唯一调用返回后才释放发送者，避免后台还在访问已关房间。
	case <-timer.C:
		// 首次 data 可能触发发布链路协商，超时日志保留当时连接状态。
		p.traceDataFailure(room, "send_timeout", started)
		_ = p.Close()
		<-done
		return errors.New("playback control transmission timed out")
	}
}

// Close 并发安全且幂等，先标记不可写，再在锁外断房与关轨道。
// 断开回调只取消观看，不会重入等待本方法返回。
// 首个调用者取得整个清理所有权，其他调用者等待 done。
// closed 在网络操作前置位，新的 Start 和 Write 立即失败。
// 房间断开可能同步触发回调，因此必须在释放 mu 后执行。
// 轨道只由实际取得它的关闭者关闭，不用文件或 SID 猜资源。
// 重复 Close 不创建新的网络任务，也不恢复旧房间。
// 关闭成功不授权复用此实例，下一次观看必须创建新对象。
func (p *PlaybackTransport) Close() error {
	p.mu.Lock()
	// 并发取消与正常退出可能同时进入这里，只有首个调用者实际清理。
	// 后续调用者等待 done，不能在首个清理完成前报告成功。
	if p.closed {
		p.mu.Unlock()
		<-p.done
		return nil
	}
	p.closed = true
	room, track, audio := p.room, p.track, p.audioTrack
	p.track, p.sid, p.audioTrack, p.audioSID = nil, "", nil, ""
	p.mu.Unlock()
	defer close(p.done)
	if room != nil {
		room.Disconnect()
	}
	if track != nil {
		_ = track.Close()
	}
	if audio != nil {
		_ = audio.Close()
	}
	// 汇总区分未收到 data、类型被拒绝和实际发送者不匹配，不在 SDK 回调写日志。
	slog.Info("playback RTC released", "session_id", p.options.SessionID, "data_received", p.dataReceived.Load(), "data_rejected", p.dataRejected.Load(), "sender_rejected", p.senderRejected.Load())
	return nil
}

// traceDataFailure 只在普通发送工作者记录固定阶段，不在 SDK 回调等待日志。
// 发布连接状态来自 SDK 的内存快照，不额外探测网络或读取媒体。
// 不输出房间 Token、URL、发送者身份和原始 data 正文。
// 首次 data 连接与已建立连接的错误可以借此区分。
// elapsed_ms 使用单调时间，时区设置不会改变这段耗时。
func (p *PlaybackTransport) traceDataFailure(room *lksdk.Room, reason string, started time.Time) {
	state := "absent"
	if room != nil {
		if pc := room.LocalParticipant.GetPublisherPeerConnection(); pc != nil {
			state = pc.ConnectionState().String()
		}
	}
	slog.Warn("playback data transport failed", "session_id", p.options.SessionID, "reason", reason, "publisher_state", state, "elapsed_ms", time.Since(started).Milliseconds())
}
