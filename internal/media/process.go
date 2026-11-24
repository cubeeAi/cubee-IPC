// 媒体进程管理器独占 C 采集子进程与 Unix 连接。
// ownership 串行化引用变更，operation 串行化进程操作，mu 保护两路订阅。
// 网络消费者变慢时丢弃延迟并等待新 IDR，不阻塞采集到无限时长。
package media

import (
	"context"
	"errors"
	"io"
	"log/slog"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"sync"
	"syscall"
	"time"
)

// ProcessOptions 指定真实媒体执行器、板级配置和本地 socket。
// 路径必须为绝对路径；Diagnostics 只接收子进程诊断输出。
type ProcessOptions struct {
	Executable, BoardConfig, SocketPath string
	Diagnostics                         io.Writer
	// Prepare 在首个可恢复帧已核验、任何消费者订阅之前恢复设备设置。
	// 调用时持启动锁；只能执行有界控制 RPC，不能递归启停或获取引用。
	Prepare func(context.Context) error
}

// Process 管理唯一采集子进程以及完整帧的接收和控制写入。
// Start 以可恢复关键帧作为就绪边界，而非进程创建成功。
// 直播和录像各有一帧队列，分别在溢出后等待新 IDR。
type Process struct {
	// root 约束子进程整个生命周期，不能使用临时准备上下文替代。
	root    context.Context
	options ProcessOptions
	// operation 覆盖启动与停止全流程，避免两次资源操作交错。
	operation sync.Mutex
	// ownership 只保护引用增删与强制停机，不参与实时帧分发。
	ownership sync.Mutex
	// owners 每个固定角色至多一个引用，旧引用通过对象身份隔离。
	owners map[Consumer]*Lease
	// mu 保护子进程、连接、运行标记及两路独立订阅。
	mu sync.Mutex
	// command 即使已退出也需由停止路径回收状态。
	command    *exec.Cmd
	cancel     context.CancelFunc
	connection net.Conn
	// done 在子进程 Wait 完成且连接已摘除后关闭。
	done      chan struct{}
	waitError error
	// active 仅在收到通过验证的首个 IDR 后置真。
	active bool
	// stopping 区分预期停止与应向上报告的采集失败。
	stopping bool
	format   VideoFormat
	// subscribers 仅保存 Viewer 和 Recorder，分别有独立恢复状态。
	// 每路队列均有独立上限，单帧最多 512 KiB，消费者只读共享字节。
	subscribers map[Consumer]*frameSubscriber
	// idr 单槽合并关键帧请求，防止 SDK 回调堆积控制消息。
	idr chan struct{}
	// failures 单槽报告故障，消费者还须同时监听上下文退出。
	failures chan error
}

// NewProcess 校验本地资源路径并创建有界控制通道。
// 本函数不启动硬件，实际资源在 Start 中获取。
// socket 路径长度保守限制为 100 字节，避免超出 Unix 地址布局。
func NewProcess(root context.Context, options ProcessOptions) (*Process, error) {
	if !filepath.IsAbs(options.Executable) || !filepath.IsAbs(options.BoardConfig) || !filepath.IsAbs(options.SocketPath) || len(options.SocketPath) > 100 {
		return nil, errors.New("media executable, board configuration and bounded Unix path must be absolute")
	}
	// 仅创建固定容量通道，不提前分配媒体帧。
	// 硬件生命周期仍由显式 Start 控制。
	return &Process{root: root, options: options, idr: make(chan struct{}, 1), failures: make(chan error, 1)}, nil
}

// Running 在状态锁内读取是否已收到可用关键帧。
// 返回 true 不保证后续不会发生子进程或流故障。
func (p *Process) Running() bool { p.mu.Lock(); defer p.mu.Unlock(); return p.active }

// VideoFormat 保存首个有效 IDR 的尺寸和从 SPS 解析的 H.264 profile-level-id。
type VideoFormat struct {
	Width, Height uint16
	Profile       string
}

// VideoFormat 在状态锁内返回当前采集格式。新一代收到有效 IDR 前为空。
func (p *Process) VideoFormat() VideoFormat {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.format
}

// Profile 返回当前采集的 SPS profile-level-id，供原有调用者使用。
func (p *Process) Profile() string { return p.VideoFormat().Profile }

// Errors 返回非阻塞故障通知通道。
// 通道不承诺每次错误都单独排队，使用者应结合 Running 判断当前状态。
func (p *Process) Errors() <-chan error { return p.failures }

// RequestKeyframe 只提交合并后的 IDR 请求，不执行硬件调用。
// 单槽已满时忽略重复请求，适合 SDK 的短时回调。
func (p *Process) RequestKeyframe() {
	select {
	case p.idr <- struct{}{}:
	default:
	}
}

// Start 串行获取真实采集进程并等待完整的可恢复关键帧。
// 已运行时幂等返回；旧进程状态存在时先完成有界停止。
// 子进程只继承最小环境，不接收平台密钥或 Token。
// 连接、控制和读帧各自有退出信号，启动等待最多十二秒。
func (p *Process) Start(ctx context.Context) error {
	// 操作锁在整个启动期间持有。
	// 其他启动或停止只能等待本次收口。
	p.operation.Lock()
	defer p.operation.Unlock()
	// 已就绪启动为幂等操作。
	// 不会为重复请求再创建一个子进程。
	if p.Running() {
		return nil
	}
	// 开始新一次采集前排空旧故障，避免上一轮通知被误认为当前失败。
	// 本轮仍在旧进程残留时先调用 stopLocked 完成资源回收。
drainFailures:
	for {
		select {
		// 仅排空已有通知，不等待未来故障。
		// 新一轮开始后仍会报告新的采集失败。
		case <-p.failures:
		default:
			break drainFailures
		}
	}
	p.mu.Lock()
	// 进程即使已退出也可能留下待回收句柄。
	// 不能只按 active 判断是否需要清理。
	hasChild := p.command != nil
	p.mu.Unlock()
	// 旧资源先按独立预算停止。
	// 失败则不尝试覆盖其所有权。
	if hasChild {
		stopCtx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		err := p.stopLocked(stopCtx)
		cancel()
		if err != nil {
			return err
		}
	}
	// socket 父目录使用私有权限。
	// 该步骤不清除目录中的其他内容。
	if err := os.MkdirAll(filepath.Dir(p.options.SocketPath), 0700); err != nil {
		return errors.New("cannot create media socket directory")
	}
	// 不自动删除已有 socket 路径，防止覆盖其他实例或误删普通文件。
	if _, err := os.Lstat(p.options.SocketPath); err == nil || !errors.Is(err, os.ErrNotExist) {
		return errors.New("media socket path already exists or cannot be inspected")
	}
	// 子进程寿命跟随根上下文。
	// 准备超时单独处理，不误作持续采集寿命。
	life, cancel := context.WithCancel(p.root)
	command := exec.CommandContext(life, p.options.Executable, p.options.BoardConfig, p.options.SocketPath)
	// Camera never receives platform secrets. All MPP dependencies are linked.
	command.Env = []string{"PATH=/sbin:/bin:/usr/sbin:/usr/bin", "LANG=C"}
	// 子进程诊断交给指定输出。
	// 音视频内容通过帧通道，不写 stdout。
	command.Stdout = p.options.Diagnostics
	command.Stderr = p.options.Diagnostics
	// 建立独立进程组，父进程消失时请求 SIGTERM。
	// 正常取消优先允许 SDK 自行清理。
	command.SysProcAttr = &syscall.SysProcAttr{Setpgid: true, Pdeathsig: syscall.SIGTERM}
	command.Cancel = func() error { return command.Process.Signal(syscall.SIGTERM) }
	// 取消后留有限退出宽限。
	// 不能为厂商进程永久阻塞主控。
	command.WaitDelay = 3 * time.Second
	// 创建失败立即释放生命周期。
	// 没有成功进程就不发布运行句柄。
	if err := command.Start(); err != nil {
		cancel()
		return errors.New("cannot start media executable")
	}
	// done 仅由唯一 Wait 任务关闭。
	// 所有等待者共享同一个完成边界。
	done := make(chan struct{})
	// ready 由第一帧有效关键帧触发。
	// socket 存在本身不能当成采集成功。
	ready := make(chan struct{})
	startFailure := make(chan error, 1)
	p.mu.Lock()
	// 在启动后台读取前发布本轮句柄。
	// 所有共享字段在同一状态锁内重置。
	p.command = command
	p.cancel = cancel
	p.done = done
	p.waitError = nil
	p.stopping = false
	p.active = false
	// 新轮次不能继承上次 SPS 信息。
	// 只有本轮真实关键帧才能赋值。
	p.format = VideoFormat{}
	p.mu.Unlock()
	// 唯一 Wait 任务拥有子进程退出通知。
	// 状态锁内关闭订阅并摘除连接，锁外执行连接关闭和故障投递。
	go func() {
		// 此任务唯一负责回收子进程退出状态。
		// 其他路径只等待 done，不重复 Wait。
		err := command.Wait()
		p.mu.Lock()
		p.waitError = err
		p.active = false
		// 退出时关闭订阅，解除消费侧等待。
		// 通道关闭也在状态锁内串行化。
		p.closeSubscribersLocked()
		connection := p.connection
		p.connection = nil
		// 预期停止不作为新的媒体故障报告。
		// 非预期退出通知可以合并到单槽通道。
		report := !p.stopping
		p.mu.Unlock()
		if connection != nil {
			connection.Close()
		}
		// 先摘除连接与订阅，再宣布进程退出。
		// 等待完成者据此继续释放协调状态。
		close(done)
		if report {
			// 等待状态能区分正常返回、非零退出与信号中断，日志只保留进程结果。
			if state := command.ProcessState; state != nil {
				status, _ := state.Sys().(syscall.WaitStatus)
				slog.Warn("media capture process exited", "pid", state.Pid(),
					"exit_code", state.ExitCode(), "signal", int(status.Signal()))
			}
			select {
			case p.failures <- errors.New("media child exited"):
			default:
			}
		}
	}()
	// 短时轮询 Unix socket，兼顾启动超时和子进程提前退出。
	// 连接成功只是中间步骤，仍须收到完整首个关键帧。
	startup, cancelStartup := context.WithTimeout(ctx, 12*time.Second)
	defer cancelStartup()
	var connection net.Conn
	for {
		select {
		// 启动超时会取消真实子进程。
		// 后续停止路径继续负责等待与清理。
		case <-startup.Done():
			cancel()
			return startup.Err()
		// 进程提前退出立即终止启动等待。
		// 不能等待到 socket 或首帧超时才发现失败。
		case <-done:
			cancel()
			return errors.New("media exited before becoming ready")
		default:
		}
		var err error
		// 每次拨号最多一百毫秒。
		// 总启动预算继续覆盖所有尝试。
		connection, err = (&net.Dialer{Timeout: 100 * time.Millisecond}).DialContext(startup, "unix", p.options.SocketPath)
		if err == nil {
			break
		}
		// 失败拨号之间短时等待。
		// 同时监听退出，不用忙循环占用 CPU。
		timer := time.NewTimer(50 * time.Millisecond)
		select {
		case <-startup.Done():
			timer.Stop()
			cancel()
			return startup.Err()
		case <-done:
			timer.Stop()
			cancel()
			return errors.New("media exited before Unix connection")
		case <-timer.C:
		}
	}
	p.mu.Lock()
	// 帧任务依据连接身份区分本轮与旧轮。
	// 状态锁保证发布可见性。
	p.connection = connection
	p.mu.Unlock()
	// 读帧与控制写入各有唯一任务。
	// 同一方向不允许多个协程交错操作。
	go p.readFrames(connection, done, ready, startFailure)
	go p.writeControls(connection, done)
	// 连接建立后主动请求首个 IDR。
	// 启动成功仍须等待该帧实际到达。
	p.RequestKeyframe()
	select {
	case <-startup.Done():
		cancel()
		return startup.Err()
	case <-done:
		return errors.New("media exited before a complete keyframe")
	// 格式校验失败不会被当成暂时无帧。
	// 取消本轮进程并向上报告。
	case err := <-startFailure:
		cancel()
		return err
	case <-ready:
		// SDK 已就绪，此时恢复 OSD 后再允许 Viewer/Recorder 取得订阅。
		// 失败取消本轮，不把没有所需覆盖层的采集交给消费者。
		if p.options.Prepare != nil {
			if err := p.options.Prepare(startup); err != nil {
				cancel()
				return err
			}
		}
		p.RequestKeyframe()
		return nil
	}
}

// readFrames 是唯一媒体读取者，校验元数据及完整 H.264 内容。
// 尺寸、时长、单调时间戳和关键帧标志必须与实际媒体一致。
// 首次 IDR 关闭 ready，随后向直播和录像各自的有界队列分发。
// 连续两秒没有完整帧则终止本轮，避免失效源保留无时限的旧队列。
// 出错只取消当前连接对应的子进程，旧连接不能误伤后来启动的进程。
func (p *Process) readFrames(connection net.Conn, done <-chan struct{}, ready chan<- struct{}, startup chan<- error) {
	// 首个 IDR 前只验证输入，不向订阅者发布。
	// 每条读取任务独立跟踪时间顺序。
	initialized := false
	var format VideoFormat
	var sequence uint64
	var last uint64
	for {
		// 单次读取最多 512 KiB 视频载荷。
		// 不依赖通用帧协议的较大上限。
		var f Frame
		// 期限覆盖整帧而非单次 TCP/Unix 读取块，半帧也不能无限等待。
		// 故障随后取消当前进程并关闭、清空两路消费者队列。
		err := connection.SetReadDeadline(time.Now().Add(2 * time.Second))
		if err == nil {
			f, err = ReadFrame(connection, 512*1024)
		}
		if err == nil && (f.Kind != H264 || f.Flags & ^FlagKeyframe != 0 || !SupportedCameraSize(f.Width, f.Height) || f.DurationUS == 0 || f.DurationUS > 1000000 || last != 0 && f.TimestampUS <= last) {
			err = errors.New("invalid camera frame metadata")
		}
		// 同一次采集固定一个尺寸，直播轨道声明和录像初始化使用相同尺寸。
		if err == nil && initialized && (f.Width != format.Width || f.Height != format.Height) {
			err = errors.New("camera frame size changed within capture")
		}
		// 从实际 NAL 重新推导关键帧属性。
		// 不能盲目信任厂商元数据。
		key, profile, decodeErr := false, "", error(nil)
		if err == nil {
			key, profile, decodeErr = InspectH264(f.Payload)
			err = decodeErr
		}
		// 标志和内容不一致就终止流。
		// 错误 IDR 标记会破坏新订阅恢复。
		if err == nil && key != (f.Flags&FlagKeyframe != 0) {
			err = errors.New("camera keyframe flag mismatch")
		}
		if err != nil {
			select {
			case startup <- errors.New("media frame stream failed validation or ended"):
			default:
			}
			p.mu.Lock()
			cancel := p.cancel
			// 出错时再次检查连接身份。
			// 旧读取者不得取消新一轮采集。
			current := p.connection == connection
			// 预期停止与旧连接结束均无需报告新故障。
			// 只有当前活跃流失效才取消进程。
			expected := p.stopping || !current
			p.mu.Unlock()
			if cancel != nil && !expected {
				cancel()
			}
			if !expected {
				select {
				case p.failures <- errors.New("camera frame stream ended"):
				default:
				}
			}
			return
		}
		// 每个验证成功的输入都推进时间边界。
		// 即使因队列恢复而丢弃，也不能容忍回退。
		last = f.TimestampUS
		// 本地序号在所有消费者分发之前推进，队列丢帧可被录像准确发现。
		// 接收时间用于录像 UTC 锚点；不修改生产者采集 PTS 或线协议。
		sequence++
		f.Sequence = sequence
		f.ObservedAt = time.Now()
		p.mu.Lock()
		// 连接身份检查防止旧读取任务更新新一次启动的状态。
		if p.connection != connection {
			p.mu.Unlock()
			return
		}
		// 首帧配置与 active 一起提交。
		// ready 只关闭一次，唤醒 Start。
		if !initialized && key {
			p.active = true
			format = VideoFormat{Width: f.Width, Height: f.Height, Profile: profile}
			p.format = format
			initialized = true
			close(ready)
		}
		if initialized {
			p.dispatchLocked(f, key)
		}
		p.mu.Unlock()
		select {
		case <-done:
			return
		default:
		}
	}
}

// writeControls 串行发送合并后的关键帧请求。
// 单次写入期限 200 毫秒，连续请求之间至少间隔 250 毫秒。
// 子进程退出时结束，不在采集线程里等待控制发送。
func (p *Process) writeControls(connection net.Conn, done <-chan struct{}) {
	for {
		select {
		case <-done:
			return
		case <-p.idr:
			// 每个控制请求重新设置绝对期限。
			// 写阻塞不能拖住硬件采集。
			if err := connection.SetWriteDeadline(time.Now().Add(200 * time.Millisecond)); err != nil {
				return
			}
			if err := WriteFrame(connection, Frame{Kind: RequestKeyframe}); err != nil {
				return
			}
			// 控制请求限频，重复 PLI 不形成硬件请求风暴。
			// 等待仍能被子进程退出打断。
			timer := time.NewTimer(250 * time.Millisecond)
			select {
			case <-done:
				timer.Stop()
				return
			case <-timer.C:
			}
		}
	}
}

// Subscribe 保留媒体诊断和原调用者的直播角色订阅接口。
// 本接口不取得采集引用，调用者仍须按 Start/Stop 配对管理寿命。
// 正式观看和录像使用 Acquire，使退出观看不会停止仍在录像的通道。
// 订阅与退订的独立身份及 IDR 恢复均由 subscribe 统一实现。
func (p *Process) Subscribe() (<-chan Frame, func(), error) {
	return p.subscribe(Viewer)
}

// Stop 与 Start 共用操作锁，串行执行媒体资源回收。
// 调用者提供清理预算，不因采集生命周期已取消而跳过等待。
func (p *Process) Stop(ctx context.Context) error {
	// 显式 Stop 用于隐私关闭、故障和整体退出，撤销所有采集引用。
	// 旧 Lease 后续释放只会返回，不可能关闭下一轮媒体进程。
	p.ownership.Lock()
	defer p.ownership.Unlock()
	clear(p.owners)
	p.operation.Lock()
	defer p.operation.Unlock()
	return p.stopLocked(ctx)
}

// stopLocked 在持有 operation 时发送 SIGTERM 并等待子进程退出。
// 先关闭 Unix 连接以唤醒读写，再等待 Wait 的完成信号。
// 预算耗尽时强制终止并返回超时，不报告为正常停止。
// 只有正常收口后才清空句柄与取消函数。
func (p *Process) stopLocked(ctx context.Context) error {
	p.mu.Lock()
	if p.command == nil {
		p.mu.Unlock()
		return nil
	}
	// 先声明预期停止，再发信号和关闭连接。
	// Wait 回调不会把正常停机误报为故障。
	p.stopping = true
	p.active = false
	cancel := p.cancel
	done := p.done
	command := p.command
	connection := p.connection
	p.mu.Unlock()
	// 正常路径先发 SIGTERM，让 SDK 逆序清理。
	// 进程已经退出不视为信号失败。
	if err := command.Process.Signal(syscall.SIGTERM); err != nil && !errors.Is(err, os.ErrProcessDone) {
		return errors.New("cannot signal media process")
	}
	if connection != nil {
		connection.Close()
	}
	select {
	case <-done:
	case <-ctx.Done():
		// 超过预算才强制终止。
		// 返回超时，不能声称优雅回收成功。
		command.Process.Kill()
		return ctx.Err()
	}
	p.mu.Lock()
	cancel()
	// 完成 Wait 后再清空资源句柄。
	// 下次 Start 可安全取得新的所有权。
	p.command = nil
	p.cancel = nil
	p.connection = nil
	// 保留实际退出检查。
	// 非干净退出不能被停止请求掩盖。
	err := p.waitError
	p.mu.Unlock()
	if err != nil && !(errors.Is(err, context.Canceled) && command.ProcessState != nil && command.ProcessState.ExitCode() == 0) {
		return errors.New("media did not exit cleanly")
	}
	return nil
}
