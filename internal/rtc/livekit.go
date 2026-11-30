// Package rtc 把完整的预编码媒体帧发布到 LiveKit。
// 信令与 RTP 封装由 SDK 负责，设备不自行签发房间 Token。
// 会话音频由可选 Audio 配置接入可靠控制与真实本地执行器。
package rtc

import (
	"context"
	"crypto/rand"
	"encoding/binary"
	"errors"
	"net/url"
	"sync"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	lklog "github.com/livekit/protocol/logger"
	lksdk "github.com/livekit/server-sdk-go/v2"
	"github.com/pion/webrtc/v4"
	sample "github.com/pion/webrtc/v4/pkg/media"
)

// ErrNotImplemented 拒绝旧的无会话门禁入口；新音频使用 Audio 控制路径。
var ErrNotImplemented = errors.New("legacy ungated audio API is not supported; use session audio control")

// ErrDisconnected 表示连接、轨道或发布 PeerConnection 已不可用。
var ErrDisconnected = errors.New("LiveKit connection unavailable")

// Options 把当前观看的媒体事件与音频控制回调传给 RTC 层。
// 回调应快速返回，硬件请求必须由上层排队执行。
// OnRemoteOpus 非空时明确拒绝，避免误称接收音频已经实现。
type Options struct {
	// Audio 为空时只启用视频；完整音频须绑定当前观看上下文。
	Audio *AudioOptions
	// TalkerIdentity 预留发话身份约束，当前不启用音频订阅。
	TalkerIdentity string
	OnRemoteOpus   func(media.Frame) error
	// OnKeyframeRequest 对应 RTCP PLI/FIR，只提交关键帧请求。
	OnKeyframeRequest func() error
	// OnViewers 通知当前会话内合格 viewer 的数量。
	OnViewers func(int)
	// OnDisconnected 在断开或重连开始时通知本次观看失效。
	OnDisconnected func()
	// OnLiveData 只接收当前会话观看者的定长控制包；回调必须立刻返回。
	OnLiveData func(string, []byte)
}

// Client 拥有一次观看的认证入房、预编码发布与关闭。
// Close 后实例不能重用，下一观看需要重新取得凭据。
// PublishVideo 的调用由观看后台串行执行。
type Client interface {
	// Join 使用平台凭据完成认证入房，视频源可以同时准备。
	Join(context.Context, cubee.SessionCredentials) error
	// StartVideo 在入房后按已验证的编码规格发布首条轨道，等到轨道可写。
	StartVideo(context.Context, media.VideoFormat) error
	// PublishVideo 串行借用完整帧到调用返回。
	PublishVideo(context.Context, media.Frame) error
	// ReplaceVideo 用已验证的首个 IDR 切换当前视频轨；音频会话继续使用原房间。
	ReplaceVideo(context.Context, media.Frame) error
	// VideoSID 返回当前已经就绪的实际视频轨道 SID。
	VideoSID() string
	// LiveViewerPresent 复核排队期间观看者是否离房。
	LiveViewerPresent(string) bool
	// SendLiveData 向一个当前观看者定向发送可靠控制结果。
	SendLiveData(context.Context, string, []byte) error
	// PublishOpus 当前返回明确的未实现错误。
	PublishOpus(context.Context, media.Frame) error
	// Close 幂等断开房间并回收轨道。
	Close() error
}

// client 用 mu 保护房间、轨道和观看身份状态。
// firstPTS 与 lastPTS 维护当前视频的单调时间映射。
// SDK 回调读写观看者表时使用同一把锁。
type client struct {
	closeDone chan struct{}
	// 初始化与关闭同步，音频发现不阻塞视频首帧。
	voiceSetup  sync.WaitGroup
	voiceCancel context.CancelFunc
	// voiceInput 预先接纳小型控制，voice 仅属于本次观看。
	voiceInput chan voicePacket
	voice      *voiceSession
	options    Options
	mu         sync.Mutex
	room       *lksdk.Room
	track      *lksdk.LocalTrack
	// 轨道 SID 和格式由 mu 保护，同一观看工作者串行替换和发布。
	videoSID    string
	videoFormat media.VideoFormat
	// closed 保证关闭幂等，并阻止迟到的 Join 提交状态。
	closed bool
	// roomJoined 在 SDK 入房及实际身份校验通过后置真。
	roomJoined bool
	// startingVideo 在等待首条轨道绑定时占位，防止重复发布。
	startingVideo bool
	// firstPTS 保存本次流的采集时钟起点。
	firstPTS uint64
	// lastPTS 只在帧成功写入后推进。
	lastPTS uint64
	// base 是随机 RTP 初始时间戳，与 Unix 秒无关。
	base uint32
	// viewers 最多保存八个匹配当前 session 的观看身份。
	viewers map[string]struct{}
	session string
}

// quietSDK 只执行一次 SDK 日志配置，避免库内部输出敏感凭据。
var quietSDK sync.Once

// New 校验观看回调配置并初始化随机 RTP 时钟起点。
// 实际视频能力在发布首条轨道时才校验。
// 创建对象不建立网络连接，不配置隐式平台服务。
func New(options Options) (Client, error) {
	if options.Audio != nil && (options.Audio.Context == nil || options.Audio.DeviceID == "" || len(options.Audio.DeviceID) > 256) {
		return nil, errors.New("audio session configuration incomplete")
	}

	// 非空音频回调意味着调用者期待接收能力。
	// 当前明确拒绝，不能静默忽略。
	if options.OnRemoteOpus != nil {
		return nil, ErrNotImplemented
	}
	// SDK 日志全进程只配置一次。
	// 应用保留自己的受控阶段日志。
	quietSDK.Do(func() { lksdk.SetLogger(lklog.GetDiscardLogger()); configureSignalDialer() })
	// RTP 起始时间随机化。
	// 随机源失败不回退到固定零值。
	var seed [4]byte
	if _, err := rand.Read(seed[:]); err != nil {
		return nil, errors.New("cannot initialize RTP timestamp")
	}
	return &client{closeDone: make(chan struct{}), options: options, base: binary.LittleEndian.Uint32(seed[:]), viewers: make(map[string]struct{}), voiceInput: make(chan voicePacket, 16)}, nil
}

// ValidateCredentials 检查来自可信启动命令的媒体连接字段。
// 只允许 wss、有效服务主机和有界的身份、房间与 Token。
// 凭据必须尚未到期；房间与设备的业务绑定由上层继续校验。
func ValidateCredentials(c cubee.SessionCredentials) error {
	// 授权 URL 也须校验安全协议和字段边界。
	// 可信来源不免除本地输入检查。
	u, err := url.Parse(c.LiveKitURL)
	if err != nil || u.Scheme != "wss" || u.Hostname() == "" || u.User != nil || u.RawQuery != "" || u.Fragment != "" || len(c.LiveKitURL) > 2048 || len(c.Token) == 0 || len(c.Token) > 8192 || len(c.Identity) == 0 || len(c.Identity) > 256 || len(c.Room) == 0 || len(c.Room) > 512 {
		return errors.New("invalid trusted media credentials")
	}
	// 入房前重新核对过期时间。
	// 请求阶段有效不保证此刻仍可使用。
	until, err := time.Parse(time.RFC3339, c.ExpiresAt)
	if err != nil || !until.After(time.Now()) {
		return errors.New("media admission credentials expired")
	}
	return nil
}

// updateViewer 维护当前 session 中 viewer 身份的有限集合。
// 不把其他设备、AI 或无关会话参与者计为观看者。
// 更新在锁内完成，通知回调在锁外调用以免重入死锁。
func (c *client) updateViewer(participant *lksdk.RemoteParticipant, present bool) {
	// 身份来自认证后的房间参与者。
	// 匹配规则还限制当前 session 后缀。
	id := participant.Identity()
	c.mu.Lock()
	if c.closed || !audio.ValidViewer(id, c.session) {
		c.mu.Unlock()
		return
	}
	// 只维护合格 viewer，不自动接纳发话或 AI 参与者。
	// 本集合不用于授予控制或音频权限。
	if present {
		// 观看人数追踪同样受容量限制。
		// 避免房间异常参与者无界占用内存。
		if len(c.viewers) < 8 {
			c.viewers[id] = struct{}{}
		}
	} else {
		delete(c.viewers, id)
	}
	count := len(c.viewers)
	// 取快照后释放锁再通知。
	// 回调可以取消观看，不应与状态锁重入。
	callback := c.options.OnViewers
	c.mu.Unlock()
	if callback != nil {
		callback(count)
	}
}

// Join 使用平台短期 Token 完成一次认证入房。
// 禁止自动订阅，限制重传缓冲，重连事件交给上层结束观看。
// 复核实际房间和本地身份后才允许发布，入房不依赖摄像头的编码规格。
func (c *client) Join(ctx context.Context, credentials cubee.SessionCredentials) error {
	if err := ValidateCredentials(credentials); err != nil {
		return err
	}
	// 已经取消时不创建房间或发起连接。
	// 输入格式合法仍必须尊重取消。
	if err := ctx.Err(); err != nil {
		return err
	}
	callback := lksdk.NewRoomCallback()
	// 连接与离开事件共用身份过滤。
	// 不会按总参与者人数判断是否有人观看。
	callback.OnParticipantConnected = func(p *lksdk.RemoteParticipant) { c.updateViewer(p, true) }
	callback.OnParticipantDisconnected = func(p *lksdk.RemoteParticipant) { c.notifyVoiceLeave(p.Identity()); c.updateViewer(p, false) }
	c.installVoiceCallbacks(callback)
	c.installLiveCallbacks(callback)
	// 断开和重连开始都结束当前授权观看。
	// 不自动跨连接延长旧会话。
	failed := func() {
		if c.options.OnDisconnected != nil {
			c.options.OnDisconnected()
		}
	}
	callback.OnDisconnected = failed
	callback.OnReconnecting = failed
	// 房间对象属于本次客户端。
	// 下面的锁检查决定能否取得其所有权。
	room := lksdk.NewRoom(callback)
	c.mu.Lock()
	// 关闭或已使用实例不能再次 Join。
	// 新对象也需立即断开，避免孤立资源。
	if c.closed || c.room != nil {
		c.mu.Unlock()
		room.Disconnect()
		return errors.New("media connection already used")
	}
	c.room = room
	// 当前 session 先于参与者事件发布。
	// 后续回调才能判断身份后缀。
	c.session = credentials.SessionID
	c.mu.Unlock()
	// SDK 入房调用在辅助任务执行，主调用可响应上下文取消。
	// 取消后先关闭房间，再等待入房任务退出，避免任务泄漏。
	done := make(chan error, 1)
	go func() {
		// 关闭自动订阅以免引入未授权下行音频。
		// 重传缓冲固定，避免 SDK 无界保留媒体。
		done <- room.JoinWithToken(credentials.LiveKitURL, credentials.Token, lksdk.WithAutoSubscribe(false), lksdk.WithConnectTimeout(10*time.Second), lksdk.WithRetransmitBufferSize(128))
	}()
	select {
	// 取消先关闭客户端再等待入房任务结束。
	// 不会只返回错误留下后台 Join。
	case <-ctx.Done():
		c.Close()
		<-done
		room.Disconnect()
		return ctx.Err()
	case err := <-done:
		if err != nil {
			c.Close()
			return errors.New("LiveKit authenticated join failed")
		}
	}
	if err := ctx.Err(); err != nil {
		c.Close()
		return err
	}
	// 服务端实际入房结果必须与授权一致。
	// Token 可用不等于允许加入其他房间。
	if room.Name() != credentials.Room || room.LocalParticipant.Identity() != credentials.Identity {
		c.Close()
		return errors.New("LiveKit room or identity mismatch")
	}
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		return ErrDisconnected
	}
	c.roomJoined = true
	c.mu.Unlock()
	// 补查已在房中的观看者，回调只能观察后续的参与者变化。
	for _, p := range room.GetRemoteParticipants() {
		c.updateViewer(p, true)
	}
	return nil
}

// StartVideo 使用已验证的编码规格发布首条轨道。
// 发布失败可能已在服务端占用轨道，关闭整个观看才能一并回收。
// 发布成功后再登记音频初始化，保证它和 Close 共用同一生命周期。
func (c *client) StartVideo(ctx context.Context, format media.VideoFormat) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if !media.SupportedLiveSize(format.Width, format.Height) {
		return errors.New("unsupported live video size")
	}
	c.mu.Lock()
	if c.closed || !c.roomJoined || c.track != nil || c.startingVideo {
		c.mu.Unlock()
		return ErrDisconnected
	}
	c.startingVideo = true
	room, session := c.room, c.session
	c.mu.Unlock()

	track, sid, err := c.publishVideoTrack(ctx, room, format)
	if err != nil {
		c.Close()
		return err
	}
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		_ = track.Close()
		return ErrDisconnected
	}
	// 轨道可写后才提交实际格式及 SID，后续写帧按同一编码边界校验。
	c.track, c.videoSID = track, sid
	c.videoFormat = format
	c.startingVideo = false
	if c.options.Audio == nil {
		c.mu.Unlock()
		return nil
	}
	// 在解锁前登记音频任务，避免 Close 已经开始等待时再增加任务。
	audioCtx, cancel := context.WithCancel(c.options.Audio.Context)
	c.voiceCancel = cancel
	c.voiceSetup.Add(1)
	c.mu.Unlock()
	go func() {
		defer c.voiceSetup.Done()
		_ = c.startVoice(audioCtx, room, session)
	}()
	return nil
}

// PublishVideo 校验完整 access unit 并保持采集时间顺序。
// 首帧必须为携带恢复参数的 IDR，后续时间戳必须严格递增。
// 微秒采集时间映射到 90 kHz RTP 时钟，不解码或重新编码。
// 调用方须串行发布，载荷借用到 WriteSample 返回。
func (c *client) PublishVideo(ctx context.Context, frame media.Frame) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	// 发布边界再次校验完整 access unit。
	// 不接受任意 NAL 或 RTP 读取片段。
	key, profile, err := media.InspectVideo(frame)
	if err != nil || frame.DurationUS == 0 || frame.TimestampUS == 0 {
		return errors.New("invalid complete video sample")
	}
	c.mu.Lock()
	// 逐帧核对连接和轨道可用性。
	// 旧的 Join 成功不能永久保证后续发布。
	if c.closed || c.track == nil || !c.track.IsBound() {
		c.mu.Unlock()
		return ErrDisconnected
	}
	format := c.videoFormat
	if media.VideoCodecForKind(frame.Kind) != format.Codec || frame.Width != format.Width || frame.Height != format.Height ||
		key && profile != format.Profile {
		c.mu.Unlock()
		return errors.New("video sample format does not match the published track")
	}
	pc := c.room.LocalParticipant.GetPublisherPeerConnection()
	if pc == nil || pc.ConnectionState() != webrtc.PeerConnectionStateConnected {
		c.mu.Unlock()
		return ErrDisconnected
	}
	// 首帧必须自带恢复参数。
	// 否则观看端没有参考图像和参数集。
	if c.firstPTS == 0 {
		if !key {
			c.mu.Unlock()
			return errors.New("first video sample must be a recoverable IDR")
		}
		// 采集时钟起点仅在首个合格帧确定。
		// 不使用平台时间或网络到达时间替代。
		c.firstPTS = frame.TimestampUS
	}
	// 严格递增能发现重复帧或生产者时间回退。
	// 异常时间不能压成合法 RTP 顺序。
	if c.lastPTS != 0 && frame.TimestampUS <= c.lastPTS {
		c.mu.Unlock()
		return errors.New("non-monotonic video timestamp")
	}
	// 先减去采集起点，再换算 RTP 时间，保留亚毫秒贡献。
	// uint32 自然回绕符合 RTP 时间戳行为，不使用墙上时钟。
	delta := frame.TimestampUS - c.firstPTS
	timestamp := c.base + uint32(delta/1000*90+delta%1000*90/1000)
	// 锁内取得轨道引用，锁外执行 SDK 写入。
	// 后面仍需检查并发关闭结果。
	track := c.track
	c.mu.Unlock()
	// 写入时释放状态锁，避免网络与 SDK 调用阻塞关闭回调。
	// 完成后重新检查关闭状态，成功才推进 lastPTS。
	if err := track.WriteSample(sample.Sample{Data: frame.Payload, Duration: time.Duration(frame.DurationUS) * time.Microsecond, PacketTimestamp: timestamp}, nil); err != nil {
		return errors.New("encoded video sample transmission failed")
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closed {
		return ErrDisconnected
	}
	// 只有写入成功才推进发布时钟。
	// 失败帧不会被当作已经交付。
	c.lastPTS = frame.TimestampUS
	return nil
}

// PublishOpus 保留旧接口但拒绝无代际门禁的任意帧发布。
// 新路径由 microphone 工作者核验当前 audio.mic.set 后直接发布标准包。
func (c *client) PublishOpus(context.Context, media.Frame) error { return ErrNotImplemented }

// Close 在锁内标记关闭，在锁外断开房间并关闭轨道。
// 重复调用直接成功，避免取消监听和观看清理互相冲突。
// 房间断开可能触发回调，因此不能持有状态锁执行。
func (c *client) Close() error {
	c.mu.Lock()
	if c.closed {
		done := c.closeDone
		c.mu.Unlock()
		<-done
		return nil
	}
	defer close(c.closeDone)
	// 先撤销发布状态，再执行可能触发回调的断开。
	// 其他调用立即看到该实例不可用。
	c.closed = true
	c.roomJoined = false
	c.startingVideo = false
	track := c.track
	c.track = nil
	c.videoSID = ""
	room := c.room
	cancelVoice := c.voiceCancel
	c.mu.Unlock()
	if cancelVoice != nil {
		cancelVoice()
	}
	// 先断开房间使 SDK 网络等待退出，再回收两个音频方向。
	if room != nil {
		room.Disconnect()
	}
	c.voiceSetup.Wait()
	c.mu.Lock()
	voice := c.voice
	c.mu.Unlock()
	if voice != nil {
		voice.close()
	}
	// 轨道只在实际获取后关闭，房间已经先于音频清理断开。
	if track != nil {
		_ = track.Close()
	}
	return nil
}
