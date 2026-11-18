// 音频 IPC 客户端只管理私有 socket；硬件仍由同一个 C 媒体服务拥有。
// 接收、下行写入各一个固定工作者，队列溢出优先保留实时性而非积累延迟。
package media

import (
	"context"
	"encoding/binary"
	"errors"

	"net"
	"sync"
	"sync/atomic"
	"time"
)

// AudioCapabilities 来自实际 C 执行器的能力位，不能用配置冒充硬件实现。
// 当前标准编解码支持双向；AEC 始终由独立实现状态决定。
type AudioCapabilities struct{ Listen, Talk, FullDuplex, Recording bool }

// AudioEvent 是驱动事实，Generation 防止晚到事件影响新的请求。
// Playing 只代表有效 PCM 写入 AO，不代表用户已听到声音。
type AudioEvent struct {
	// Direction 是本地 mic/talk/record 之一，不是平台服务名称。
	// 采集和播放错误分别路由，禁止用一种方向的事件结束另一种方向。
	Direction string
	// Generation 标记原生产代际，映射到逻辑引用后仍须与当前请求匹配。
	// 它不代表 Unix 时间或 MQTT reqId，不能在重连时推导业务身份。
	Generation uint64
	// Playing 只在驱动首次成功提交 PCM 后成立。
	// 这个事实不能证明扬声器可听、音量合适或声学回声消除有效。
	Playing bool
	// Code 保留本地执行器数值错误，零值也不能替代会话授权。
	// 错误事件不附带 PCM、编码包、房间 Token 或鉴权原文。
	Code int32
}

// AudioFrame 中 Payload 是完整标准 Opus 或 ADTS AAC，代际标签已被剥除。
type AudioFrame struct {
	Frame
	Generation uint64
}

// audioReply 是一个控制命令的有界等待结果。
type audioReply struct {
	// generation 来自回复体，必须匹配原命令后才唤醒调用者。
	// 三十二位耗尽时拒绝复用，不能将回绕零值当作新代际。
	generation uint32
	// op 对应查询、听音、对讲或录像采音，未知操作必须拒绝。
	// 编号属于私有音频端点，不沿用设备属性控制端点的编号含义。
	op byte
	// enabled 表达执行器完成后的实际目标，不是发送请求的成功标记。
	// 只有 code 为零时才要求与原命令目标相同。
	enabled bool
	// caps 是执行器真实声明的位集合，旧执行器不会被补造录音能力。
	// AEC 没有在这组位中承诺，必须继续保持独立实现状态。
	caps byte
	// code 按小端位模式还原为有符号错误码。
	// 返回非零时命令不能被当作准备成功继续发布媒体。
	code int32
}

// Audio 拥有唯一连接；控制先于排队下行写入，停止立即撤销旧代际门禁。
// pending 与请求编号受 mu 保护，实际写入由 write 串行化。
// 物理连接归共享器，逻辑引用分别归观看或录像。
// 每方向的代际使用原子变量。
// 控制请求最多四个在途。
// 控制编号不允许回绕复用。
// up 最多持有三个完整包。
// down 最多持有四个完整包。
// 事件队列满时终止音频连接。
// 固定工作者数不随音频包增长。
// 关闭完成由唯一监督者发布。
type Audio struct {
	// hub 非空时该对象只是独立逻辑引用，不拥有第二条硬件连接。
	hub *SharedAudio
	// aac 是独立录音输出队列，不能与实时 Opus 竞争同一个消费游标。
	// 固定十六包的容量约束积压；溢出后的时间断裂交录像器显式识别。
	aac chan AudioFrame
	// record 是快速软件代际门禁，停止时先使旧 AAC 失效。
	// 它与麦克风总许可不同；总许可由设备共享器求交集。
	record atomic.Uint32
	// active 只由 SharedAudio.mu 保护，记录该逻辑引用的方向意图。
	// 物理 Audio 不使用这些标志；不能跨锁把它当作驱动已执行事实。
	active [3]bool

	// conn 仅物理 Audio 持有，逻辑引用不能关闭共享连接。
	// 取消监督者关闭描述符以打断 ReadFull；最终结束仍等待 workers。
	conn net.Conn
	// ctx 结束表示该 Audio 生命周期终止，不能用某条控制命令的预算替代。
	// 逻辑对象使用消费者寿命，物理对象使用设备根寿命。
	ctx context.Context
	// cancel 可由错误、总退出或消费者关闭触发。
	// 它只撤销未来动作，closed 才确认本对象已经归还工作者资源。
	cancel context.CancelFunc
	// write 串行化完整字节帧，防止控制和下行媒体相互穿插。
	// 锁内再次检查门禁，排队旧包不能在停止后重新写入。
	write sync.Mutex
	// mu 保护等待表和命令编号，与实际 socket 写锁职责不同。
	// 不在此锁内等待执行器回复，读取者需要它分派快速响应。
	mu sync.Mutex
	// next 在登记前递增；每条物理连接只使用一次请求编号。
	// 取消时移除等待槽，迟到回复不能落入下一命令。
	next uint32
	// pending 最多四项，每项单槽只接一个匹配回复。
	// 重复回复不阻塞接收循环，也不创建新的等待任务。
	pending map[uint32]chan audioReply
	// mic 与 talk 分开门禁，关闭采音不连带撤销已授权的扬声器下行。
	// 共享器还会给每次逻辑调用映射一个独立物理代际。
	mic, talk atomic.Uint32
	// up 是标准 Opus 的三包实时队列，持续录像使用另一个 AAC 队列。
	// 载荷在分发后只读共享，各消费者只改变自己的队列头部。
	up chan AudioFrame
	// down 至多四包，生产者不能无限等待网络或 AO。
	// 拥塞优先舍弃旧包；实际写入前重新核对对讲代际。
	down chan AudioFrame
	// events 保存有限驱动事实，满时结束连接而非丢掉关键错误。
	// 它不是每个音频包的确认队列，不能用于统计声学播放完成。
	events chan AudioEvent
	// caps 在连接能力查询成功后固定，后续通过值副本读取。
	// 运行中设备错误仍由 Set 或 Events 反映，声明能力不等于当前就绪。
	caps AudioCapabilities
	// workers 覆盖物理读写与取消监督，避免调用 Close 后仍有 socket 使用者。
	// 逻辑对象不拥有这些物理任务，其关闭由共享器单独确认。
	workers sync.WaitGroup
	// closed 只关闭一次，所有等待者据此观察已经结束的清理。
	// 它和 ctx.Done 的含义不同，后者允许先发布退出意图。
	closed chan struct{}
	// once 收口重复 Close 调用，不重复关闭逻辑队列或等待组。
	// 同一引用可被上层取消和显式清理同时触发。
	once sync.Once
}

// OpenAudio 仅在视频服务已实际运行时连接同进程的音频端点。
// 新连接只查询能力，不自动启用采集或播放。
// OpenAudio 不创建第二个媒体进程。
// 视频未实际运行时不尝试音频连接。
// 后缀端点处于相同私有运行目录。
// C 服务仍负责独占实际 AI/AO。
// 连接错误不代表视频采集已经失败。
func (p *Process) OpenAudio(ctx context.Context) (*Audio, error) {
	if !p.Running() {
		return nil, errors.New("media process is not running")
	}
	return DialAudio(ctx, p.options.SocketPath+".audio")
}

// DialAudio 建立本地受限连接，失败时完整回收两个工作者。
// 父上下文覆盖观看寿命，能力查询使用独立的一秒准备预算。
// DialAudio 只允许本机 Unix 传输。
// 连接等待最多一秒。
// 能力查询另受一秒上限限制。
// 建立连接不等于采播已经就绪。
// 根取消通过关闭连接打断读取。
// 两个方向不会各建一套音频实例。
// 错误文字不回显完整原始报文。
// 半初始化失败也等待工作者退出。
func DialAudio(ctx context.Context, path string) (*Audio, error) {
	conn, err := (&net.Dialer{Timeout: time.Second}).DialContext(ctx, "unix", path)
	if err != nil {
		return nil, errors.New("audio endpoint unavailable")
	}
	root, cancel := context.WithCancel(ctx)
	a := &Audio{aac: make(chan AudioFrame, 16), conn: conn, ctx: root, cancel: cancel, pending: make(map[uint32]chan audioReply), up: make(chan AudioFrame, 3), down: make(chan AudioFrame, 4), events: make(chan AudioEvent, 16), closed: make(chan struct{})}
	a.workers.Add(2)
	go a.read()
	go a.writer()
	// 取消时关闭连接使 ReadFull 退出；监督任务本身也属于等待组。
	a.workers.Add(1)
	go func() { defer a.workers.Done(); <-root.Done(); _ = conn.Close() }()
	go func() { a.workers.Wait(); close(a.closed) }()
	query, stop := context.WithTimeout(root, time.Second)
	defer stop()
	reply, err := a.command(query, 0, false, 0)
	if err != nil {
		a.Close()
		return nil, err
	}
	a.caps = AudioCapabilities{reply.caps&1 != 0, reply.caps&2 != 0, reply.caps&4 != 0, reply.caps&8 != 0}
	return a, nil
}

// Capabilities 返回只读能力快照，查询本身没有硬件副作用。
// Capabilities 由查询回复的能力位产生。
// 返回的是值副本。
// 本层不推断 AEC。
// 当前驱动是否可打开由后续 Set 确认。
func (a *Audio) Capabilities() AudioCapabilities { return a.caps }

// Frames 返回三帧上限的实时上行，接收者还须核对代际。
// Frames 中每包都有原生产代际。
// 溢出时优先丢掉旧时间片。
// 消费者不能改写同一载荷后继续共享。
// 关闭与上游退出会结束该通道。
func (a *Audio) Frames() <-chan AudioFrame { return a.up }

// Events 返回有界故障与首写事实，消费方不能阻塞驱动回调。
// Events 不按每一帧产生通知。
// 只有首次 AO 写入与明确故障进入队列。
// 事件仍要由会话层匹配当前代际。
// 它不表示声学回声消除通过。
func (a *Audio) Events() <-chan AudioEvent { return a.events }

// Done 在连接失效或观看取消后关闭，消费者不得继续使用旧连接。
// Done 只描述音频 IPC 的寿命。
// 视频流有独立错误通道。
// 关闭信号不能被当成某次控制成功。
func (a *Audio) Done() <-chan struct{} { return a.ctx.Done() }

// Invalidate 是快速软件门禁，不等待 socket 或硬件。
// 只有更大的代际能替换当前值，迟到清理不会反向开启旧帧。
// Invalidate 不执行外部调用。
// 新停止先让排队下行失效。
// 较小代际不能覆盖较大代际。
// 本地线格式使用三十二位代际。
// 耗尽时关闭连接，禁止自然回绕。
// 这与 RTC 请求的五十三位序号不同。
func (a *Audio) Invalidate(direction string, generation uint64) {
	if generation > uint64(^uint32(0)) {
		a.cancel()
		return
	}
	value := &a.mic
	if direction == "record" {
		value = &a.record
	}
	if direction == "talk" {
		value = &a.talk
	}
	for old := value.Load(); uint32(generation) > old; old = value.Load() {
		if value.CompareAndSwap(old, uint32(generation)) {
			break
		}
	}
}

// command 先登记请求再完整写帧，避免快速回复早于等待注册。
// 取消仅移除等待身份；调用方随后发停止，不能把超时当作已停止。
// command 的等待通道独立于媒体帧队列。
// 登记先于发送，防止快速回复丢失。
// 完成和取消都移除关联入口。
// 迟到回复不能唤醒下一请求。
// 控制类型与代际必须同时吻合。
// 错误返回不代表真实停止已确认。
// 能力查询不携带启用目标。
// 同一连接的请求编号始终递增。
func (a *Audio) command(ctx context.Context, op byte, enabled bool, generation uint64) (audioReply, error) {
	if generation > uint64(^uint32(0)) {
		return audioReply{}, errors.New("audio generation exhausted")
	}
	a.mu.Lock()
	if len(a.pending) >= 4 || a.next == ^uint32(0) {
		a.mu.Unlock()
		return audioReply{}, errors.New("audio control capacity exhausted")
	}
	a.next++
	id := a.next
	result := make(chan audioReply, 1)
	a.pending[id] = result
	a.mu.Unlock()
	defer func() { a.mu.Lock(); delete(a.pending, id); a.mu.Unlock() }()
	// 十二字节控制体全部显式编码。
	// 最后两字节保持零用于兼容检测。
	// 布尔值只能编码为零或一。
	// 这里没有任何房间 Token 或设备密钥。
	p := make([]byte, 12)
	binary.LittleEndian.PutUint32(p, id)
	binary.LittleEndian.PutUint32(p[4:], uint32(generation))
	p[8] = op
	if enabled {
		p[9] = 1
	}
	if err := a.writeFrame(ctx, Frame{Kind: AudioControl, Payload: p}); err != nil {
		return audioReply{}, err
	}
	select {
	case <-ctx.Done():
		return audioReply{}, ctx.Err()
	case <-a.ctx.Done():
		return audioReply{}, errors.New("audio connection closed")
	case reply := <-result:
		if reply.op != op || reply.generation != uint32(generation) || reply.code == 0 && reply.enabled != enabled {
			return reply, errors.New("audio reply mismatch")
		}
		if reply.code != 0 {
			return reply, &AudioError{Code: reply.code}
		}
		return reply, nil
	}
}

// Set 等待 C 确认实际采集/播放路径准备或释放，不只确认队列接纳。
// 调用前已由控制器使旧代际失效；两个方向可以同时等待。
// Set 只接受一个方向的实际目标。
// 返回前等待 C 的完成状态。
// 启用 mic 要等真实首个编码包。
// 启用 talk 要准备真实 AO。
// 两方向仍共用同一连接。
func (a *Audio) Set(ctx context.Context, direction string, enabled bool, generation uint64) error {
	if a.hub != nil {
		return a.hub.set(ctx, a, direction, enabled, generation)
	}

	op := byte(1)
	if direction == "talk" {
		op = 2
	}
	if direction == "record" {
		op = 3
	}
	_, err := a.command(ctx, op, enabled, generation)
	return err
}

// writeFrame 只在有限写入预算内持有串行锁，头与载荷共享截止时间。
// 半帧写失败终止整个音频连接，不能继续沿用已经损坏的流边界。
// writeFrame 的锁只串行化字节流。
// 它不持有上层控制器状态锁。
// 写截止取本地预算与调用者期限的较早值。
// 半写失败直接取消连接。
// 不能在损坏帧后继续发送新控制。
// 有限写入不保证对方已执行动作。
func (a *Audio) writeFrame(ctx context.Context, f Frame) error {
	a.write.Lock()
	defer a.write.Unlock()
	if err := ctx.Err(); err != nil {
		return err
	}
	if a.ctx.Err() != nil {
		return errors.New("audio connection closed")
	}
	until := time.Now().Add(100 * time.Millisecond)
	if deadline, ok := ctx.Deadline(); ok && deadline.Before(until) {
		until = deadline
	}
	if err := a.conn.SetWriteDeadline(until); err != nil {
		a.cancel()
		return err
	}
	if err := WriteFrame(a.conn, f); err != nil {
		a.cancel()
		return errors.New("audio IPC write failed")
	}
	return nil
}

// SendOpus 仅接纳本代际完整 Opus，下行容量四帧，满时丢旧帧。
// 无效帧明确失败，旧代际则安全丢弃，不能重新贴上新代际标签。
// SendOpus 只处理完整标准编码包。
// 先从 TOC 推导真实时长。
// 报头时长必须与标准包一致。
// 旧代际在入队前就被丢弃。
// 排队时只转交本调用持有的载荷。
// 生产者不能无限等待播放器。
func (a *Audio) SendOpus(frame AudioFrame) error {
	if a.hub != nil {
		return a.hub.send(a, frame)
	}

	duration, err := OpusDuration(frame.Payload)
	if err != nil || duration != frame.DurationUS {
		return errors.New("invalid Opus sample duration")
	}
	if frame.Generation != uint64(a.talk.Load()) || a.ctx.Err() != nil {
		return nil
	}
	select {
	case a.down <- frame:
		return nil
	default:
	}
	select {
	case <-a.down:
	default:
	}
	select {
	case a.down <- frame:
	default:
	}
	return nil
}

// writer 的二次核对在写锁内完成，停止后的排队帧不会送进 C。
// 唯一工作者避免网络抖动时按包创建 goroutine。
// writer 在写锁内再次核对门禁。
// 与控制消息共享完整帧写锁。
// 旧包不会重新贴新代际发送。
// 只有此工作者写入下行音频帧。
// 一次 socket 写入失败结束音频连接。
// 源队列限制最坏积压字节数。
func (a *Audio) writer() {
	defer a.workers.Done()
	for {
		select {
		case <-a.ctx.Done():
			return
		case f := <-a.down:
			a.write.Lock()
			if f.Generation == uint64(a.talk.Load()) && a.ctx.Err() == nil {
				p := make([]byte, 4+len(f.Payload))
				binary.LittleEndian.PutUint32(p, uint32(f.Generation))
				copy(p[4:], f.Payload)
				err := a.conn.SetWriteDeadline(time.Now().Add(100 * time.Millisecond))
				if err == nil {
					err = WriteFrame(a.conn, Frame{Kind: AudioDown, TimestampUS: f.TimestampUS, DurationUS: f.DurationUS, Payload: p})
				}
				if err != nil {
					a.cancel()
				}
			}
			a.write.Unlock()
		}
	}
}

// read 严格限制可选扩展的头和长度，事件溢出关闭连接触发统一回收。
// 上行拥塞丢最旧一帧，保持有限采集延迟；不会阻塞采集 SDK。
// read 是唯一读取者。
// 先核对头，再分配有限载荷。
// 状态回复不允许媒体尺寸或时间字段。
// 来源类型必须属于音频扩展。
// 控制回复不能占用实时上行队列。
// 上行必须为固定二十毫秒编码输出。
// 真实完整包由 OpusDuration 再验一次。
// 连接断开时结束上行与事件消费。
// 未匹配代际的采集包立即丢弃。
func (a *Audio) read() {
	defer a.workers.Done()
	defer a.cancel()
	defer close(a.up)
	defer close(a.aac)
	defer close(a.events)
	for {
		f, err := ReadFrame(a.conn, 65540)
		if err != nil {
			return
		}
		if f.Flags != 0 || f.Width != 0 || f.Height != 0 {
			return
		}
		switch f.Kind {
		// 控制完成和异步事件共享固定十六字节体，由 event 字段区分。
		// 命令回复使用非零 request，驱动事件必须使用零 request。
		// 不把未知能力位当作未来兼容成功，避免旧主控误接未实现方向。
		// 每个回复先核对完整体长，结构字段不能跨载荷边界读取。
		case AudioStatus:
			p := f.Payload
			if len(p) != 16 || f.DurationUS != 0 || f.TimestampUS != 0 || p[8] > 3 || p[9] > 1 || p[10]&^byte(15) != 0 || p[11] > 2 {
				return
			}
			reply := audioReply{binary.LittleEndian.Uint32(p[4:]), p[8], p[9] == 1, p[10], int32(binary.LittleEndian.Uint32(p[12:]))}
			id := binary.LittleEndian.Uint32(p)
			if p[11] == 0 {
				a.mu.Lock()
				waiting := a.pending[id]
				a.mu.Unlock()
				if waiting != nil {
					select {
					case waiting <- reply:
					default:
					}
				}
			} else {
				if id != 0 || p[8] == 0 {
					return
				}
				direction := "mic"
				if p[8] == 3 {
					direction = "record"
				}
				if p[8] == 2 {
					direction = "talk"
				}
				event := AudioEvent{direction, uint64(reply.generation), p[11] == 1, reply.code}
				select {
				case a.events <- event:
				default:
					return
				}
			}
		// AAC 仍沿用统一 CIPC 帧头，但仅允许出现在独立音频端点。
		// 四字节本地代际必须在 ADTS 验证前剥除，不能进入 MP4 或 COS。
		// 本层先做同步字与时长检查，完整采样参数由录像层再次验证。
		// 收到非本代际包时只丢弃，不能重新标成新许可下的真实采集。
		case AudioAAC:
			if len(f.Payload) < 12 || f.DurationUS != 64000 || f.TimestampUS == 0 {
				return
			}
			generation := binary.LittleEndian.Uint32(f.Payload)
			if generation != a.record.Load() {
				continue
			}
			f.Payload = f.Payload[4:]
			if len(f.Payload) < 8 || f.Payload[0] != 0xff || f.Payload[1]&0xf6 != 0xf0 {
				return
			}
			frame := AudioFrame{f, uint64(generation)}
			select {
			case a.aac <- frame:
			default:
				select {
				case <-a.aac:
				default:
				}
				select {
				case a.aac <- frame:
				default:
				}
			}
		case AudioUp:
			if len(f.Payload) < 5 || f.DurationUS != 20000 || f.TimestampUS == 0 {
				return
			}
			generation := binary.LittleEndian.Uint32(f.Payload)
			if generation != a.mic.Load() {
				continue
			}
			f.Payload = f.Payload[4:]
			duration, err := OpusDuration(f.Payload)
			if err != nil || duration != f.DurationUS {
				return
			}
			frame := AudioFrame{f, uint64(generation)}
			select {
			case a.up <- frame:
			default:
				select {
				case <-a.up:
				default:
				}
				select {
				case a.up <- frame:
				default:
				}
			}
		default:
			return
		}
	}
}

// Close 断开连接即要求 C 回收两个方向，等待本端任务完全退出。
// 幂等关闭不需要再次取得已取消的观看上下文。
// Close 主动撤销根上下文。
// 关闭 Unix 流促使 C 停止两个方向。
// 重复关闭等待同一个完成信号。
// 这里不会重启板卡或媒体进程。
func (a *Audio) Close() { a.once.Do(a.cancel); <-a.closed }

// AudioError 保留 C 的显式错误码，控制层据此区分占用与实际媒体故障。
// Error 只输出数值，不携带驱动报文或原始音频。
// AudioError 只跨进程携带错误数值。
// 它不是平台正式业务码。
// RTC 层负责把占用映射为 BUSY。
type AudioError struct{ Code int32 }

// Error 不输出错误载荷内容。
// 调用方通过类型读取受限数值。
// 业务 ACK 不直接沿用底层 errno。
// 原始设备认证信息不在此类型内。
func (e *AudioError) Error() string { return "audio executor failed" }

// AACFrames 提供完整标准 ADTS 包；本地标签已剥除。
// 接收者须独立解析配置及样本数，不能把私有头写进 MP4。
func (a *Audio) AACFrames() <-chan AudioFrame { return a.aac }
