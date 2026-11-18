// 共享器属于整个设备生命周期，不属于某次观看。
// 观看和录像各取得独立逻辑 Audio 引用。
// 所有引用最终连接同一个已运行 C 媒体服务。
// 不会为录像另外启动一个争用 AI/AO 的进程。
// 物理连接仅负责硬件事实，逻辑引用负责自己的许可和代际。
// 观看结束只撤销本引用的意图，不结束仍有效的录像意图。
// 最后引用退出才关闭物理连接并等待其工作者完成。
// 麦克风、对讲和录像采音是三个独立内部方向。
// 对讲下行不受麦克风采集关闭的连带停止影响。
// 麦克风总许可同时约束听音和录像采音。
// 关闭总许可先撤销软件入口，再等待 C 确认硬件停止。
// 重新许可不自动恢复上一观看的临时听音意图。
// 持续录像的恢复由录像策略协调器单独执行。
// operation 锁串行化硬件控制和物理连接更换。
// mu 只保护快速引用表和各引用的活动标志。
// 实际 socket 调用不能占用 mu，防止阻塞帧分发。
// 所有网络音频仍由既有 RTC 会话授权，不在此引入新会话。
// 物理代际与每次观看的本地代际分别递增。
// 迟到停止和旧帧不能覆盖新引用的方向状态。
// 开启失败恢复本引用旧状态，错误不能伪装成已就绪。
// 采集帧的载荷只读共享，每个消费者拥有自己的队列头部。
// Opus 和 AAC 队列分别设限，慢消费者不拖住另一方。
// 数据溢出丢旧帧以约束延时，录像侧会识别时间断裂。
// 驱动事件有独立有限队列，溢出撤销对应逻辑引用。
// 唯一分发工作者读取物理连接，避免两个消费者竞争读取。
// 逻辑 Close 等待该引用摘除，不把 cancel 当作释放完成。
// 物理连接故障只取消属于该连接的现有引用。
// 旧连接引用清理完毕后，后续请求才能建立新连接。
// 共享器的能力来自真实服务响应，不由配置填充。
// 本模块不宣称 AEC、声学播放或实板编码质量已经验收。
// 设备级音频共享器为观看与录像分配独立逻辑引用。
// 物理 Unix 连接和 C AI/AO 始终只有一份，最后引用释放才断开。
package media

import (
	"context"
	"errors"
	"sync"
	"time"
)

// SharedAudio 的操作锁串行化硬件方向变更，状态锁仅保护引用集合。
// 慢 socket 调用不持状态锁，采集分发始终使用有界非阻塞队列。
type SharedAudio struct {
	// root 取消后所有物理与逻辑引用都必须退出，不被后续观看续命。
	root context.Context
	// open 只由 operation 锁内首次连接调用，返回的物理 Audio 归共享器。
	open func(context.Context) (*Audio, error)
	// operation 覆盖方向事务和连接更换；不得从分发回调持有后等待自身。
	operation sync.Mutex
	// mu 只保护快速状态和队列关闭，锁内不等待控制响应或磁盘。
	mu sync.Mutex
	// base 是唯一物理连接；分发退出只影响当时这一代。
	base *Audio
	// clients 最多两个条目，各自拥有许可、代际、队列与关闭信号。
	clients map[*Audio]struct{}
	// generation 属于物理连接，不复用某一观看的请求序号。
	generation uint64
	// microphoneAllowed 是所有采音消费者共同遵守的总许可。
	microphoneAllowed bool
}

// NewSharedAudio 不连接硬件，也不开始采集。
// root 由设备控制器拥有，不能使用某次观看的上下文。
func NewSharedAudio(root context.Context, open func(context.Context) (*Audio, error)) *SharedAudio {
	return &SharedAudio{root: root, open: open, clients: make(map[*Audio]struct{}), microphoneAllowed: true}
}

// Open 仅建立引用和发现能力，两个方向均保持关闭。
// 同一设备最多保留观看与录像两个引用，避免客户端数量无界增长。
// 本函数不授予任何采音或播放权限。
// 引用初态的三个方向均为关闭。
// 已存在的物理连接被借用，不再次连接 C。
// 新连接的寿命来自设备根上下文。
// 调用者上下文只控制自己取得的逻辑引用。
// 两个引用的上行与事件队列分别创建。
// 上层取消会触发引用释放工作。
// 容量检查在创建引用之前完成。
// 初始化失败不会发布半个可用对象。
// 返回能力是物理服务实际回复的值。
func (h *SharedAudio) Open(ctx context.Context) (*Audio, error) {
	h.operation.Lock()
	defer h.operation.Unlock()
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	h.mu.Lock()
	if len(h.clients) >= 2 {
		h.mu.Unlock()
		return nil, errors.New("audio reference capacity reached")
	}
	base := h.base
	// 分发者随物理连接退出，不会为后来的引用重新启动。
	// 已失效 base 尚未被最后引用摘除时必须拒绝接入，否则新对象无人分发。
	// 本次失败不创建客户端条目或额外清理工作者，后续请求可正常重试。
	if base != nil && base.ctx.Err() != nil {
		h.mu.Unlock()
		return nil, errors.New("audio source cleanup in progress")
	}
	h.mu.Unlock()
	if base == nil {
		var err error
		base, err = h.open(h.root)
		if err != nil {
			return nil, err
		}
		h.mu.Lock()
		h.base = base
		h.generation = 0
		h.mu.Unlock()
		go h.distribute(base)
	}
	life, cancel := context.WithCancel(ctx)
	a := &Audio{hub: h, ctx: life, cancel: cancel, closed: make(chan struct{}), up: make(chan AudioFrame, 3), aac: make(chan AudioFrame, 16), events: make(chan AudioEvent, 8), caps: base.caps}
	h.mu.Lock()
	h.clients[a] = struct{}{}
	h.mu.Unlock()
	go func() { <-life.Done(); h.release(a) }()
	return a, nil
}

// audioDirection 固定三种内部方向，未知值不能误当成麦克风。
// record 只在本地 C IPC 使用，不新增平台消息类型。
func audioDirection(direction string) (int, error) {
	switch direction {
	case "mic":
		return 0, nil
	case "talk":
		return 1, nil
	case "record":
		return 2, nil
	}
	return 0, errors.New("unknown audio direction")
}

// set 修改本引用意图后求硬件并集，关闭观看不会撤销录像采音。
// 上层代际与物理代际分离，旧观看清理不能关闭新引用。
// 方向必须是本地协议允许的三种之一。
// 非法方向不会默认为麦克风操作。
// 逻辑引用必须仍登记在当前共享器中。
// 过期或回绕的代际不能重新开启硬件。
// 采音开启必须通过全局许可门禁。
// 本次只修改自己的活动意图。
// 物理目标取当前全部引用在该方向的并集。
// 网络等待期间分发线程仍可读取快速状态。
// 物理控制失败恢复该引用的旧活动值。
// 物理代际单独递增，不把观看序号当成设备序号。
// 真正成功之后才推进本引用的代际。
// 已关闭引用不能借迟到请求重新加入集合。
func (h *SharedAudio) set(ctx context.Context, a *Audio, direction string, enabled bool, generation uint64) error {
	index, err := audioDirection(direction)
	if err != nil {
		return err
	}
	h.operation.Lock()
	defer h.operation.Unlock()
	if err = ctx.Err(); err != nil {
		return err
	}
	h.mu.Lock()
	if _, ok := h.clients[a]; !ok {
		h.mu.Unlock()
		return errors.New("audio reference closed")
	}
	if enabled && index != 1 && !h.microphoneAllowed {
		h.mu.Unlock()
		return errors.New("microphone permission is disabled")
	}
	gate := &a.mic
	if index == 1 {
		gate = &a.talk
	} else if index == 2 {
		gate = &a.record
	}
	if generation < uint64(gate.Load()) || generation > uint64(^uint32(0)) || (enabled && generation == 0) {
		h.mu.Unlock()
		return errors.New("stale audio reference generation")
	}
	if index == 2 && h.base != nil && !h.base.caps.Recording {
		h.mu.Unlock()
		if enabled {
			return &AudioError{Code: -38}
		}
		return nil
	}
	base := h.base
	if base == nil {
		h.mu.Unlock()
		return errors.New("audio source unavailable")
	}
	previous := a.active[index]
	a.active[index] = enabled
	desired := false
	for client := range h.clients {
		desired = desired || client.active[index]
	}
	// 与活动引用一同公布物理代际，避免开启与旧 AAC 出队之间出现可见窗口。
	// 锁内只更新原子门禁；可能阻塞的 IPC 请求在释放分发锁后执行。
	h.generation++
	base.Invalidate(direction, h.generation)
	h.mu.Unlock()
	if err = base.Set(ctx, direction, desired, h.generation); err != nil {
		h.mu.Lock()
		a.active[index] = previous
		h.mu.Unlock()
		return err
	}
	a.Invalidate(direction, generation)
	return nil
}

// send 只转交本引用仍授权的下行，重贴当前物理代际。
// 不改变时间和 Opus 包，实际发送队列由物理客户端限制。
func (h *SharedAudio) send(a *Audio, frame AudioFrame) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	if !a.active[1] || frame.Generation != uint64(a.talk.Load()) || h.base == nil {
		return errors.New("stale audio playback reference")
	}
	frame.Generation = uint64(h.base.talk.Load())
	return h.base.SendOpus(frame)
}

// distribute 是物理连接唯一消费者，复制头部并保留只读编码包。
// 数据队列溢出丢旧帧，事件溢出撤销该引用，不无限等待网络。
// 此工作者是原始 Audio 队列的唯一读取者。
// 任何物理队列关闭都会触发当前连接故障收口。
// 每个事件按对应方向过滤活动引用。
// 事件代际映射回各引用自己的当前代际。
// 映射不修改事件携带的真实错误或播放事实。
// 帧的编码载荷只读共享，不复制可变 SDK 指针。
// 每个逻辑队列的入队都必须非阻塞。
// 拥塞时只丢本逻辑消费者的旧帧。
// 另一个消费者继续接收自己的音频。
// 队列关闭与分发共享 mu，避免发送到已关闭通道。
// 根取消关闭物理连接，使实际 C 采播退出。
// 退出不生成声学成功或恢复旧播放意图。
func (h *SharedAudio) distribute(base *Audio) {
	for {
		var frame AudioFrame
		var event AudioEvent
		kind := 0
		select {
		case value, ok := <-base.Frames():
			if !ok {
				h.fail(base)
				return
			}
			frame = value
		case value, ok := <-base.AACFrames():
			if !ok {
				h.fail(base)
				return
			}
			frame = value
			kind = 2
		case value, ok := <-base.Events():
			if !ok {
				h.fail(base)
				return
			}
			event = value
			kind = 3
		case <-h.root.Done():
			// 此时快速锁已经释放，等待物理读写工作者不会阻塞旧队列摘除。
			// operation 仍阻止新 Open 插入，旧连接清理完成才能建立下一代。
			// 只有当前最后引用能走这里，观看退出不能关闭仍被录像持有的 base。
			base.Close()
			h.fail(base)
			return
		}
		h.mu.Lock()
		for client := range h.clients {
			if kind == 3 {
				index, err := audioDirection(event.Direction)
				if err != nil || !client.active[index] {
					continue
				}
				// 先核对物理录音代际，再映射给逻辑引用，旧采集错误不能中止新录像。
				if index == 2 && event.Generation != uint64(base.record.Load()) {
					continue
				}
				copied := event
				if index == 0 {
					copied.Generation = uint64(client.mic.Load())
				} else if index == 1 {
					copied.Generation = uint64(client.talk.Load())
				} else {
					copied.Generation = uint64(client.record.Load())
				}
				select {
				case client.events <- copied:
				default:
					client.cancel()
				}
				continue
			}
			// 帧在物理队列中等待期间可能已换代，和故障事件一样须在分发时再核对。
			if !client.active[kind] || (kind == 2 && frame.Generation != uint64(base.record.Load())) {
				continue
			}
			queue := client.up
			copied := frame
			copied.Generation = uint64(client.mic.Load())
			if kind == 2 {
				queue = client.aac
				copied.Generation = uint64(client.record.Load())
			}
			select {
			case queue <- copied:
			default:
				select {
				case <-queue:
				default:
				}
				select {
				case queue <- copied:
				default:
				}
			}
		}
		h.mu.Unlock()
	}
}

// fail 只撤销属于故障物理连接的引用。
// 在旧引用释放完成前禁止把新连接混进同一引用集合。
func (h *SharedAudio) fail(base *Audio) {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.base != base {
		return
	}
	for client := range h.clients {
		client.cancel()
	}
}

// release 先撤销本引用的方向，再在锁内摘除队列并关闭。
// 最后引用负责等待物理工作者退出，不能留下继续采音的孤立连接。
// 释放操作可以在观看取消和设备退出时发生。
// 先为本引用撤销三个方向，再摘除其队列。
// 停止代际必须大于本引用现有门禁值。
// 迟到旧清理不能停止后来的引用。
// 摘除和通道关闭在同一把快速锁内完成。
// 最后引用才负责关闭物理 Audio。
// 关闭物理连接要等待原始收发工作者退出。
// 完成信号最后发布，调用者据此判断释放完成。
// 不以提前取消代替真实资源回收。
func (h *SharedAudio) release(a *Audio) {
	for _, direction := range []string{"mic", "talk", "record"} {
		ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		generation := uint64(a.mic.Load())
		if value := uint64(a.talk.Load()); value > generation {
			generation = value
		}
		if value := uint64(a.record.Load()); value > generation {
			generation = value
		}
		// 清理使用比本引用所有方向都新的代际，兼容上层已经做过快速失效。
		// 方向停止错误不会阻止尝试剩余方向，最后引用仍会关闭物理连接。
		// 关闭连接使服务端进入真实驱动清理，而不是保留一个无主采音者。
		_ = h.set(ctx, a, direction, false, generation+1)
		cancel()
	}
	h.operation.Lock()
	h.mu.Lock()
	delete(h.clients, a)
	close(a.up)
	close(a.aac)
	close(a.events)
	base := h.base
	last := len(h.clients) == 0
	if last {
		h.base = nil
	}
	h.mu.Unlock()
	if last && base != nil {
		base.Close()
	}
	h.operation.Unlock()
	close(a.closed)
}

// SetMicrophoneAllowed 关闭时先撤销全部软件采音门禁，再等待 C 停止 AI。
// 重新许可不恢复临时听音；持久录像意图由录像协调器重新应用。
// 新许可先记录为设备级门禁。
// 关闭时立即禁止所有逻辑采音队列继续交付。
// 两个采集方向分别向 C 发停止。
// 即使其中一个失败也继续尝试另一个方向。
// 错误合并返回，不能用后一个成功覆盖前一个失败。
// 合法对讲下行没有被这个总开关撤销。
// 开启总许可仅允许后续新的采音请求。
// 旧临时听音和旧播放目标不会在这里恢复。
// 该操作也不更改用户持久录像音频偏好。
func (h *SharedAudio) SetMicrophoneAllowed(ctx context.Context, allowed bool) error {
	h.operation.Lock()
	defer h.operation.Unlock()
	h.mu.Lock()
	// 软件门禁先于任何外部等待发布，驱动慢响应不能继续交付新采音。
	// 接纳重新许可只扩大后续请求的可行性，不自动恢复旧临时 listen。
	// AAC 录音意图的重建由持久录像策略执行，不能在此擅自替用户开启。
	h.microphoneAllowed = allowed
	base := h.base
	if !allowed {
		for client := range h.clients {
			client.active[0] = false
			client.active[2] = false
		}
	}
	h.mu.Unlock()
	if allowed || base == nil {
		return nil
	}
	var result error
	for _, direction := range []string{"mic", "record"} {
		if direction == "record" && !base.caps.Recording {
			continue
		}
		h.generation++
		base.Invalidate(direction, h.generation)
		result = errors.Join(result, base.Set(ctx, direction, false, h.generation))
	}
	return result
}
