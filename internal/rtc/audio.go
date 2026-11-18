// 会话音频桥接可靠定向数据控制、C IPC 与 LiveKit 轨道。
// 不建立额外房间，不接收 AI 会话指令，也不改变视频 DONE 的含义。
package rtc

import (
	"context"
	"sync"
	"sync/atomic"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	lksdk "github.com/livekit/server-sdk-go/v2"
	"github.com/pion/webrtc/v4"
)

// AudioOptions 由观看协调器提供，不携带 Token；Context 必须覆盖整次观看。
// OnController 在非 SDK 回调中安装全局开关入口，不能保存到下一观看。
// 音频授权仍来自当前观看的平台 Token。
// 本配置没有独立发话建会入口。
// Open 只连接已有 C 媒体进程。
// 协调器在 OnController 应用持久总许可。
// 当前观看结束后不能重用该控制器。
type AudioOptions struct {
	Context      context.Context
	DeviceID     string
	Open         func(context.Context) (*media.Audio, error)
	OnController func(*audio.Controller) error
}

// voicePacket 是已经从 SDK 回调复制的小包，来源身份仍须控制器核验。
type voicePacket struct {
	topic, sender string
	payload       []byte
}

// voiceOutput 只向当前观看者定向回复，不广播控制状态。
type voiceOutput struct {
	to      string
	payload []byte
}

// voiceSession 拥有固定数量的工作者和两个方向的资源。
// mu 只保护快速状态，SDK 与驱动调用不能持锁执行。
// 输入最多缓存十六个小控制包。
// 输出同样只有十六个消息槽。
// 轨道事件用单槽唤醒合并。
// 两个媒体方向分别拥有取消函数。
// SDK 调用不持有 mu。
// 媒体代际独立于业务请求序号。
// 关闭任务必须等待初始化登记完成。
// 原始鉴权 Token 不保存到该结构。
// 每次观看重新创建所有音频意图。
// 能力声明不等同于板端声学验收。
type voiceSession struct {
	finished                      chan struct{}
	owner                         *client
	room                          *lksdk.Room
	ctx                           context.Context
	cancel                        context.CancelFunc
	control                       *audio.Controller
	media                         *media.Audio
	caps                          audio.Capabilities
	output                        chan voiceOutput
	wake                          chan struct{}
	workers                       sync.WaitGroup
	mu                            sync.Mutex
	micGeneration, talkGeneration atomic.Uint64
	micCancel, talkCancel         context.CancelFunc
	micDone, talkDone             chan struct{}
	local                         *lksdk.LocalTrack
	localSID                      string
	remote                        *lksdk.RemoteTrackPublication
	sender, sid                   string
	heardUnmuted                  bool
	// SDK 发布没有 context，槽位限制至多一个尚未完成的发布调用。
	// 迟到返回只回收轨道，不能恢复已取消的听音意图。
	publication   chan struct{}
	publicationWG sync.WaitGroup
	closing       atomic.Bool
}

// startVoice 在入房后发现实际本地能力；音频端点失败只降级音频。
// 数据接收队列在 Join 前创建，快速 state.get 不会丢在初始化窗口。
// startVoice 在视频 Join 后异步初始化。
// 它不阻塞视频首帧确认。
// 音频端点失败时能力明确为 false。
// 发现成功也不会自动开始采播。
// 控制器先以禁止采集初态建立。
// 上层应用全局许可后才处理排队请求。
// 安装前发生 Close 则直接回收。
// 初始化失败不能留下孤立的 IPC。
// 初始预发布轨道仍不被自动订阅。
func (c *client) startVoice(parent context.Context, room *lksdk.Room, session string) error {
	options := c.options.Audio
	if options == nil {
		return nil
	}
	ctx, cancel := context.WithCancel(parent)
	v := &voiceSession{finished: make(chan struct{}), owner: c, room: room, ctx: ctx, cancel: cancel, output: make(chan voiceOutput, 16), wake: make(chan struct{}, 1), publication: make(chan struct{}, 1)}
	if options.Open != nil {
		connection, err := options.Open(ctx)
		if err == nil {
			v.media = connection
			caps := connection.Capabilities()
			v.caps.Listen = caps.Listen
			v.caps.Talk = caps.Talk
			if caps.Listen && caps.Talk {
				mode := "HALF_DUPLEX"
				if caps.FullDuplex {
					mode = "FULL_DUPLEX"
				}
				v.caps.DuplexMode = &mode
			}
		}
	}
	// AEC 没有实现，不能因具备双向音频或参考回调就报告 true。
	// 状态机负责请求身份和控制水位。
	// RTC 层只提供真实执行器与有界发送。
	// Send 不直接调用 SDK。
	// 输出容量不足立即报告入队失败。
	// 失败由控制器撤销旧音频门禁。
	// 不通过 MQTT 中转实时控制。
	control, err := audio.New(ctx, audio.Options{DeviceID: options.DeviceID, SessionID: session, Executor: v, MicrophoneEnabled: false, Send: func(to string, p []byte) bool {
		select {
		case v.output <- voiceOutput{to, p}:
			return true
		default:
			return false
		}
	}})
	if err != nil {
		cancel()
		if v.media != nil {
			v.media.Close()
		}
		return err
	}
	// 控制器引用在工作者启动前完整建立。
	// 全局属性挂接只在非 SDK 任务执行。
	// 初始化读取不到旧观看的临时意图。
	// 只有上层许可应用完成后接收控制。
	// 失败走同一关闭路径。
	v.control = control
	if options.OnController != nil {
		if err := options.OnController(control); err != nil {
			v.close()
			return err
		}
	}
	v.workers.Add(2)
	go v.receive()
	go v.send()
	if v.media != nil {
		v.workers.Add(1)
		go v.events()
	}
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		v.close()
		return ErrDisconnected
	}
	c.voice = v
	c.mu.Unlock()
	return nil
}

// receive 是唯一控制入口消费者，SDK 回调只复制并投递一千字节小包。
// receive 是串行的小包分派器。
// 所有可信身份校验仍由控制器执行。
// 没有每请求一个接收 goroutine。
// 取消后不继续处理旧队列。
// 未知协议不会触发硬件。
func (v *voiceSession) receive() {
	defer v.workers.Done()
	for {
		select {
		case <-v.ctx.Done():
			return
		case p := <-v.owner.voiceInput:
			v.control.Receive(p.topic, p.payload, p.sender)
		}
	}
}

// send 串行发布可靠定向回执，单次 SDK 调用预算七百五十毫秒。
// SDK 未提供 context；超时结束本次观看并等待原调用退出，不放任新调用累积。
// API 返回不代表客户端已经收到业务 ACK，重试由协议请求身份处理。
// send 保持 ACK 与状态的入队顺序。
// 可靠传输与业务执行结果是两层语义。
// 一次调用完成后才取下一条输出。
// 超过预算不会新增并发发送。
// SDK 调用仍由固定库超时约束退出。
// 网络故障结束当前观看，不复用旧 Token。
// 普通数据发布错误只取消音频子上下文。
// 返回成功也不能代替客户端收到 ACK。
// 重发由原请求 ID 的幂等结果处理。
func (v *voiceSession) send() {
	defer v.workers.Done()
	for {
		select {
		case <-v.ctx.Done():
			return
		case p := <-v.output:
			done := make(chan error, 1)
			go func() {
				done <- v.room.LocalParticipant.PublishDataPacket(lksdk.UserData(p.payload), lksdk.WithDataPublishReliable(true), lksdk.WithDataPublishDestination([]string{p.to}), lksdk.WithDataPublishTopic(audio.Topic))
			}()
			timer := time.NewTimer(750 * time.Millisecond)
			select {
			case err := <-done:
				timer.Stop()
				if err != nil {
					v.cancel()
					// 普通音频控制发布失败只关闭音频，原视频仍可继续。
					return
				}
			case <-timer.C:
				v.cancel()
				v.owner.audioDisconnected()
				v.room.Disconnect()
				<-done
				return
			case <-v.ctx.Done():
				timer.Stop()
				v.room.Disconnect()
				<-done
				return
			}
		}
	}
}

// events 把 C 的首写/故障事实交给代际状态机，连接丢失只关闭音频。
// events 不把解码或收包当成播放。
// playing 只接受 C 首个成功 AO 写入。
// 故障事件携带原代际。
// 旧故障不能影响后续新轨道。
// IPC 失效会关闭两个音频方向。
// 这不向平台新增遥测属性。
func (v *voiceSession) events() {
	defer v.workers.Done()
	for {
		select {
		case <-v.ctx.Done():
			return
		case <-v.media.Done():
			v.control.Failed("mic", v.micGeneration.Load())
			v.control.Failed("talk", v.talkGeneration.Load())
			return
		case e, ok := <-v.media.Events():
			if !ok {
				v.control.Failed("mic", v.micGeneration.Load())
				v.control.Failed("talk", v.talkGeneration.Load())
				return
			}
			if e.Playing {
				v.control.Playing(e.Generation)
			} else {
				v.control.Failed(e.Direction, e.Generation)
			}
		}
	}
}

// Capabilities 实现控制器执行接口，只有实际本地后端才提供能力。
// Capabilities 返回实现状态的值副本。
// 不存在本地执行器时不宣称可采播。
// FULL_DUPLEX 不代表 AEC 通过。
// 当前 aec 固定 false 是实际实现边界。
func (v *voiceSession) Capabilities() audio.Capabilities { return v.caps }

// Invalidate 仅撤销门禁和上下文，必须可在 SDK 回调持锁路径中快速调用。
// 真正的 unsubscribe、unpublish 和 AO 清空由方向工作者完成。
// Invalidate 不执行 unsubscribe 或 unpublish。
// 它先撤销对应 RTP 工作者的运行资格。
// 门禁推进也同步传到 IPC。
// 旧队列不会被换成新代际继续发送。
// 方向取消函数在锁内取用。
// 控制器可在持有自身锁时调用这里。
func (v *voiceSession) Invalidate(direction string, generation uint64) {
	v.mu.Lock()
	defer v.mu.Unlock()
	if direction == "mic" {
		v.micGeneration.Store(generation)
		if v.micCancel != nil {
			v.micCancel()
		}
	} else {
		v.talkGeneration.Store(generation)
		if v.talkCancel != nil {
			v.talkCancel()
		}
	}
	if v.media != nil {
		v.media.Invalidate(direction, generation)
	}
}

// signal 合并轨道出现/订阅事件，等待者重新检查房间实际状态。
// signal 不保存所有轨道事件。
// 等待者每次重新读 SDK 的真实状态。
// 重复通知可以合并。
// 没有活跃准备时不需要轮询轨道。
func (v *voiceSession) signal() {
	select {
	case v.wake <- struct{}{}:
	default:
	}
}

// trackChanged 只检查当前指定来源，初始预发布静音不触发停止。
// 一旦解除过静音，再次静音或卸载都回收该代际。
// trackChanged 只比较当前指定 SID 和发送者。
// 其他参与者的事件不影响本观看。
// 第一次 muted 用于正常预发布握手。
// 只有见过解除静音后再次 muted 才停止。
// 卸载事件不要求先看到非静音。
// 回调不访问 AI/AO 或网络。
// 停止通过原控制器工作队列执行。
// 取快照后释放锁再回调控制器。
func (v *voiceSession) trackChanged(sid, sender, kind string, muted bool) {
	v.mu.Lock()
	matches := v.sid == sid && v.sender == sender
	generation := v.talkGeneration.Load()
	ended := false
	if matches {
		if kind == "mute" {
			if !muted {
				v.heardUnmuted = true
			} else {
				ended = v.heardUnmuted
			}
		} else if kind == "end" {
			ended = true
		}
	}
	v.mu.Unlock()
	v.signal()
	if ended {
		v.control.TrackEnded(generation)
	}
}

// close 撤销门禁后先断开 IPC，C 即可开始回收；再等待控制和 RTC 工作者。
// 迟到 SDK 发布按十秒响应等待及有限信令写预算排空，不创建新观看或恢复轨道。
// close 先使所有软件门禁失效。
// IPC 断开让 C 开始真实硬件清理。
// 控制器得到独立清理预算。
// SDK 的迟到发布只允许做回收。
// 重复调用等待同一 finished 信号。
// 视频清理仍由 client.Close 统一拥有。
// 关闭不会产生下一次观看。
func (v *voiceSession) close() {
	if !v.closing.CompareAndSwap(false, true) {
		<-v.finished
		return
	}
	defer close(v.finished)
	v.cancel()
	v.Invalidate("mic", v.micGeneration.Load()+1)
	v.Invalidate("talk", v.talkGeneration.Load()+1)
	if v.media != nil {
		v.media.Close()
	}
	stop, cancel := context.WithTimeout(context.Background(), 4*time.Second)
	_ = v.control.Close(stop)
	cancel()
	v.workers.Wait()
	v.publicationWG.Wait()
}

// installVoiceCallbacks 接入音频相关 SDK 事件，不在回调执行网络或硬件工作。
// 事件身份来自 SDK 实际参与者，不能使用 JSON 内自述 identity 替代。
// installVoiceCallbacks 不添加自动音频订阅。
// 实际 sender 来自 SDK 参与者对象。
// 正文身份不能覆盖认证后的 sender。
// 回调复制有限载荷后立刻返回。
// 队列满先撤销两个方向门禁。
// 轨道发布只唤醒有限准备任务。
// 只有匹配 SID 的生命周期事件生效。
// 初始 mute 与后续 mute 分开判断。
// 没有逐帧平台权限查询。
// 不记录原始控制或音频载荷。
func (c *client) installVoiceCallbacks(cb *lksdk.RoomCallback) {
	snapshot := func() *voiceSession { c.mu.Lock(); defer c.mu.Unlock(); return c.voice }
	cb.OnDataPacket = func(data lksdk.DataPacket, params lksdk.DataReceiveParams) {
		// 这里只接收 LiveKit 用户数据包。
		// 协议 topic 之外的数据不进入音频控制。
		// 长度先于载荷复制检查。
		// 发送者信息同时检查两个 SDK 来源。
		// 若 SDK 身份字段矛盾则丢弃。
		// 这不从 JSON 反查账号权限。
		packet, ok := data.(*lksdk.UserDataPacket)
		if !ok || packet.Topic != audio.Topic || len(packet.Payload) > audio.MaxPacket {
			return
		}
		sender := params.SenderIdentity
		if params.Sender != nil {
			actual := params.Sender.Identity()
			if sender != "" && sender != actual {
				return
			}
			sender = actual
		}
		if sender == "" {
			return
		}
		p := voicePacket{packet.Topic, sender, append([]byte(nil), packet.Payload...)}
		select {
		case c.voiceInput <- p:
		default:
			// 输入拥塞先撤销两个方向，停止请求不能因队列满而继续播放。
			if v := snapshot(); v != nil {
				v.control.Failed("mic", v.micGeneration.Load())
				v.control.Failed("talk", v.talkGeneration.Load())
			}
		}
	}
	cb.OnTrackPublished = func(_ *lksdk.RemoteTrackPublication, _ *lksdk.RemoteParticipant) {
		if v := snapshot(); v != nil {
			v.signal()
		}
	}
	cb.OnTrackSubscribed = func(_ *webrtc.TrackRemote, _ *lksdk.RemoteTrackPublication, _ *lksdk.RemoteParticipant) {
		if v := snapshot(); v != nil {
			v.signal()
		}
	}
	ended := func(pub *lksdk.RemoteTrackPublication, p *lksdk.RemoteParticipant) {
		if v := snapshot(); v != nil {
			v.trackChanged(pub.SID(), p.Identity(), "end", false)
		}
	}
	cb.OnTrackUnpublished = ended
	cb.OnTrackUnsubscribed = func(_ *webrtc.TrackRemote, pub *lksdk.RemoteTrackPublication, p *lksdk.RemoteParticipant) {
		ended(pub, p)
	}
	cb.OnTrackMuted = func(pub lksdk.TrackPublication, p lksdk.Participant) {
		if v := snapshot(); v != nil {
			v.trackChanged(pub.SID(), p.Identity(), "mute", true)
		}
	}
	cb.OnTrackUnmuted = func(pub lksdk.TrackPublication, p lksdk.Participant) {
		if v := snapshot(); v != nil {
			v.trackChanged(pub.SID(), p.Identity(), "mute", false)
		}
	}
}

// notifyVoiceLeave 撤销离开者的发话意图，观看结束仍由原人数逻辑处理。
// notifyVoiceLeave 只撤销离开者的指定轨道。
// 观看人数仍使用原视频逻辑。
// 事件使用完整真实身份比对。
// 不存在控制器时安全忽略。
func (c *client) notifyVoiceLeave(identity string) {
	c.mu.Lock()
	v := c.voice
	c.mu.Unlock()
	if v == nil {
		return
	}
	v.mu.Lock()
	sender, sid := v.sender, v.sid
	v.mu.Unlock()
	if identity == sender {
		v.trackChanged(sid, sender, "end", false)
	}
}

// unavailable 明确区分未安装执行器，不能让占位后端返回成功开启。
// unavailable 只判断是否有实际本地端点。
// 能力不足使用正式 UNSUPPORTED_TYPE。
// 运行中驱动故障不会伪装成占位成功。
func (v *voiceSession) unavailable() error {
	if v.media == nil {
		return &audio.Error{Code: "UNSUPPORTED_TYPE"}
	}
	return nil
}

// disconnected 统一处理可选回调，避免未配置上层通知时 panic。
// audioDisconnected 不直接重连旧观看。
// 上层取消后必须重新请求授权。
// 缺少通知回调时安全返回。
// 当前会话故障不生成新 sessionId。
// 重新授权仍由既有观看流程处理。
// 不能自动复用旧房间凭据。
// 取消只影响当前观看。
// 主控挂测进程保持运行。
// 没有远程持久订阅状态被保存。
// 回调不得输出原始 Token。
func (c *client) audioDisconnected() {
	if c.options.OnDisconnected != nil {
		c.options.OnDisconnected()
	}
}
