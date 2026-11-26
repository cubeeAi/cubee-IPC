// 控制器只拥有当前观看的有界状态，不持有平台 Token 或持久命令日志。
// 两个方向各有一个可取消工作者，新停止先使门禁失效，再等待实际清理。
package audio

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"sync"
	"time"
)

// Executor 将真实采播与 RTC 隔离；两个方向可同时运行。
// Invalidate 只关软件门禁和取消旧工作，必须快速返回且不回调控制器。
// Apply 返回成功必须代表实际路径已准备/停止，不能只表示排队成功。
type Executor interface {
	Capabilities() Capabilities
	Invalidate(direction string, generation uint64)
	Apply(context.Context, string, bool, string, string, uint64) error
}

// Options 定义会话身份与有界输出入口，Send 只投递队列，不执行网络 I/O。
// Now 仅用于时钟测试，默认使用已校时的系统墙钟。
// DeviceID 与 SessionID 由受信任建会结果提供。
// Executor 的能力是实现事实，不能从 Token 内容猜测。
// Send 接收独立字节副本，不能借用后再修改。
// Send 返回 false 表示控制输出已经无法可靠排队。
// 调用者必须持续消费队列并约束 SDK 发送时间。
// Now 与媒体采集的单调时钟完全独立。
type Options struct {
	DeviceID, SessionID string
	MicrophoneEnabled   bool
	Executor            Executor
	Send                func(string, []byte) bool
	Now                 func() time.Time
}

// savedReply 的内容是已经发送过的原 ACK，重发不重新分配序号。
// pending 保护正在准备的记录；完成记录至少保留六十秒，满载明确拒绝。
// 一条记录同时保护请求内容和最近业务阶段。
// ACCEPTED 可以被同请求的最终 ACK 替换。
// 缓存重放不重新调度硬件。
// 记录淘汰不能抹掉发送方序号水位。
type savedReply struct {
	request Request
	packet  []byte
	created time.Time
	pending bool
}

// action 表示一个方向的目标与取消身份，同目标请求共享实际工作。
// done 同时供持久全局开关等待，关闭前已完成实际执行器调用。
// 请求一旦入队，目标值与代际不再变化。
// requests 只在控制器锁内追加或遍历。
// 取消身份与请求 ID 分离，重试不创建新动作。
// once 将队列替换和执行完成收敛为一次通知。
// cleanupOnly 保留故障态，清理成功不伪造正常恢复。
type action struct {
	ctx         context.Context
	cancel      context.CancelFunc
	generation  uint64
	enabled     bool
	sender, sid string
	requests    []*Request
	done        chan struct{}
	result      error
	once        sync.Once
	cleanupOnly bool
}

// direction 保存最新代际和单槽替换队列，队列不按点击次数累积。
// 所有字段由 Controller.mu 保护，工作者仅借用 action 的不可变字段。
// mic 与 talk 各自维护独立代际。
// played 记录先于准备完成的首写事实。
// owner 绑定当前发话的真实参与者身份。
// current 是最新目标，不一定已经开始执行。
// queue 只有一槽，旧目标可以被替换。
type direction struct {
	played     uint64
	owner      string
	name       string
	generation uint64
	current    *action
	queue      chan *action
}

// Controller 的 mutex 覆盖状态、序号、幂等表及工作目标。
// 队列输出在锁内保持序号顺序；执行器的耗时部分始终在锁外运行。
// 状态、缓存和设备输出序号共享同一互斥锁。
// 执行器不得从 Invalidate 同步回调本控制器。
// 耗时 Apply 始终离开控制器锁。
// viewers 同时保存可信身份和序号最高水位。
// usedSIDs 只在这一次观看中存在。
// 进程退出不恢复已经结束观看的音频意图。
type Controller struct {
	mu        sync.Mutex
	options   Options
	ctx       context.Context
	cancel    context.CancelFunc
	workers   sync.WaitGroup
	stopped   chan struct{}
	closed    bool
	state     State
	caps      Capabilities
	sequence  uint64
	cache     map[string]*savedReply
	viewers   map[string]uint64
	usedSIDs  map[string]bool
	mic, talk direction
}

// New 启动固定两个工作者；新观看只发现能力，不自动采集或订阅。
// 不完整配置直接失败，不能创建只能返回假成功的控制器。
// New 不启动任何真实采集或播放。
// 两个方向的工作者在创建时固定数量。
// 缺少发送入口直接拒绝创建。
// 全局许可只决定 mic 初态，不影响 talk 初态。
// 占位后端分别呈现 unsupported。
// 等待组的唯一监督者关闭 stopped。
func New(parent context.Context, options Options) (*Controller, error) {
	if options.DeviceID == "" || options.SessionID == "" || options.Executor == nil || options.Send == nil {
		return nil, errors.New("audio controller configuration incomplete")
	}
	if options.Now == nil {
		options.Now = time.Now
	}
	ctx, cancel := context.WithCancel(parent)
	c := &Controller{options: options, ctx: ctx, cancel: cancel, cache: make(map[string]*savedReply), viewers: make(map[string]uint64), usedSIDs: make(map[string]bool), stopped: make(chan struct{})}
	c.caps = options.Executor.Capabilities()
	c.state = State{MicrophoneEnabled: options.MicrophoneEnabled, MicState: "idle", TalkState: "idle"}
	if !c.caps.Listen {
		c.state.MicState = "unsupported"
	} else if !options.MicrophoneEnabled {
		c.state.MicState = "disabled"
	}
	if !c.caps.Talk {
		c.state.TalkState = "unsupported"
	}
	c.mic = direction{name: "mic", queue: make(chan *action, 1)}
	c.talk = direction{name: "talk", queue: make(chan *action, 1)}
	// 固定工作者替代每请求一个 goroutine，快速开关不放大内存占用。
	for _, d := range []*direction{&c.mic, &c.talk} {
		c.workers.Add(1)
		go c.worker(d)
	}
	go func() { c.workers.Wait(); close(c.stopped) }()
	return c, nil
}

// key 把真实发送者也纳入去重范围，避免不同参与者借同 ID 获取原结果。
// key 不使用客户端自报 source 作为身份。
// 只有经过 SDK 来源核验的 Sender 进入这里。
func key(r *Request) string { return r.Sender + "\x00" + r.ID }

// nextLocked 分配设备 ACK/状态共同的序号，不为缓存重发分配新身份。
// 超出协议安全整数范围时结束控制器，不能回绕成旧消息。
// nextLocked 的调用者必须持有 mu。
// 设备事实与 ACK 都消耗同一序号空间。
// 重发使用已保存字节，不经过本函数。
// 随机 ACK ID 不承担请求关联，ackOf 才关联原请求。
// 编码后再次检查完整 UTF-8 字节预算。
// 失败不向日志回显整个报文。
func (c *Controller) nextLocked(kind, ackOf string, payload any) ([]byte, error) {
	if c.sequence >= MaxSequence {
		return nil, errors.New("audio sequence exhausted")
	}
	c.sequence++
	id := ""
	if kind == "ack" {
		var seed [12]byte
		if _, err := rand.Read(seed[:]); err != nil {
			return nil, err
		}
		id = "ack-" + hex.EncodeToString(seed[:])
	}
	packet, err := json.Marshal(ControlResponse{1, Topic, kind, id, ackOf, c.options.SessionID, c.options.DeviceID, "device", "viewer", c.sequence, float64(c.options.Now().UnixNano()) / 1e9, payload})
	if err != nil || len(packet) > MaxPacket {
		return nil, errors.New("audio response exceeds protocol budget")
	}
	return packet, nil
}

// sendLocked 只调用有界入队函数；队列故障关闭控制而非丢掉清理责任。
// 门禁立即失效，工作者随后在独立清理预算内关闭真实方向。
// sendLocked 将报文所有权转为独立副本。
// 队列故障先撤销两个软件门禁。
// 取消根任务会使两个方向进入独立清理。
// 这里不阻塞等待网络确认。
// MQTT PUBACK 与这里的会话控制无关。
func (c *Controller) sendLocked(to string, packet []byte) {
	if len(packet) == 0 || !c.options.Send(to, append([]byte(nil), packet...)) {
		c.cancel()
		c.options.Executor.Invalidate("mic", c.mic.generation+1)
		c.options.Executor.Invalidate("talk", c.talk.generation+1)
	}
}

// ackLocked 保存与发送同一份完整 ACK，重复请求不重做副作用。
// capabilities 只在成功的 state.get 中出现，state 始终来自事实快照。
func (c *Controller) ackLocked(r *Request, code string, ok, final bool) {
	payload := ackPayload{OK: ok, Code: code, State: c.state}
	if r.Kind == "audio.state.get" && ok {
		payload.Capabilities = &c.caps
	}
	packet, err := c.nextLocked("ack", r.ID, payload)
	if err != nil {
		c.cancel()
		return
	}
	if cached := c.cache[key(r)]; cached != nil {
		cached.packet = packet
		cached.pending = !final
	}
	c.sendLocked(r.Sender, packet)
}

// stateLocked 在实际事实改变时定向通知已校验的本房间 viewer。
// 不带请求 ID、ackOf、expiresAt，也不按每帧或空闲定时发送。
func (c *Controller) stateLocked() {
	packet, err := c.nextLocked("audio.state", "", struct {
		State State `json:"state"`
	}{c.state})
	if err != nil {
		c.cancel()
		return
	}
	for viewer := range c.viewers {
		c.sendLocked(viewer, packet)
	}
}

// State 返回一致性快照，调用者不能改写控制器内部状态。
func (c *Controller) State() State { c.mu.Lock(); defer c.mu.Unlock(); return c.state }

// Close 撤销所有软件门禁并等待固定工作者清理，不关闭视频或父会话。
// 清理预算由调用者提供，不能因原观看上下文取消就跳过回收。
// Close 允许多个清理调用等待同一终态。
// closed 阻止后续请求与迟到事实提交。
// 取消原任务不等于真实资源已经释放。
// stopped 只由等待组完成后关闭。
// 调用者超时只表示尚未确认清理。
func (c *Controller) Close(ctx context.Context) error {
	c.mu.Lock()
	if !c.closed {
		c.closed = true
		c.cancel()
		for _, d := range []*direction{&c.mic, &c.talk} {
			d.generation++
			c.options.Executor.Invalidate(d.name, d.generation)
			if d.current != nil {
				d.current.cancel()
			}
		}
	}
	c.mu.Unlock()
	select {
	case <-c.stopped:
		return nil
	case <-ctx.Done():
		return ctx.Err()
	}
}
