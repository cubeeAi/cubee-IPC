// 读取执行器只持有一个当前代次，退场先关文件与轨道再发送 done。
// 控制循环可以继续收包并更新意图，但必须等 done 才创建下一个读取器。
package playback

import (
	"context"
	"errors"
	"io"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
)

// workerEvent 不传递媒体内容，只把事实副本送回状态所有者。
// done 表示所有资源已释放，与首帧 ready 是两个不同的边界。
// op 仅用来关联不可变请求和代次，不由工作者修改状态字段。
// ready 在首帧完成后发送，读取器可以继续保持运行。
// done 只在文件与轨道释放后发送，负责串行化下一次打开。
// info 是暂停或播放实际定位结果，不能拿客户端请求时间代替。
// at 是实际发送游标，from 只用于描述被跳过的真实缺口。
// coverage 是当前区间，不传整条平台索引。
// code 用于协议失败，err 保留取消与清理的内部分类。
// next 只描述本逻辑录像内的下一段，不提供跨卡自动切换。
type workerEvent struct {
	op               *operation
	ready, done, gap bool
	sid, audioSID    string
	info             recording.PlaybackInfo
	at, from         time.Time
	coverage         recording.PlaybackRange
	err              error
	code, reason     string
	next             *string
}

// notify 是读取工作者到控制循环的有界通道。
// 取消后可放弃进度，不会为了报告状态泄漏读取器或关闭信号。
// 消息中的状态值由当前工作者创建，后续不再修改。
// 固定队列可以形成背压，但等待同时监听取消。
// 取消后不必保证进度送达，资源释放仍在 defer 执行。
// 最终 done 使用会话上下文通知，避免旧动作取消丢掉清理事实。
func (c *Controller) notify(ctx context.Context, e workerEvent) {
	select {
	case c.results <- e:
	case <-ctx.Done():
	}
}

// work 从已确认 IDR 开始，以实际样本时长定速发送。
// 音视频共享固定一倍速的发送时钟，不调用摄像头、麦克风或扬声器。
// 一个调用对应一个 operation，旧调用完全退出前不会有新调用。
// 读取器只在当前 goroutine 内访问，关闭不与 Next 并发。
// prepare 的期限来自接单时刻，包含等待旧读取器的时间。
// 文件实际可读及首个 AU 通过检查后才可能确认成功。
// 暂停定位同样核对真实媒体，但返回前关闭目录和缓存。
// 播放使用 Start 的实际 SID，不把客户端输入作为轨道身份。
// 首帧成功以后不再受准备期限取消，改受观看上下文约束。
// 网络时间映射只累计样本时长，缺失 UTC 不增加等待时间。
// 取消在每次读取、等待和写入边界复核，不复用旧代次输出。
// 结束等待最后样本的显示时长，但不能声称远端缓冲已排空。
// 清理无论成功或失败都先完成本地所有权释放，再关闭 done。
// 已经打开的录像恢复失败按资源失效报告，不伪造新副本。
func (c *Controller) work(ctx context.Context, o *operation) {
	var reader Reader
	audio := audioOutput{open: c.options.OpenAudio}
	result := workerEvent{op: o, done: true}
	defer func() {
		// 先释放媒体引用，随后确认任务已经不再占用资源。
		// 不在 ctx 取消时跳过实际清理。
		// 不因取消跳过 Close，已完成的原始读操作也必须归还目录所有权。
		// 清理错误不能被成功取消覆盖，否则下一次读取可能建立在未知资源上。
		audio.reset()
		if reader != nil {
			if err := reader.Close(); err != nil {
				result.err, result.code = err, "CLEANUP_TIMEOUT"
			}
		}
		if err := c.options.Transport.Stop(); err != nil {
			result.err = err
			result.code = "CLEANUP_TIMEOUT"
		}
		close(o.done)
		c.notify(c.ctx, result)
	}()
	// 处理最新待执行目标之前复核取消，防止排队期间已结束的观看开文件。
	// 这一检查不能替代读取器在内核 I/O 返回后的复核。
	if err := ctx.Err(); err != nil {
		result.err = err
		return
	}
	if o.kind == "playback.stop" {
		c.notify(ctx, workerEvent{op: o, ready: true})
		return
	}
	// 暂停只等待旧任务清理并保留已发送游标，不重新读取或向 IDR 回退。
	// 即使旧片已经被覆盖，停止当前发送也应该正常完成。
	// 保留游标在控制循环中完成，此处不通过重新解封装改变暂停帧。
	if o.kind == "playback.pause" {
		c.notify(ctx, workerEvent{op: o, ready: true})
		return
	}
	var reads recording.PlaybackReadTimings
	ctx = recording.WithPlaybackReadTimings(ctx, &reads)
	prepare, cancelPrepare := context.WithDeadline(ctx, o.deadline)
	defer cancelPrepare()
	// 每个动作只在准备完成或退出时记录一次，成功路径同样可对比首帧预算。
	started := time.Now()
	stage, at := "open_recording", started
	durations := make(map[string]time.Duration, 5)
	advance := func(next string) {
		now := time.Now()
		durations[stage] += now.Sub(at)
		stage, at = next, now
	}
	reported := false
	codec := ""
	report := func(success bool) {
		reported = true
		last := stage
		advance("")
		code := result.code
		deadline, _ := prepare.Deadline()
		if !success && (errors.Is(prepare.Err(), context.DeadlineExceeded) || !time.Now().Before(deadline)) {
			code = "PREPARE_TIMEOUT"
		}
		queueTime := time.Duration(0)
		if !o.acceptedAt.IsZero() {
			queueTime = started.Sub(o.acceptedAt)
		}
		c.log().Info("playback preparation timing", "req_id", o.req.ID, "generation", o.gen,
			"type", diagnosticType(o.kind), "stage", last, "outcome", PreparationOutcome(ctx, code, success),
			"code", code, "codec", codec, "audio", o.target.audio, "queue_ms", queueTime.Milliseconds(),
			"elapsed_ms", time.Since(started).Milliseconds(), "open_ms", durations["open_recording"].Milliseconds(),
			"directory_ms", reads.Directory.Milliseconds(), "lookup_ms", reads.Lookup.Milliseconds(),
			"index_ms", reads.Index.Milliseconds(), "initialization_ms", reads.Initialization.Milliseconds(),
			"first_gop_ms", reads.FirstGOP.Milliseconds(), "first_au_ms", durations["read_first_frame"].Milliseconds(),
			"viewer_wait_ms", durations["wait_viewer"].Milliseconds(), "audio_prepare_ms", durations["decode_audio"].Milliseconds(), "publish_audio_ms", durations["publish_audio"].Milliseconds(),
			"video_start_ms", durations["publish_video"].Milliseconds())
	}
	defer func() {
		if !reported {
			report(false)
		}
	}()
	var err error
	// Open 失败时部分资源仍由工厂释放，错误结果不能取得 Reader 所有权。
	// 尤其 (*PlaybackReader)(nil) 装入接口后不等于 nil，不能交给 defer Close。
	opened, err := c.options.Open(prepare, o.target.id, o.target.at, o.target.end)
	if err != nil {
		result.err, result.code = err, recording.PlaybackCode(err)
		// 磁盘打开或首帧先返回截止错误时，也按准备超时收口。
		if errors.Is(err, context.DeadlineExceeded) {
			result.code = "PREPARE_TIMEOUT"
		}
		// 已选片后的恢复或定位发现同一业务身份消失，按覆盖失效报告。
		if o.kind != "playback.open" && result.code == "RECORDING_NOT_FOUND" {
			result.code = "RECORDING_REMOVED"
		}
		return
	}
	// 只有成功打开的读取器交给统一清理；后续首帧失败仍须 Close 一次。
	reader = opened
	info := reader.Info()
	if o.target.audio && !info.HasAudio {
		result.info = info
		result.code, result.err = "NO_AUDIO_TRACK", errors.New("recording has no audio track")
		return
	}
	advance("read_first_frame")
	first, err := reader.Next(prepare)
	if err != nil {
		result.err, result.code = err, recording.PlaybackCode(err)
		// 磁盘打开或首帧先返回截止错误时，也按准备超时收口。
		if errors.Is(err, context.DeadlineExceeded) {
			result.code = "PREPARE_TIMEOUT"
		}
		// 已选片后的恢复或定位发现同一业务身份消失，按覆盖失效报告。
		if o.kind != "playback.open" && result.code == "RECORDING_NOT_FOUND" {
			result.code = "RECORDING_REMOVED"
		}
		return
	}
	codec = string(media.VideoCodecForKind(first.Frame.Kind))
	// 暂停定位也验证首个完整 AU，但返回前不持有文件或媒体轨道。
	// 这样 resume 必须重新验证循环覆盖后的实际资源。
	// play=false 是明确的暂停意图，不是等待客户端订阅后自动开播。
	// 这里不创建音视频轨道，后续恢复必须再次打开当前逻辑录像。
	if !o.target.play {
		if err = reader.Close(); err != nil {
			result.err, result.code = err, "CLEANUP_TIMEOUT"
			return
		}
		reader = nil
		report(true)
		c.notify(ctx, workerEvent{op: o, ready: true, info: info})
		return
	}
	// 建会起播先持有已验证的首帧，等待本次观看者；等待期由会话上下文约束。
	// 读卡和发布各自有界，重叠的入房时间不会提前耗尽发布预算。
	if o.initial {
		advance("wait_viewer")
		cancelPrepare()
		select {
		case <-ctx.Done():
			result.err = ctx.Err()
			return
		case <-c.initialPublish:
		}
		prepare, cancelPrepare = context.WithTimeout(ctx, 5*time.Second)
		defer cancelPrepare()
	}
	// 从非零媒体时钟起点发送，避免第一帧与未初始化状态混淆。
	// 历史 UTC 仍保存在 At，绝不替换成这个传输相对值。
	first.Frame.TimestampUS = 1
	var audioSID string
	if o.target.audio {
		// 编码器的生命周期覆盖整个代次，准备期限仍约束发布；失去许可或拖动会取消两者。
		advance("decode_audio")
		if err = audio.add(ctx, first.Audio); err != nil {
			result.err, result.code = err, "MEDIA_CORRUPT"
			return
		}
		advance("publish_audio")
		audioSID, err = c.options.Transport.StartAudio(prepare, o.gen)
		if err != nil {
			result.err, result.code = err, "INTERNAL_ERROR"
			if prepare.Err() == context.DeadlineExceeded {
				result.code = "PREPARE_TIMEOUT"
			}
			return
		}
	}
	advance("publish_video")
	sid, err := c.options.Transport.Start(prepare, o.gen, first.Frame)
	if err != nil {
		result.err, result.code = err, "PREPARE_TIMEOUT"
		if !errors.Is(prepare.Err(), context.DeadlineExceeded) {
			result.code = "INTERNAL_ERROR"
		}
		return
	}
	// 发布首帧后仍可能已经被新拖动取消，不能把此时的 SID 提交为新事实。
	// 旧轨道会在统一 defer 取消发布，状态机不会接纳它的迟到 ready。
	if err = ctx.Err(); err != nil {
		result.err = err
		return
	}
	report(true)
	c.notify(ctx, workerEvent{op: o, ready: true, info: info, sid: sid, audioSID: audioSID})
	// 仅停止准备定时器，持续发送仍受当前操作和观看生命周期约束。
	// 新暂停或拖动通过操作 cancel 收口，不复用已经结束的准备上下文。
	cancelPrepare()
	// RTP 使用从一开始的单调媒体时钟；跨 UTC 缺口不等待真实缺失时长。
	// 设备实际发送进度与客户端最终呈现时间仍是两个事实。
	elapsed := time.Duration(first.Frame.DurationUS) * time.Microsecond
	origin := time.Now()
	firstReadCount, firstReadTime := reads.GOPReads, reads.GOPTime
	lastSent, lastSentWall := first.At, origin
	var audioDecode, audioSend, frameReads, videoWrites time.Duration
	var keyframeDrops int
	// 只在退出时汇总持续播放数据，避免按帧记录日志挤占媒体线程。
	defer func() {
		c.log().Info("playback progress timing", "req_id", o.req.ID, "generation", o.gen, "codec", codec,
			"audio", o.target.audio, "wall_ms", time.Since(origin).Milliseconds(),
			"last_sent_ms", lastSentWall.Sub(origin).Milliseconds(), "position_advance_ms", lastSent.Sub(first.At).Milliseconds(),
			"scheduled_media_ms", elapsed.Milliseconds(), "keyframe_drops", keyframeDrops,
			"gop_reads", reads.GOPReads-firstReadCount, "gop_ms", (reads.GOPTime - firstReadTime).Milliseconds(),
			"frame_read_ms", frameReads.Milliseconds(), "audio_decode_ms", audioDecode.Milliseconds(),
			"audio_send_ms", audioSend.Milliseconds(), "video_write_ms", videoWrites.Milliseconds())
	}()
	if o.target.audio {
		audioStarted := time.Now()
		if err = audio.send(ctx, c.options.Transport, o.gen, first, origin, 0, info.EndAt); err != nil {
			result.err, result.code = err, "INTERNAL_ERROR"
			return
		}
		audioSend += time.Since(audioStarted)
	}
	previousEnd := first.At.Add(elapsed)
	current := first.Range
	c.notify(ctx, workerEvent{op: o, at: first.At, coverage: current})
	for {
		readStarted := time.Now()
		frame, err := reader.Next(ctx)
		frameReads += time.Since(readStarted) // 包含 GOP 读取与帧封装转换。
		// EOF 是当前可用读取的自然结束，不与卡移除、损坏或取消混为一谈。
		// 结束仍关闭媒体轨道，控制连接保持可用于下一次选片。
		if errors.Is(err, io.EOF) {
			// 最后一帧的时长也属于播放窗口，取消仍能即时终止等待。
			timer := time.NewTimer(max(time.Until(origin.Add(elapsed)), 0))
			select {
			case <-ctx.Done():
				timer.Stop()
				result.err = ctx.Err()
				return
			case <-timer.C:
			}
			result.at = previousEnd
			result.reason = "eof"
			if !previousEnd.Before(info.EndAt) {
				result.reason = "window_end"
			}
			return
		}
		if err != nil {
			result.err, result.code = err, recording.PlaybackCode(err)
			// 已选片后的恢复或定位发现同一业务身份消失，按覆盖失效报告。
			if o.kind != "playback.open" && result.code == "RECORDING_NOT_FOUND" {
				result.code = "RECORDING_REMOVED"
			}
			return
		}
		// 比较微秒历史边界识别短缺口，不能只依赖整秒显示时间。
		// 跳过仅限当前 reader 已验证的同一录像范围。
		// 以索引相同的微秒差值判定缺口，15 fps 的整数帧时长在 IDR 边界会留下 20 微秒尾差。
		if !recording.ContinuousCoverage(previousEnd.UnixMicro(), frame.At.UnixMicro()) {
			// 在缺口前结束并提供下一可用时间，客户端自己决定是否再次定位。
			// 不能为了继续播放自动改成 skip 或跳到下一条逻辑录像。
			if o.target.gap == "stop" {
				result.at = previousEnd
				result.reason = "gap"
				result.next = atPointer(frame.At)
				return
			}
			// skip 只在同一逻辑录像内推进，不选择其他文件身份或卡。
			// 缺口事件先于下一帧进度，界面保留真实 UTC 跳变。
			audio.reset()
			c.notify(ctx, workerEvent{op: o, gap: true, from: previousEnd, at: frame.At, coverage: frame.Range})
		}
		wait := time.Until(origin.Add(elapsed))
		// 媒体节拍来自样本累计时长，磁盘快不能导致一口气推完整段。
		// 等待时监听控制取消，暂停无需等完整 GOP 的播放时长。
		if wait > 0 {
			timer := time.NewTimer(wait)
			select {
			case <-ctx.Done():
				timer.Stop()
				result.err = ctx.Err()
				return
			case <-timer.C:
			}
		}
		frame.Frame.TimestampUS = uint64(elapsed/time.Microsecond) + 1
		writeStarted := time.Now()
		err = c.options.Transport.Write(ctx, o.gen, frame.Frame)
		videoWrites += time.Since(writeStarted)
		if err == nil {
			lastSent, lastSentWall = frame.At, time.Now()
		} else if errors.Is(err, ErrAwaitKeyframe) {
			keyframeDrops++
		}
		// 丢包后的非 IDR 丢弃是受控恢复状态，不是媒体损坏。
		// 其他写入失败立即收口，不无限重试网络或缓存整段录像。
		if err != nil && !errors.Is(err, ErrAwaitKeyframe) {
			result.err, result.code = err, "INTERNAL_ERROR"
			return
		}
		// 丢包恢复等待期间仍推进媒体时钟，但不虚报被丢弃帧已发送。
		duration := time.Duration(frame.Frame.DurationUS) * time.Microsecond
		if o.target.audio {
			audioStarted := time.Now()
			if e := audio.add(ctx, frame.Audio); e != nil {
				result.err, result.code = e, "MEDIA_CORRUPT"
				return
			}
			audioDecode += time.Since(audioStarted)
			sendStarted := time.Now()
			if e := audio.send(ctx, c.options.Transport, o.gen, frame, origin, elapsed, info.EndAt); e != nil {
				result.err, result.code = e, "INTERNAL_ERROR"
				return
			}
			audioSend += time.Since(sendStarted) // 音频发送包含按 RTP 计划等待的时间。
		}
		elapsed += duration
		previousEnd = frame.At.Add(duration)
		current = frame.Range
		// 被 RTP 恢复门禁丢掉的帧不能冒充已经发送的播放进度。
		// 后续 IDR 恢复成功后，再按真实 UTC 推进客户端游标。
		if err == nil {
			c.notify(ctx, workerEvent{op: o, at: frame.At, coverage: current})
		}
	}
}
