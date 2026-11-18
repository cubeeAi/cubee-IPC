// 方向执行器只在真实轨道与 AI/AO 都就绪后完成开启。
// 网络调用和等待均在控制器工作者中，SDK 回调不运行这里的逻辑。
package rtc

import (
	"context"
	"errors"
	"strings"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/livekit/protocol/livekit"
	lksdk "github.com/livekit/server-sdk-go/v2"
	"github.com/pion/webrtc/v4"
	sample "github.com/pion/webrtc/v4/pkg/media"
)

// Apply 在本方向串行执行，另一方向可并行，C 服务串行保护共享时钟。
// 失败使用独立清理预算；只有成功建立路径才把资源留给当前观看。
// Apply 只由方向工作者调用。
// 每次目标先收口上一方向资源。
// 另一方向不被顺带停止。
// 开启准备受原五秒上下文限制。
// 失败清理使用独立短预算。
// 不把排队成功当作准备完成。
// 占用错误保留为正式 BUSY。
// 设备没有重启或重新分区动作。
func (v *voiceSession) Apply(ctx context.Context, direction string, enabled bool, sender, sid string, generation uint64) (result error) {
	if v.media == nil {
		if enabled {
			return v.unavailable()
		}
		return nil
	}
	stop := v.stopMic
	if direction == "talk" {
		stop = v.stopTalk
	}
	if err := stop(ctx, generation); err != nil {
		return err
	}
	if !enabled {
		return nil
	}
	// 开启失败必须停止受影响方向，不能因为原请求超时跳过资源释放。
	defer func() {
		// errno EBUSY 对应正式 BUSY，驱动故障不伪装成能力不支持。
		var typed *media.AudioError
		if errors.As(result, &typed) && typed.Code == -16 {
			result = &audio.Error{Code: "BUSY"}
		}
		if result != nil {
			cleanup, cancel := context.WithTimeout(context.Background(), 1500*time.Millisecond)
			defer cancel()
			_ = stop(cleanup, generation)
		}
	}()
	// 在总准备预算内预留失败清理时间，不能五秒后才开始收口。
	// 失败收口也占用原动作总预算。
	// 清理不能依赖已经过期的准备上下文。
	// 预留窗口不代表实际网络时延。
	// 成功路径仍按真实就绪事实完成。
	// 客户端自己的截止时间保持独立。
	prepare := ctx
	cancel := func() {}
	// 总期限来自控制器创建的五秒窗口。
	// 剩余不足时准备上下文立即到期。
	// 不会把过期输入延长成新请求。
	// 同一次重试不刷新这个窗口。
	if until, ok := ctx.Deadline(); ok {
		prepare, cancel = context.WithDeadline(ctx, until.Add(-1500*time.Millisecond))
	}
	defer cancel()
	if direction == "mic" {
		return v.startMic(prepare, generation)
	}
	return v.startTalk(prepare, sender, sid, generation)
}

// waitAudioTask 等待旧 RTP 工作结束，RTP 读取通过取消主动唤醒。
// 原操作取消不能被当成清理已经完成。
// waitAudioTask 等待旧工作者的真实退出。
// nil 表示没有取得该资源。
// 超时不是停止完成证明。
// 调用者仍要继续尝试硬件收口。
// 原帧缓冲在工作者退出后才释放。
// 等待本身不执行任何 SDK 操作。
// 方向资源仍由调用者拥有。
// 超时错误必须继续向上层传播。
// 不能据此回停止成功。
// 后台完成建立资源释放同步。
func waitAudioTask(ctx context.Context, done chan struct{}) error {
	if done == nil {
		return nil
	}
	select {
	case <-done:
		return nil
	case <-ctx.Done():
		return ctx.Err()
	}
}

// stopMic 先关软件门禁，再关闭本地轨道与真实 AI，保留正在播放的 AO。
// 本方向工作者串行，实际外部调用在状态锁外完成。
// stopMic 先取下旧轨道引用。
// 取消后不会接纳新采集帧。
// 关闭本地轨道可打断后续写入。
// 等工作者退出后撤销发布。
// 最后由 C 确认 AI 已停止。
// AO 若仍播放则保留。
// 连接已经断开时由 C 自动收口。
// 错误结果不会伪报全局状态成功。
func (v *voiceSession) stopMic(ctx context.Context, generation uint64) error {
	v.mu.Lock()
	cancel, done, track, sid := v.micCancel, v.micDone, v.local, v.localSID
	v.micCancel = nil
	v.micDone = nil
	v.local = nil
	v.localSID = ""
	v.mu.Unlock()
	if cancel != nil {
		cancel()
	}
	if track != nil {
		_ = track.Close()
	}
	result := waitAudioTask(ctx, done)
	if sid != "" {
		if err := v.room.LocalParticipant.UnpublishTrack(sid); err != nil && result == nil {
			result = errors.New("Opus unpublish failed")
		}
	}
	select {
	case <-v.media.Done():
		return result
	default:
	}
	if err := v.media.Set(ctx, "mic", false, generation); err != nil && result == nil {
		result = err
	}
	return result
}

// publishMic 限定一个 SDK 发布调用；超时后的迟到结果只负责撤销发布。
// 十秒响应等待及有限信令写约束后台寿命，槽位未归还时新开启明确 BUSY。
// publishMic 处理 SDK 无 context 的接口边界。
// 固定槽位只允许一个未完成调用。
// 占用时直接返回 BUSY。
// 不按用户点击数累积发布任务。
// 本请求取消后立即关闭本地轨道。
// 迟到成功必须撤销相应出版 SID。
// 迟到错误不能改变新的观看状态。
// 等待组覆盖实际 SDK 调用寿命。
// 关闭标志阻止新任务登记。
// SDK 的响应等待上限十秒，信令写另有七百五十毫秒预算。
// 这里不声称媒体已经产生首帧。
func (v *voiceSession) publishMic(ctx context.Context, track *lksdk.LocalTrack) (*lksdk.LocalTrackPublication, error) {
	select {
	case v.publication <- struct{}{}:
	default:
		return nil, &audio.Error{Code: "BUSY"}
	}
	type answer struct {
		pub *lksdk.LocalTrackPublication
		err error
	}
	done := make(chan answer)
	v.mu.Lock()
	if v.closing.Load() || ctx.Err() != nil {
		v.mu.Unlock()
		<-v.publication
		return nil, context.Canceled
	}
	v.publicationWG.Add(1)
	v.mu.Unlock()
	go func() {
		defer v.publicationWG.Done()
		defer func() { <-v.publication }()
		pub, err := v.room.LocalParticipant.PublishTrack(track, &lksdk.TrackPublicationOptions{Name: "ipc-microphone", Source: livekit.TrackSource_MICROPHONE})
		select {
		case done <- answer{pub, err}:
		case <-ctx.Done():
			_ = track.Close()
			if pub != nil {
				_ = v.room.LocalParticipant.UnpublishTrack(pub.SID())
			}
		}
	}()
	select {
	case <-ctx.Done():
		_ = track.Close()
		return nil, ctx.Err()
	case result := <-done:
		if result.err != nil {
			return nil, errors.New("Opus publication failed")
		}
		return result.pub, nil
	}
}

// startMic 先建立 microphone 发布，再启用 AI，并以真实首个 Opus 样本为就绪边界。
// 音频时钟独立映射到 48 kHz；SDP 双通道声明不改变实际单声道采集。
// startMic 要求当前代际仍有效。
// 源类型必须是 microphone。
// 标准 RTP 时钟固定四十八千赫。
// 实际采集仍为十六千赫单声道。
// 本地编码器不会接收 RGB 或重编码视频。
// 轨道发布后还要等待绑定。
// 绑定本身不代表真实麦克风可用。
// 之后才启动 C 的实际采集。
// 第一次真实 Opus 写入完成才通知 ready。
// 准备超时不会恢复旧采集意图。
// 失败由 Apply 的统一路径回收。
func (v *voiceSession) startMic(ctx context.Context, generation uint64) error {
	if v.micGeneration.Load() != generation {
		return context.Canceled
	}
	track, err := lksdk.NewLocalSampleTrack(webrtc.RTPCodecCapability{MimeType: webrtc.MimeTypeOpus, ClockRate: 48000, Channels: 2, SDPFmtpLine: "minptime=10;useinbandfec=1;stereo=0;sprop-stereo=0"})
	if err != nil {
		return errors.New("cannot create Opus track")
	}
	// 发布调用发生在状态锁外。
	// 返回错误时只回收新建音轨。
	// 成功后登记具体 SID 供停止撤销。
	// 不能从轨道名称拼造 SID。
	pub, err := v.publishMic(ctx, track)
	if err != nil {
		_ = track.Close()
		return err
	}
	v.mu.Lock()
	v.local = track
	v.localSID = pub.SID()
	v.mu.Unlock()
	// 绑定等待只存在于准备阶段。
	// 等待受同一请求上下文约束。
	// 这里不扩大总准备时间。
	// 退出会停止 ticker。
	// 轨道绑定后才允许启动采集。
	ticker := time.NewTicker(10 * time.Millisecond)
	defer ticker.Stop()
	for !track.IsBound() {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-ticker.C:
		}
	}
	if v.micGeneration.Load() != generation {
		return context.Canceled
	}
	if err := v.media.Set(ctx, "mic", true, generation); err != nil {
		return err
	}
	// 持续媒体任务使用观看上下文。
	// 不能使用即将结束的准备上下文。
	// 停止通过保存的 cancel 收口。
	// done 关闭前仍保留轨道所有权。
	// 提交前再核对当前代际。
	run, cancel := context.WithCancel(v.ctx)
	done := make(chan struct{})
	ready := make(chan error, 1)
	v.mu.Lock()
	if v.micGeneration.Load() != generation {
		v.mu.Unlock()
		cancel()
		return context.Canceled
	}
	v.micCancel = cancel
	v.micDone = done
	v.mu.Unlock()
	go v.microphone(run, track, generation, done, ready)
	select {
	case <-ctx.Done():
		return ctx.Err()
	case err := <-ready:
		return err
	}
}

// microphone 丢弃旧代际、维持真实采集时钟顺序，不在 Go 中解码重编码。
// 首帧写入成功才通知准备完成；后续失败通过有界状态机回收本方向。
// microphone 只转交标准 Opus 包。
// 队列中的标签必须与当前目标匹配。
// 旧生产者的时间不会贴到新请求。
// 首个真实采集时间作为相对起点。
// 采集微秒换算为 RTP 四十八千赫。
// 乱序时间戳不会倒退发布时钟。
// 首样本失败不能回最终成功。
// 运行期故障只回收本方向。
// 退出一定释放 done 等待者。
// 这里不触碰任何 SDK 音频通道。
func (v *voiceSession) microphone(ctx context.Context, track *lksdk.LocalTrack, generation uint64, done chan struct{}, ready chan error) {
	defer close(done)
	var first, last uint64
	announced := false
	for {
		select {
		case <-ctx.Done():
			return
		case frame, ok := <-v.media.Frames():
			if !ok {
				if ctx.Err() == nil {
					v.control.Failed("mic", generation)
				}
				return
			}
			if frame.Generation != generation || v.micGeneration.Load() != generation {
				continue
			}
			if first == 0 {
				first = frame.TimestampUS
			}
			if frame.TimestampUS <= last {
				continue
			}
			timestamp := v.owner.base + uint32((frame.TimestampUS-first)*48/1000)
			err := track.WriteSample(sample.Sample{Data: frame.Payload, Duration: time.Duration(frame.DurationUS) * time.Microsecond, PacketTimestamp: timestamp}, nil)
			if !announced {
				ready <- err
				announced = true
			}
			if err != nil {
				v.control.Failed("mic", generation)
				return
			}
			last = frame.TimestampUS
		}
	}
}

// stopTalk 撤销指定轨道订阅，等待读取退出后清空解码和 AO 缓冲。
// 听音轨道及 AI 不受影响；旧 SID 回调已无法匹配当前状态。
// stopTalk 先解除当前 SID 的状态关联。
// 迟到轨道回调因此不能匹配它。
// 取消 RTP 工作者后等待其退出。
// 再取消具体轨道的订阅。
// C 清除部分 PCM 和可清理 AO 缓冲。
// 不会等待旧语音自然播放完。
// 原听音轨道保持不变。
// 不取消其他参与者的轨道。
// 无法确认停止时返回实际错误。
func (v *voiceSession) stopTalk(ctx context.Context, generation uint64) error {
	v.mu.Lock()
	cancel, done, pub := v.talkCancel, v.talkDone, v.remote
	v.talkCancel = nil
	v.talkDone = nil
	v.remote = nil
	v.sid = ""
	v.sender = ""
	v.heardUnmuted = false
	v.mu.Unlock()
	if cancel != nil {
		cancel()
	}
	result := waitAudioTask(ctx, done)
	if pub != nil {
		if err := pub.SetSubscribed(false); err != nil && result == nil {
			result = errors.New("Opus unsubscribe failed")
		}
	}
	select {
	case <-v.media.Done():
		return result
	default:
	}
	if err := v.media.Set(ctx, "talk", false, generation); err != nil && result == nil {
		result = err
	}
	return result
}

// findTalkTrack 要求真实 viewer、音频类型、microphone 来源与 exact SID 全部吻合。
// 尚未可见返回 nil 供有限等待，已知错误归属则立刻明确拒绝。
// findTalkTrack 只读当前认证房间的发布表。
// SID 采用 SDK 提供的不透明字符串。
// 类型必须为音频。
// source 必须为 microphone。
// owner 必须是原真实 viewer。
// 尚未传播到本机时返回等待状态。
// 已知错误归属不能按传播延迟等待。
// 不依靠轨道名称授予发话权。
// 没有新的 Core 发话 API 请求。
func (v *voiceSession) findTalkTrack(sender, sid string) (*lksdk.RemoteTrackPublication, error) {
	for _, participant := range v.room.GetRemoteParticipants() {
		for _, publication := range participant.TrackPublications() {
			if publication.SID() != sid {
				continue
			}
			remote, ok := publication.(*lksdk.RemoteTrackPublication)
			if !ok || participant.Identity() != sender || publication.Kind() != lksdk.TrackKindAudio || publication.Source() != livekit.TrackSource_MICROPHONE {
				return nil, &audio.Error{Code: "TRACK_MISMATCH"}
			}
			return remote, nil
		}
	}
	return nil, nil
}

// startTalk 先绑定发话身份再等待 muted 预发布轨道，不自动开启设备听音。
// AO 与指定轨道订阅都就绪后返回 ready，实际有效 PCM 另发 playing。
// startTalk 不自动打开设备听音。
// 先绑定 SID 与真实发送者。
// 初始预发布通常仍为静音。
// 轨道出现和订阅使用同一准备预算。
// 在 AO 准备前完成可见轨道归属检查。
// 订阅范围只有指定这一条轨道。
// 订阅成功还要确认实际远端音轨。
// 音轨必须是标准四十八千赫 Opus。
// 解码发生在 C，不在 Go。
// 成功只代表 ready，不代表扬声器已经发声。
// 第一份有效 PCM 写入另发 playing。
// 新停止可以在任一等待阶段取消准备。
func (v *voiceSession) startTalk(ctx context.Context, sender, sid string, generation uint64) error {
	if v.talkGeneration.Load() != generation {
		return context.Canceled
	}
	v.mu.Lock()
	v.sender = sender
	v.sid = sid
	v.heardUnmuted = false
	v.mu.Unlock()
	var publication *lksdk.RemoteTrackPublication
	// 轨道事件是主要唤醒；短周期兜底只在五秒准备窗口内存在。
	ticker := time.NewTicker(25 * time.Millisecond)
	defer ticker.Stop()
	// 尚不可见不立即回 TRACK_MISMATCH。
	// SDK 发布事件会合并唤醒。
	// 兜底定时检查只存在于这次准备。
	// 期限到达必须返回 TIMEOUT。
	// 没有空闲后台轮询。
	for publication == nil {
		var err error
		publication, err = v.findTalkTrack(sender, sid)
		if err != nil {
			return err
		}
		if publication != nil {
			break
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-v.wake:
		case <-ticker.C:
		}
	}
	v.mu.Lock()
	v.remote = publication
	v.heardUnmuted = !publication.IsMuted()
	v.mu.Unlock()
	if err := v.media.Set(ctx, "talk", true, generation); err != nil {
		return err
	}
	if err := publication.SetSubscribed(true); err != nil {
		return errors.New("Opus subscribe failed")
	}
	var track *webrtc.TrackRemote
	// SetSubscribed 成功只是信令已提交。
	// 实际媒体轨道仍可能稍晚出现。
	// 必须等 SDK 提供 TrackRemote。
	// 取消等待不产生新的订阅意图。
	// 旧回调不会直接完成新请求。
	for track == nil {
		track = publication.TrackRemote()
		if track != nil {
			break
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-v.wake:
		case <-ticker.C:
		}
	}
	// 解码格式来自实际协商结果。
	// 只接受标准 Opus MIME 与时钟。
	// SDP 通道数不当作双声道采集要求。
	// 格式错误必须清理刚取得的 AO。
	// 不能改播房间中另一条音频。
	// RTP 读取只在当前代际启动。
	codec := track.Codec()
	if !strings.EqualFold(codec.MimeType, webrtc.MimeTypeOpus) || codec.ClockRate != 48000 {
		return &audio.Error{Code: "TRACK_MISMATCH"}
	}
	run, cancel := context.WithCancel(v.ctx)
	done := make(chan struct{})
	v.mu.Lock()
	if v.talkGeneration.Load() != generation {
		v.mu.Unlock()
		cancel()
		return context.Canceled
	}
	v.talkCancel = cancel
	v.talkDone = done
	v.mu.Unlock()
	go v.talker(run, track, generation, done)
	return nil
}
