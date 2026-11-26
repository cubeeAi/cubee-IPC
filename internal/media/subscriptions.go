// 直播与录像分别持有独立的有界订阅，不在采集线程中等待消费者。
// 共享载荷是 Go 已拥有的完整 AU，消费者只能读取，不能修改其字节。
// 同一角色只能持有一个订阅，避免无界增加媒体保留内存。
package media

import (
	"context"
	"errors"
	"time"
)

// Consumer 标识明确的媒体用途，不表示平台观看授权。
// 只有固定的直播和录像角色可以申请本地采集引用。
type Consumer uint8

// captureCleanupBudget 为准备失败保留独立回收时间，单位为真实持续时间。
const captureCleanupBudget = 5 * time.Second

const (
	// Viewer 继续受既有 MQTT、会话和 LiveKit 授权控制。
	Viewer Consumer = iota + 1
	// Recorder 只供显式启用的本地录像控制器使用。
	Recorder
)

// 实板曾有 364 ms 的单次发送停顿。按 30 fps 给直播留约 800 ms 的突发余量。
// 2 MiB 压缩载荷预算给 1440p 关键帧留空间，长时间积压仍从关键帧恢复。
const viewerQueueFrames = 24
const viewerQueueBytes = 2 * 1024 * 1024

// 1440p 实板回填曾单次阻塞近两秒。按 30 fps 留四秒槽位，载荷仍受原 2 MiB 上限约束。
const recorderQueueSeconds = 4

// RecorderMaxQueueAge 限制 TF 回填预录和提交索引期间的排队时间。
const RecorderMaxQueueAge = recorderQueueSeconds * time.Second
const recorderQueueFrames = recorderQueueSeconds * 30
const recorderQueueBytes = 2 * 1024 * 1024

// 主路的 frameSubscriber 在 Process.mu 内访问；副路则由唯一的 socket 读任务持有。
// 每帧 512 KiB 上限由读取者校验。直播和录像各自限制驻留帧数及载荷字节。
// 丢帧后丢弃增量帧，直到收到包含 SPS/PPS 的新 IDR。
// 每个订阅独立恢复，慢录像不能清空直播队列。
type frameSubscriber struct {
	// frames 只保存已经经过 readFrames 校验的完整 AU。
	frames chan Frame
	// waitingKey 为本角色的参考链状态，不与另一角色共享。
	waitingKey bool
	// disabled 只用于观看者切到副路时，停止为其排队主路 AU。
	disabled bool
	// 仅分发者在 mu 下保存溢出事实，交给录像消费者记录，避免在采集锁里写日志。
	overflowAtUS     int64
	overflowSequence uint64
	// recentBytes 仅存长度，按最近成功入队的顺序排列；不会延长已消费帧的载荷寿命。
	// frames 只有这一个生产者，消费端只从队头读取，所以最后 len(frames) 项正是驻留帧。
	recentBytes [recorderQueueFrames]int
}

// Lease 拥有一次采集引用和独立订阅，不能复用于下一代采集。
// Release 必须在消费者停止读帧、音频和网络对象关闭后调用。
// 多次释放是幂等的，旧引用不能停止后来启动的媒体进程。
// Frames 的载荷为只读共享字节，不归调用者修改或交还 SDK。
type Lease struct {
	// Frames 在进程停止或本引用释放时关闭。
	Frames <-chan Frame
	// process 的整个寿命由设备根上下文约束，本引用不会延长设备退出。
	process *Process
	// consumer 创建后不再变化，映射用同一角色定位当前对象。
	consumer Consumer
	// unsubscribe 绑定具体订阅对象，停止后可重复调用。
	unsubscribe func()
}

// Acquire 串行获取本地采集引用，只有第一个使用者真正启动进程。
// 准备失败时回收新取得的硬件，已有使用者的资源保持原所有权。
// 引用管理锁只用于资源操作，不在分发帧的实时路径中持有。
// 取消等待不能产生一个调用者不知道的有效引用。
func (p *Process) Acquire(ctx context.Context, consumer Consumer) (*Lease, error) {
	// 锁覆盖启动与登记，避免两个首次使用者同时创建子进程。
	// 采集分发使用另一把 mu，因此等待硬件不阻塞分发锁。
	p.ownership.Lock()
	defer p.ownership.Unlock()
	if consumer != Viewer && consumer != Recorder {
		return nil, errors.New("invalid camera consumer")
	}
	// 调用前已取消的请求不能取得硬件或登记隐形引用。
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	// 同一角色的容量固定为一，重复取得引用不允许绕过观看容量。
	if p.owners[consumer] != nil {
		return nil, errors.New("camera consumer already acquired")
	}
	// 已有引用但进程已失败时不能悄悄替换其底层资源。
	// 先由旧消费者释放，再允许新一轮采集。
	if len(p.owners) != 0 && !p.Running() {
		return nil, errors.New("camera failed; existing consumers must release")
	}
	// 记录是否由本次负责首次资源获取，失败只能清理自己的新启动。
	// 第二个角色订阅失败时，不能停掉第一个角色的采集。
	started := len(p.owners) == 0
	if err := p.Start(ctx); err != nil {
		if started {
			p.stopOwned()
		}
		return nil, err
	}
	if err := ctx.Err(); err != nil {
		if started {
			p.stopOwned()
		}
		return nil, err
	}
	// 开始分发前仍须建立独立 IDR 边界，不复用另一消费者的排队帧。
	// 订阅失败不会把未完成对象写入引用映射。
	frames, detach, err := p.subscribe(consumer)
	if err != nil {
		if started {
			p.stopOwned()
		}
		return nil, err
	}
	// 引用和订阅一同提交，调用者拿到对象后才拥有释放职责。
	lease := &Lease{Frames: frames, process: p, consumer: consumer, unsubscribe: detach}
	if p.owners == nil {
		p.owners = make(map[Consumer]*Lease, 2)
	}
	p.owners[consumer] = lease
	return lease, nil
}

// SelectPrimaryVideo 为 Viewer 切换主路订阅。恢复时从新的关键帧开始。
// 引用对象和当前所有者必须一致，释放后的旧观看不能操作新队列。
// 锁顺序与 Acquire、Release 一致，先持引用管理锁再进入分发锁。
func (l *Lease) SelectPrimaryVideo(enabled bool) {
	p := l.process
	p.ownership.Lock()
	defer p.ownership.Unlock()
	// 录像队列不会经过这条切档 API，也不主动申请历史视频转码。
	if l.consumer != Viewer || p.owners[Viewer] != l {
		return
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	// 同一个锁内暂停取流和清空旧等待帧，防止回到主路后先交付挂起前的参考帧。
	if subscriber := p.subscribers[Viewer]; subscriber != nil {
		// 停用只作用于 Viewer 条目，主摄像头设备仍由工作中的 Lease 管理。
		subscriber.disabled = !enabled
		subscriber.waitingKey = true
		drainFrames(subscriber.frames)
		// 仅重新启用才需要主路 IDR。关闭不增加主录像 GOP 轮转。
		if enabled {
			p.RequestKeyframe()
		}
	}
}

// Release 摘除自己的订阅，仅最后一个使用者停止 C 采集进程。
// 调用者提供独立清理预算，不能沿用已经取消的观看上下文。
// 锁内比较引用身份，强制停止前的旧引用不影响新的同角色使用者。
// 即使停机失败也返回错误，不能声称硬件已经正常释放。
func (l *Lease) Release(ctx context.Context) error {
	// 调用者必须使用 Acquire 返回的对象，不能构造空引用。
	// 对象身份比较是旧轮次隔离依据，不能只比较 Consumer 编号。
	p := l.process
	p.ownership.Lock()
	defer p.ownership.Unlock()
	if p.owners[l.consumer] != l {
		return nil
	}
	// 先撤销引用身份，再关闭其队列，后续重复释放即成为空操作。
	// 如果还有另一角色，保留相同进程及其实际编码状态。
	delete(p.owners, l.consumer)
	l.unsubscribe()
	if len(p.owners) != 0 {
		return nil
	}
	// 最后一次释放取得进程操作锁，确保与真实停机顺序一致。
	// 超时错误上交设备层，不能以引用映射已空冒充正常 SDK 退出。
	p.operation.Lock()
	defer p.operation.Unlock()
	return p.stopLocked(ctx)
}

// stopOwned 只供 Acquire 失败清理使用，调用时已持 ownership。
// 清理使用独立预算，不因准备上下文已取消而留下子进程。
// 失败由上层原始错误和进程状态保留，不发布就绪引用。
func (p *Process) stopOwned() {
	stop, cancel := context.WithTimeout(context.Background(), captureCleanupBudget)
	defer cancel()
	p.operation.Lock()
	defer p.operation.Unlock()
	_ = p.stopLocked(stop)
}

// subscribe 创建固定角色的有界队列，只在实际采集就绪后成功。
// 身份由订阅对象区分，旧退订不会关闭同角色的新对象。
// 此函数不负责平台授权，外层观看流程仍须完成现有按次授权。
// 创建时请求新 IDR，不借用上一个消费者的解码参考状态。
func (p *Process) subscribe(consumer Consumer) (<-chan Frame, func(), error) {
	// 固定角色检查也覆盖不持引用的诊断调用，容量不能由外部编号扩展。
	if consumer != Viewer && consumer != Recorder {
		return nil, nil, errors.New("invalid camera consumer")
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	if !p.active || p.subscribers[consumer] != nil {
		return nil, nil, errors.New("camera unavailable or consumer already subscribed")
	}
	if p.subscribers == nil {
		p.subscribers = make(map[Consumer]*frameSubscriber, 2)
	}
	// 固定容量限制延迟和保留内存，不能用无界切片缓存慢消费者。
	// 初始等待 IDR，避免从依赖旧参考帧的增量帧开始。
	// 播放与录像各自使用有界容量和压缩字节预算。
	capacity := viewerQueueFrames
	if consumer == Recorder {
		capacity = recorderQueueFrames
	}
	subscriber := &frameSubscriber{frames: make(chan Frame, capacity), waitingKey: true}
	p.subscribers[consumer] = subscriber
	p.RequestKeyframe()
	stop := func() {
		p.mu.Lock()
		defer p.mu.Unlock()
		// 此检查与分发处于同一锁下，通道关闭不能和发送并发。
		// 同角色后来创建的新订阅不受旧停止回调影响。
		if p.subscribers[consumer] == subscriber {
			delete(p.subscribers, consumer)
			// 关闭时丢弃排队帧，停止许可后不能继续交付旧媒体。
			drainFrames(subscriber.frames)
			close(subscriber.frames)
		}
	}
	return subscriber.frames, stop, nil
}

// dispatchLocked 在持 mu 时逐个非阻塞分发完整 AU。
// 直播和录像独立限制为最多 2 MiB；相同 AU 共享只读载荷。
// 队列满时清除失去参考链的旧帧，合并请求新关键帧。
// 当前帧本身是 IDR 时可直接作为恢复入口。
// 本函数不调用磁盘、网络、用户回调或 SDK。
func (p *Process) dispatchLocked(frame Frame, key bool) {
	for consumer, subscriber := range p.subscribers {
		// 不活动的主路订阅不会被慢消费判断触发，录像继续由自己的策略控制。
		if subscriber.disabled || subscriber.waitingKey && !key {
			continue
		}
		// 每位消费者只接收自己的诊断；实际 AU 载荷仍为共享的只读字节。
		out := frame
		out.RecorderOverflowAtUS = subscriber.overflowAtUS
		out.RecorderOverflowSequence = subscriber.overflowSequence
		if !subscriber.offer(consumer, out) {
			if consumer == Recorder {
				subscriber.overflowAtUS = frame.ObservedAt.UnixMicro()
				subscriber.overflowSequence = frame.Sequence
				out.RecorderOverflowAtUS = subscriber.overflowAtUS
				out.RecorderOverflowSequence = subscriber.overflowSequence
			}
			drainFrames(subscriber.frames)
			subscriber.waitingKey = true
			p.RequestKeyframe()
			// 当前 IDR 可直接重建参考链。超限的帧即使是 IDR 也不能绕开字节预算。
			if !key || !subscriber.offer(consumer, out) {
				continue
			}
		}
		subscriber.waitingKey = false
		subscriber.overflowAtUS, subscriber.overflowSequence = 0, 0
	}
}

// offer 只在分发锁内调用。先核算当前队列的字节预算，再非阻塞地发送完整 AU。
// 即便消费者在核算期间取帧，占用也只会减少；不需要消费者回调或额外 goroutine。
func (s *frameSubscriber) offer(consumer Consumer, frame Frame) bool {
	limit := viewerQueueBytes
	if consumer == Recorder {
		limit = recorderQueueBytes
	}
	size := len(frame.Payload)
	for _, queued := range s.recentBytes[:len(s.frames)] {
		size += queued
	}
	if size > limit {
		return false
	}
	select {
	case s.frames <- frame:
		// 只移动该角色的槽位长度表。出队无需拿分发锁，下一帧按实时队深核算。
		copy(s.recentBytes[1:cap(s.frames)], s.recentBytes[:cap(s.frames)-1])
		s.recentBytes[0] = len(frame.Payload)
		return true
	default:
		return false
	}
}

// closeSubscribersLocked 在进程结束时唤醒全部媒体消费者。
// 删除映射先于后续新轮次使用，旧 detach 只比较各自对象身份。
// 调用者必须持 mu，避免与分发和退订并发关闭同一个通道。
func (p *Process) closeSubscribersLocked() {
	for consumer, subscriber := range p.subscribers {
		// 关闭时丢弃排队帧，停止许可后不能继续交付旧媒体。
		drainFrames(subscriber.frames)
		close(subscriber.frames)
		delete(p.subscribers, consumer)
	}
}

// drainFrames 在持有分发锁时清空固定容量队列，时间不随外部输入增长。
// 接收者可以同时取帧但不能补帧，返回值只统计本次实际移除的帧。
func drainFrames(frames chan Frame) int {
	for n := 0; n < cap(frames); n++ {
		select {
		case <-frames:
		default:
			return n
		}
	}
	return cap(frames)
}
