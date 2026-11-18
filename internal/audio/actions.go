// 音频请求处理保持停止优先：队列满也先使旧播放门禁失效。
// 每个动作最多五秒，过期检查排在原请求缓存查询之后。
package audio

import (
	"context"
	"errors"
	"time"
)

// rejectLocked 不覆盖同 ID 的原记录，避免冲突请求破坏真实最终 ACK。
// rejectLocked 的失败只属于本次输入。
// 它不触碰原请求已完成的副作用。
// 正式状态快照仍随失败 ACK 返回。
// 输出继续使用设备共享序号。
func (c *Controller) rejectLocked(r *Request, code string) {
	packet, err := c.nextLocked("ack", r.ID, ackPayload{OK: false, Code: code, State: c.state})
	if err != nil {
		c.cancel()
		return
	}
	c.sendLocked(r.Sender, packet)
}

// Receive 可在 SDK 数据回调中调用，只解析小包、变更目标并入队。
// 它不执行网络或驱动操作；所有副作用由固定的方向工作者完成。
// Receive 不相信正文中的来源身份。
// 解析失败不会占用幂等表容量。
// 只有可信 viewer 可以推进请求水位。
// 过期输入不执行硬件操作。
// 原请求重放优先于所有新请求判断。
// 当前动作的取消身份不会因重试变化。
// 锁内只进行有限状态与队列操作。
func (c *Controller) Receive(topic string, packet []byte, sender string) {
	r, code := Parse(topic, packet, sender, c.options.SessionID, c.options.DeviceID)
	if r == nil {
		return
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closed || c.ctx.Err() != nil {
		return
	}
	// 原记录优先于过期和序号水位，相同包原样重放，冲突只拒绝本次。
	// 相同请求只重放最近阶段的原始字节。
	// 已经完成的请求不会重开采集器。
	// 相同 ID 携带不同载荷明确失败。
	// 冲突不能覆盖原记录供后续重放。
	if cached := c.cache[key(r)]; cached != nil {
		if code != "" || cached.request.Fingerprint != r.Fingerprint {
			c.rejectLocked(r, "BAD_PAYLOAD")
		} else {
			c.sendLocked(sender, cached.packet)
		}
		return
	}
	if code != "" {
		c.rejectLocked(r, code)
		return
	}
	// 使用墙钟判断协议期限。
	// 媒体单调时间不参与控制过期判断。
	// 缓存命中已在前面完成。
	// TTL 只作用于可安全淘汰的完成记录。
	now := c.options.Now()
	if r.Expires <= float64(now.UnixNano())/1e9 {
		c.rejectLocked(r, "EXPIRED")
		return
	}
	// 水位保护当前观看整个寿命。
	// 低序号的新 ID 不能重新接管已停止路径。
	// 这与请求缓存的保留时间分别处理。
	// 缓存淘汰不意味着允许重放旧动作。
	if watermark, exists := c.viewers[sender]; exists && r.Sequence <= watermark {
		c.rejectLocked(r, "STALE_SEQ")
		return
	}
	if _, exists := c.viewers[sender]; !exists && len(c.viewers) >= 8 {
		c.rejectLocked(r, "BUSY")
		return
	}
	// 水位在整个观看内保留，即使对应 ACK 已按容量和 TTL 淘汰。
	c.viewers[sender] = r.Sequence
	for id, cached := range c.cache {
		if !cached.pending && now.Sub(cached.created) >= 60*time.Second {
			delete(c.cache, id)
		}
	}
	// 容量限制只拒绝新接纳，不关闭整个主控。
	// 待完成动作不能被淘汰让新请求抢占。
	// 停止操作先撤销现有门禁。
	// 无法缓存停止确认时明确 BUSY。
	// 客户端应按未确认停止结束观看。
	if len(c.cache) >= 32 {
		// 停止是安全的幂等收口，即使无法保存回执也不能保留播放。
		// 此时明确 BUSY，客户端按未确认停止结束观看，而非伪报成功。
		if r.Kind != "audio.state.get" && !r.Enabled {
			d := &c.mic
			if r.Kind == "audio.talk.set" {
				d = &c.talk
			}
			c.scheduleLocked(d, false, r.Sender, "", nil)
		}
		c.rejectLocked(r, "BUSY")
		return
	}
	// 登记发生在调度执行器之前。
	// 即使准备很快完成也能找到原记录。
	// 记录初始为 pending，禁止 TTL 淘汰。
	// 最终 ACK 会在同一条记录中替换阶段。
	c.cache[key(r)] = &savedReply{request: *r, created: now, pending: true}
	// 状态发现只读取已有事实。
	// 它不打开 AI 或 AO。
	// 成功必须同时携带完整能力和状态。
	// 查询也参与发送方序号防重放。
	if r.Kind == "audio.state.get" {
		c.ackLocked(r, "COMPLETED", true, true)
		return
	}
	d := &c.mic
	if r.Kind == "audio.talk.set" {
		d = &c.talk
	}
	// 只有开启需要检查能力与总开关。
	// 停止在不支持全双工时仍要清理。
	// 不把普通音频失败降级成半双工成功。
	// 另一方向的已确认意图保持独立。
	if r.Enabled {
		if d == &c.mic && !c.caps.Listen || d == &c.talk && !c.caps.Talk {
			c.ackLocked(r, "UNSUPPORTED_TYPE", false, true)
			return
		}
		// 全局许可不能被会话请求隐式修改。
		// 关闭许可时拒绝新的采集准备。
		// 重新打开总开关也要新听音请求。
		// 手机到扬声器播放不受此总开关限制。
		if d == &c.mic && !c.state.MicrophoneEnabled {
			c.ackLocked(r, "MICROPHONE_DISABLED", false, true)
			return
		}
		// 发话要求同时采集和播放的实现能力。
		// 静音设备上行不能冒充全双工。
		// 本次未开启听音时也不自动开启它。
		// 能力不满足时给出确定错误码。
		if d == &c.talk && (c.caps.DuplexMode == nil || *c.caps.DuplexMode != "FULL_DUPLEX") {
			c.ackLocked(r, "DUPLEX_UNSUPPORTED", false, true)
			return
		}

		// 当前轨道只能由原实际发送者重复确认，不能借同 SID 获得他人状态成功。
		// 同一 SID 的重复开启只允许原发送者。
		// 序号合法并不授予他人轨道的使用权。
		// 这里保护已经运行及仍在准备的路径。
		// 身份错误不能抢占现有对讲。
		if d == &c.talk && (c.state.TalkEnabled || d.current != nil && d.current.enabled) && d.owner != sender {
			c.ackLocked(r, "TRACK_MISMATCH", false, true)
			return
		}
		// 停止后的旧 SID 在整次观看内退休；有限集合耗尽时仍允许停止和查询。
		if d == &c.talk && !c.state.TalkEnabled && (d.current == nil || !d.current.enabled) {
			if c.usedSIDs[r.TrackSID] {
				c.ackLocked(r, "TRACK_MISMATCH", false, true)
				return
			}
			if len(c.usedSIDs) >= 64 {
				c.ackLocked(r, "BUSY", false, true)
				return
			}
		}
		// 另一 SID 已运行或准备中时不抢占；先停止再发布新轨道。
		if d == &c.talk && (c.state.TalkEnabled && c.state.TrackSID != r.TrackSID || d.current != nil && d.current.enabled && d.current.sid != r.TrackSID) {
			c.ackLocked(r, "BUSY", false, true)
			return
		}
	}
	// 同目标请求共享一次实际准备。
	// 等待者数量单独限制为八个。
	// 各请求仍保留各自的 ACK 关联。
	// 同 SID 同发送者才可共享对讲目标。
	// 等待表满不新建额外后台任务。
	if d.current != nil && d.current.enabled == r.Enabled && (d != &c.talk || !r.Enabled || d.current.sid == r.TrackSID && d.current.sender == sender) {
		// 同一目标共享工作，只有 ACK 等待身份增加且数量仍有界。
		if len(d.current.requests) >= 8 {
			c.ackLocked(r, "BUSY", false, true)
			return
		}
		d.current.requests = append(d.current.requests, r)
		c.ackLocked(r, "ACCEPTED", true, false)
		return
	}
	// 没有后台目标时才考虑无操作完成。
	// error 状态不能被空比较抹除。
	// 已就绪 SID 重复开启不重新打开 AO。
	// 新的关闭可清除已确认的错误态。
	already := d == &c.mic && c.state.ListenEnabled == r.Enabled && c.state.MicState != "error" || d == &c.talk && c.state.TalkEnabled == r.Enabled && c.state.TalkState != "error" && (!r.Enabled || c.state.TrackSID == r.TrackSID)
	if d.current == nil && already {
		c.ackLocked(r, "COMPLETED", true, true)
		return
	}
	c.ackLocked(r, "ACCEPTED", true, false)
	c.scheduleLocked(d, r.Enabled, sender, r.TrackSID, r)
}

// scheduleLocked 撤销旧动作并替换单槽目标，不积累后台 goroutine。
// 旧请求按资源已被较新目标取代回 BUSY，绝不发出迟到开启成功。
// scheduleLocked 只由持锁调用者使用。
// 旧准备先取消，再推进新代际。
// 尚未确认的旧开启不会补发成功。
// 单槽目标替换不积累点击次数。
// 每个新动作得到独立五秒截止时间。
// 实际停止复用同一个方向工作者。
// SID 在本观看内一经使用便退休保护。
func (c *Controller) scheduleLocked(d *direction, enabled bool, sender, sid string, r *Request) *action {
	if old := d.current; old != nil {
		old.cancel()
		for _, waiting := range old.requests {
			c.ackLocked(waiting, "BUSY", false, true)
		}
	}
	if d == &c.talk && enabled {
		d.owner = sender
		c.usedSIDs[sid] = true
	}
	d.generation++
	d.played = 0
	// 同步门禁保证停止不会排在仍阻塞的音频写入队列之后。
	// 同步门禁先于异步硬件队列推进。
	// 旧媒体回调携带旧代际会被拒绝。
	// 这里不能等待驱动或网络。
	// 关闭命令不能排在无限播放缓冲之后。
	c.options.Executor.Invalidate(d.name, d.generation)
	ctx, cancel := context.WithTimeout(c.ctx, 5*time.Second)
	job := &action{ctx: ctx, cancel: cancel, generation: d.generation, enabled: enabled, sender: sender, sid: sid, done: make(chan struct{})}
	if r != nil {
		job.requests = []*Request{r}
	}
	d.current = job
	select {
	case dropped := <-d.queue:
		dropped.cancel()
		dropped.complete(context.Canceled)
	default:
	}
	d.queue <- job
	return job
}

// complete 只发布一次结果，取消队列与工作者完成不会重复关闭通道。
// result 在 close(done) 前写入，等待者通过通道同步读取。
// complete 发布的是实际工作结果。
// 一次关闭为等待者建立内存同步。
// 队列替换与正常返回都可尝试完成。
// once 保证不会重复关闭通道。
func (a *action) complete(err error) { a.once.Do(func() { a.result = err; close(a.done) }) }

// worker 串行执行本方向任务；方向之间保持并行，从而支持全双工。
// 即使根上下文已取消，最后仍给真实关闭一个独立有界预算。
// worker 不持控制锁调用外部执行器。
// 同方向只有这一个耗时执行入口。
// 另一个方向不等待本方向的 RTP。
// 退出后仍尝试独立有界清理。
// 已取消原观看不跳过资源释放。
// 旧动作返回只通知自身等待者。
func (c *Controller) worker(d *direction) {
	defer c.workers.Done()
	defer func() {
		c.mu.Lock()
		generation := d.generation
		c.mu.Unlock()
		cleanup, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		_ = c.options.Executor.Apply(cleanup, d.name, false, "", "", generation)
	}()
	for {
		select {
		case <-c.ctx.Done():
			return
		// 队列通知不等于任务仍有效。
		// 执行前重新比对当前目标。
		// 已经取消的旧队列项只完成自己的等待者。
		// 不允许它重新设置 enabled。
		case job := <-d.queue:
			c.mu.Lock()
			current := (d.current == job || job.cleanupOnly) && !c.closed
			c.mu.Unlock()
			if !current || job.ctx.Err() != nil {
				job.complete(context.Canceled)
				continue
			}
			err := c.options.Executor.Apply(job.ctx, d.name, job.enabled, job.sender, job.sid, job.generation)
			c.mu.Lock()
			// 只有最新目标能提交新的状态事实。
			// 较早完成的任务不能覆盖较新停止。
			// 错误清 enabled，并保留正式错误码。
			// 成功 ACK 按实际完成后的状态生成。
			// 首写乱序事实在准备完成后补发。
			// 音频状态变化不写成 MQTT 新属性。
			if d.current == job && !c.closed && c.ctx.Err() == nil {
				before := c.state
				d.current = nil
				// 错误码来自实际执行结果。
				// 本地取消不能伪造一次成功。
				// 错误态必须保留给后续状态查询。
				code := "COMPLETED"
				if err != nil {
					code = "MEDIA_ERROR"
					var typed *Error
					if errors.As(err, &typed) {
						code = typed.Code
					} else if errors.Is(err, context.DeadlineExceeded) {
						code = "TIMEOUT"
					}
				}
				if d == &c.mic {
					c.state.ListenEnabled = job.enabled && err == nil
					if !c.caps.Listen {
						c.state.MicState = "unsupported"
					} else if err != nil {
						// 停止失败优先呈现真实故障，不能被全局 disabled 掩盖。
						c.state.MicState = "error"
					} else if !c.state.MicrophoneEnabled {
						c.state.MicState = "disabled"
					} else if job.enabled {
						c.state.MicState = "publishing"
					} else {
						c.state.MicState = "idle"
					}
				} else {
					c.state.TalkEnabled = job.enabled && err == nil
					c.state.TrackSID = ""
					if !c.caps.Talk {
						c.state.TalkState = "unsupported"
					} else if err != nil {
						c.state.TalkState = "error"
					} else if job.enabled {
						c.state.TalkState = "ready"
						c.state.TrackSID = job.sid
					} else {
						c.state.TalkState = "idle"
					}
				}
				if err != nil {
					c.state.ErrorCode = code
				} else if c.state.MicState != "error" && c.state.TalkState != "error" {
					c.state.ErrorCode = ""
				}
				for _, waiting := range job.requests {
					c.ackLocked(waiting, code, err == nil, true)
				}
				if c.state != before {
					c.stateLocked()
				}
				// 首个有效 PCM 若先于订阅准备完成，仍只按当前代际确认。
				if d == &c.talk && err == nil && job.enabled && d.played == job.generation {
					c.state.TalkState = "playing"
					c.stateLocked()
				}
			}
			c.mu.Unlock()
			job.cancel()
			job.complete(err)
		}
	}
}

// SetMicrophoneEnabled 应用持久全局许可，关闭取消任何未完成采集准备。
// 再次全局开启只恢复接受新请求的资格，不恢复旧听音意图。
// SetMicrophoneEnabled 由全局属性工作者调用。
// false 必须取消仍在等待的听音准备。
// 完成前不声称驱动已经停止。
// true 只恢复接受新请求的资格。
// 它不能更改 talkEnabled 或当前 SID。
// 停止结果通过 action.done 有界等待。
func (c *Controller) SetMicrophoneEnabled(ctx context.Context, enabled bool) error {
	c.mu.Lock()
	if c.closed || c.ctx.Err() != nil {
		c.mu.Unlock()
		return context.Canceled
	}
	before := c.state
	c.state.MicrophoneEnabled = enabled
	if enabled {
		if c.caps.Listen && c.state.MicState == "disabled" {
			c.state.MicState = "idle"
		}
		if before != c.state {
			c.stateLocked()
		}
		c.mu.Unlock()
		return nil
	}
	job := c.scheduleLocked(&c.mic, false, "", "", nil)
	c.mu.Unlock()
	select {
	case <-job.done:
		return job.result
	case <-ctx.Done():
		return ctx.Err()
	case <-c.ctx.Done():
		return context.Canceled
	}
}

// Playing 只接受当前代际的真实 AO 写入事实，不把 RTP 到达当成出声。
// ready 后静音或 DTX 可保持 playing，旧回调不能激活新播放。
// Playing 不能由 RTP 到达推导。
// 代际必须与当前目标严格相等。
// 先到的首写标记等待 ready 事实。
// 重复首写不反复发送 playing。
// 没有当前播放路径时不激活状态。
func (c *Controller) Playing(generation uint64) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if !c.closed && c.talk.generation == generation {
		c.talk.played = generation
	}
	if !c.closed && c.talk.generation == generation && c.state.TalkEnabled && c.state.TalkState == "ready" {
		c.state.TalkState = "playing"
		c.stateLocked()
	}
}

// Failed 由执行器的有界故障事件调用，只收口匹配代际的音频方向。
// 不关闭视频，也不会让旧失败影响后来成功接管的轨道。
// Failed 只处理本代际的故障。
// 受影响方向立即取消并失效。
// 另一方向不被顺带关闭。
// 错误收口仍进入同一清理队列。
// 旧故障不能取消新轨道。
// 故障清理不会伪报一次正常恢复。
func (c *Controller) Failed(name string, generation uint64) {
	c.mu.Lock()
	defer c.mu.Unlock()
	d := &c.mic
	if name == "talk" {
		d = &c.talk
	}
	if c.closed || d.generation != generation {
		return
	}
	if d.current != nil {
		d.current.cancel()
		for _, r := range d.current.requests {
			c.ackLocked(r, "MEDIA_ERROR", false, true)
		}
		d.current = nil
	}
	d.generation++
	c.options.Executor.Invalidate(d.name, d.generation)
	if d == &c.mic {
		c.state.ListenEnabled = false
		c.state.MicState = "error"
	} else {
		c.state.TalkEnabled = false
		c.state.TalkState = "error"
		c.state.TrackSID = ""
	}
	c.state.ErrorCode = "MEDIA_ERROR"
	c.stateLocked()
	// 清理通过同一单槽方向工作者进行，不在故障回调中访问驱动。
	ctx, cancel := context.WithTimeout(c.ctx, 5*time.Second)
	job := &action{ctx: ctx, cancel: cancel, generation: d.generation, done: make(chan struct{}), cleanupOnly: true}
	select {
	case old := <-d.queue:
		old.cancel()
		old.complete(context.Canceled)
	default:
	}
	d.queue <- job
}

// TrackEnded 对匹配代际执行正常停止，用于轨道卸载、离开或再次静音。
// 初始静音不调用此入口，媒体层先核对是否见过解除静音。
// TrackEnded 对应明确轨道生命周期事件。
// 普通 RTP 暂停不调用此入口。
// 初始 muted 预发布也不调用它。
// 正常结束发话会清除对应 SID。
func (c *Controller) TrackEnded(generation uint64) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.closed || c.ctx.Err() != nil || c.talk.generation != generation {
		return
	}
	c.scheduleLocked(&c.talk, false, "", "", nil)
}
