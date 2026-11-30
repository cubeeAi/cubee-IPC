// Runner 在独立工作者中管理录像和有限重试。
// 网络断开不结束全时录像；根上下文和摄像头全局许可收口采集。
// 网络会话、观看许可和本地录像许可是不同寿命。
// 控制面断开不会撤销已经显式启用的全时录像，设备根退出则统一取消。
// 全局 cameraEnabled 关闭通过 SetAllowed 收回 Recorder，再交设备层停硬件。
// 关闭返回超时并不代表内核磁盘调用已被杀死，因此不能另起工作者绕过它。
// 快速开关许可只改变 desired，旧工作者结束之后才启动下一代。
// 一个 job 可包含多次退避尝试，但每次尝试都必须先完成资源回收。
// 工作者不会把“已登记启动”报告成首片已落盘；提交事实由 Store 日志和索引表达。
// 日志无原始帧、密钥或平台 Token，连续失败只输出可诊断错误上下文。
// 清理采集引用与同步存储分开执行，防止卡慢导致全局摄像头关闭失效。
// 单个底层调用阻塞仍可能延迟存储收口，这一限制由明确超时结果保留。
package recording

import (
	"context"
	"errors"
	"fmt"
	"log/slog"
	"sync"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// recordJob 属于一次已许可的录像寿命。
// lease 在 mu 内发布；磁盘 I/O 不持有此锁。
type recordJob struct {
	// ctx 同时受根上下文和全局摄像头许可取消，网络重连不改变它。
	ctx context.Context
	// cancel 可重复调用；只发出退出意图，不冒充存储已经同步。
	cancel context.CancelFunc
	// done 在所有句柄释放之后关闭，以通道同步清理结果的可见性。
	done chan struct{}
	// lease 在 Runner.mu 内登记，关闭许可可立即撤销采集引用。
	lease *media.Lease
	// audio 引用同样登记在 mu 内，隐私关闭不等待 TF 同步。
	audio *media.Audio
	// cleanupErr 在 done 关闭前保存最终回收错误，调用者不能漏报失败。
	cleanupErr error
	// ready 仅由首个真实持久分片或首次失败完成一次。
	ready     chan error
	readyOnce sync.Once
	// keepStore 只在显式配置交接中使用；故障和根退出仍关闭目录。
	keepStore bool
	// retained 由已退出的唯一工作者发布，接收者负责关闭或转交。
	retained *Store
}

// Runner 的 SetAllowed 仅在设备控制工作中调用，不从 SDK 回调调用。
// 同一时刻最多一个 job；卡故障不能创建无限多个阻塞工作者。
type Runner struct {
	// root 限制整个主控寿命，退出后不得因重试再取得硬件。
	root context.Context
	// source 是设备唯一媒体管理器，录像不创建第二个 C/MPP 所有者。
	source *media.Process
	// options 创建后不可变；当前版本不宣称支持运行中切换模式。
	options Options
	// mu 仅保护许可、代际与引用登记；锁内不执行磁盘 I/O。
	mu sync.Mutex
	// job 表示当前一代工作者，即使正在退出也不能并行建立下一代。
	job *recordJob
	// deletion 只在当前 Store 由录制循环独占时可用，交接前先撤销入口。
	deletion *deletePort
	// desired 保存关闭后立即重开时的最新意图，旧工作收口后再兑现。
	desired bool
	// carriedStore 已经完成上一文件的提交，尚未被新 job 接管。
	// 只在 mu 内摘取，不能同时交给两个工作者。
	carriedStore *Store
	// predecessor 是失败候选的退出信号。旧策略在候选释放资源后才能恢复。
	predecessor <-chan struct{}
	// policy 和 analysis 在 mu 内登记，命令等待硬件时不占用录像锁。
	policy   detectionPolicy
	analysis *detectionSession
}

// NewRunner 只验证配置，实际卡检查和硬件获取在工作者中执行。
// 此对象只有一种固定模式，不会同时创建全时和事件写入器。
func NewRunner(root context.Context, source *media.Process, options Options) (*Runner, error) {
	// 构造函数不检查卡是否存在，因此缺卡不会阻塞控制服务启动。
	// 配置错误在这里失败，介质临时故障由唯一工作者有限重试。
	// 实际开启仍须由设备摄像头全局许可控制。
	if err := options.Validate(); err != nil {
		return nil, err
	}
	// 固定本工作者的身份副本，外部配置修改不能在后台改变可挂载目标。
	// 复制后的身份只归本 Runner，跨重试保持同一个已登记目标。
	if options.AutoMount != nil {
		identity := *options.AutoMount
		options.AutoMount = &identity
	}
	return &Runner{root: root, source: source, options: options, policy: DefaultDetectionSettings(options.Detection.Enabled).policy()}, nil
}

// NewRunnerWithStore 接管正常暂停后的已验证存储，避免重新遍历历史。
// 验证失败时 carried 仍归调用方，成功后调用方不得再次关闭。
func NewRunnerWithStore(root context.Context, source *media.Process, options Options, carried *Store) (*Runner, error) {
	runner, err := NewRunner(root, source, options)
	if err != nil {
		return nil, err
	}
	if err := runner.adoptStore(carried); err != nil {
		return nil, err
	}
	return runner, nil
}

// adoptStore 在工作者尚未启动时转移目录与 flock，只允许在同一介质和存储预算下交接。
func (r *Runner) adoptStore(carried *Store) error {
	if carried == nil {
		return nil
	}
	options := r.options
	if !carried.canHandoff(options) {
		return errors.New("recording store cannot be handed to these options")
	}
	// 历史摘要和已用容量仍有效，只替换下一段所用配置与提交回调。
	carried.options = options
	carried.onCommit = nil
	r.carriedStore = carried
	return nil
}

// canHandoff 检查已完成的 Store 能否继续服务相同的介质配置和目录预算。
func (s *Store) canHandoff(options Options) bool {
	old := s.options
	return !s.failed && s.file == nil && s.eventID == "" && old.Storage == options.Storage &&
		old.MaxBytes == options.MaxBytes && old.ReserveBytes == options.ReserveBytes &&
		old.UsagePercent == options.UsagePercent && old.MaxSegments == options.MaxSegments &&
		old.SyncInterval == options.SyncInterval
}

// RestoreAfter 为已暂停的旧工作者准备回滚。失败候选尚未退出时，旧工作只登记意图。
// carried 由本方法接管，校验失败也会释放它，调用方仍可走正常卡恢复。
func (r *Runner) RestoreAfter(candidate *Runner, carried *Store) error {
	candidate.mu.Lock()
	var stopped <-chan struct{}
	if candidate.job != nil {
		stopped = candidate.job.done
	}
	candidate.mu.Unlock()
	r.mu.Lock()
	r.predecessor = stopped
	err := r.adoptStore(carried)
	r.mu.Unlock()
	if err != nil {
		return errors.Join(err, carried.Close())
	}
	return nil
}

// Pause 停止采集并完成当前文件，正常成功时交出仍持锁的 Store。
// 此操作只用于同一设备串行配置切换，不能与开启请求并行调用。
// 超时会撤销保留意图；旧工作者仍占原槽位，调用者不能绕过它重开。
// 磁盘同步发生在工作者或锁外，mu 不覆盖任何文件 I/O。
func (r *Runner) Pause(ctx context.Context) (*Store, error) {
	r.mu.Lock()
	if stopped := r.predecessor; stopped != nil {
		r.mu.Unlock()
		select {
		case <-stopped:
		case <-ctx.Done():
			return nil, ctx.Err()
		}
		r.mu.Lock()
	}
	r.desired = false
	job := r.job
	if job == nil {
		carried := r.carriedStore
		r.carriedStore = nil
		r.mu.Unlock()
		return carried, nil
	}
	// 由旧工作者独占音视频收口。取消录像也会关闭共享音频引用，并行发送停音
	// 会和引用摘除或代际推进竞争，导致已清理完成的切换被误判失败。
	job.keepStore = true
	job.cancel()
	r.mu.Unlock()
	var err error
	select {
	case <-job.done:
		err = job.cleanupErr
	case <-ctx.Done():
		err = ctx.Err()
	}
	r.mu.Lock()
	var carried *Store
	job.keepStore = false
	carried, job.retained = job.retained, nil
	r.mu.Unlock()
	// 清理错误意味着该存储不能作为正常交接证明。
	// 释放已经发布的对象；尚在收口的工作者看见撤销标志后自行关闭。
	if err != nil && carried != nil {
		err = errors.Join(err, carried.Close())
		carried = nil
	}
	return carried, err
}

// Idle 只表示没有仍在运行或收口的工作者。
// 失败候选未空闲时必须继续占据设备的唯一录像槽位。
func (r *Runner) Idle() bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.predecessor != nil {
		select {
		case <-r.predecessor:
		default:
			return false
		}
	}
	if r.job == nil {
		return true
	}
	select {
	case <-r.job.done:
		return true
	default:
		return false
	}
}

// SetAllowed 开启时仅登记工作，成功返回不代表录像首片已提交。
// 关闭时先取消并释放采集引用，再按调用者预算等待文件收口。
func (r *Runner) SetAllowed(ctx context.Context, allowed bool) error {
	// 此锁只保护意图和工作者代际，磁盘同步与 SDK 清理必须在锁外。
	// 关闭请求即使超时也保留取消状态，不能因为调用者退出自动重开。
	// 后来的开启请求可更新 desired，但要等旧工作者彻底结束。
	r.mu.Lock()
	r.desired = allowed
	if allowed {
		if err := r.root.Err(); err != nil {
			r.mu.Unlock()
			return err
		}
		// 若旧工作仍在退出，复用它的寿命槽位，而非创建第二个磁盘写入器。
		// done 已关闭说明资源清理完成，可以安全建立下一代。
		if r.job != nil {
			select {
			case <-r.job.done:
				r.job = nil
			default:
				// 旧工作者取消后尚未收口，保存开启意图；完成时再开始新一代。
				r.mu.Unlock()
				return nil
			}
		}
		r.startJobLocked()
		r.mu.Unlock()
		return nil
	}
	job := r.job
	if job == nil {
		carried := r.carriedStore
		r.carriedStore = nil
		r.mu.Unlock()
		// 未启动的候选也可能持有已完成的交接对象。
		return r.options.Standby.Park(carried)
	}
	// 先取消输入循环，再在锁内取得当前引用副本，释放本身是幂等操作。
	// 即使工作者正阻塞于 TF 同步，控制面仍能单独撤销采集订阅。
	// 因此慢卡不会迫使摄像头许可继续处于开启事实。
	job.cancel()
	lease := job.lease
	audio := job.audio
	r.mu.Unlock()
	var releaseErr error
	if audio != nil {
		audio.Invalidate("record", 2)
		releaseErr = audio.Set(ctx, "record", false, 2)
	}
	if lease != nil {
		releaseErr = errors.Join(releaseErr, lease.Release(ctx))
	}
	// done 的关闭先于读取 cleanupErr，提供明确的 happens-before 边界。
	// 超时只表示收口尚未结束，后续新工作仍不能绕过这一个工作者。
	select {
	case <-job.done:
		return errors.Join(releaseErr, job.cleanupErr)
	case <-ctx.Done():
		return errors.Join(releaseErr, ctx.Err())
	}
}

// startJobLocked 只在前一代磁盘工作者彻底结束后创建下一代。
// 调用者持 mu，同一时刻最多一个 job，不随重试或配置请求增长。
func (r *Runner) startJobLocked() {
	// 子上下文继承设备根寿命，另一个取消句柄对应全局摄像头许可。
	// 每代只分配一个 done 通道，完成后不会为重试积累 goroutine。
	life, cancel := context.WithCancel(r.root)
	job := &recordJob{ctx: life, cancel: cancel, done: make(chan struct{}), ready: make(chan error, 1)}
	r.job = job
	go r.supervise(job, r.predecessor)
}

// supervise 只在上一尝试完全结束后重试，保留单个磁盘工作者。
// 退避最长一分钟，缺卡时不会忙循环或依赖网络恢复。
func (r *Runner) supervise(job *recordJob, predecessor <-chan struct{}) {
	// 退出尾声在同一锁内发布 done 并核对最新意图，避免关闭与重开丢事件。
	// 旧 job 的磁盘和媒体句柄已在 once 中释放，才允许创建下一代。
	// 根上下文取消优先级最高，不能被迟到的开启意图复活。
	defer func() {
		r.mu.Lock()
		carried := r.carriedStore
		r.carriedStore = nil
		r.mu.Unlock()
		if carried != nil {
			job.cleanupErr = errors.Join(job.cleanupErr, carried.Close())
		}
		r.mu.Lock()
		close(job.done)
		if r.job == job && r.desired && r.root.Err() == nil {
			r.startJobLocked()
		}
		r.mu.Unlock()
	}()
	if predecessor != nil {
		select {
		case <-predecessor:
		case <-job.ctx.Done():
			return
		}
	}
	delay := 5 * time.Second
	for job.ctx.Err() == nil {
		// 每次尝试包含打开、恢复、采集及关闭的全部寿命。
		// 上一尝试没有返回就不会启动下一次，防止卡阻塞造成工作者泄漏。
		err := r.once(job)
		job.readyOnce.Do(func() { job.ready <- err })
		if job.ctx.Err() != nil {
			return
		}
		if err != nil {
			slog.Warn("recording attempt ended", "error", err)
		}
		// 退避不占媒体资源，取消时主动停止 timer。
		// 连续失败逐步放缓到一分钟；没有“重试次数耗尽后永久忘记录像”的状态。
		timer := time.NewTimer(delay)
		select {
		case <-job.ctx.Done():
			timer.Stop()
			return
		case <-timer.C:
		}
		if delay < time.Minute {
			delay *= 2
			if delay > time.Minute {
				delay = time.Minute
			}
		}
	}
}

// once 先核对真实存储和排他锁，卡不可用时不占用媒体通道。
// 释放采集引用先于可能阻塞的文件同步，避免影响其他硬件生命周期。
func (r *Runner) once(job *recordJob) error {
	// 显式登记后才准备专用卡；缺卡或错卡与其他存储错误共用有界退避。
	// 此步骤不持控制锁、不获取采集引用，也不阻塞另一位直播消费者。
	// 旧配置没有登记对象时，仍只接受已经准备好的存储目录。
	// 挂载失败只结束本次录像尝试，控制连接及 Viewer 生命周期保持各自管理。
	// 真实录像提交仍需后续 Store 恢复、取得共享媒体引用并收到完整 AU。
	// 因此自动挂载日志与 clip committed 日志分别表示不同事实。
	// 配置只登记固定分区，不搜索其他卡、U 盘或默认可写目录。
	// 首次缺卡会返回错误并退避；随后可见介质仍须逐项通过身份校验。
	// 原有错误挂载不在此修正或卸载，避免与其他管理者争用文件系统。
	// 根上下文取消后，各准备步骤在继续执行前检查取消状态。
	// 可能阻塞的内核 I/O 仍由同一工作者承担，不因超时创建第二个工作者。
	// 挂载点只能为空目录；录像树只在实际目标卷上逐级创建。
	// 准备完成不授予媒体所有权，下一步 Acquire 仍由共享管理器执行。
	// 元数据查询不经过此路径，因此查历史录像不会触发挂载或目录写入。
	r.mu.Lock()
	store := r.carriedStore
	r.carriedStore = nil
	r.mu.Unlock()
	if store == nil {
		store = r.options.Standby.take(r.options)
		if store != nil {
			// 拔卡或挂载代际变化后关闭旧描述符，再按配置准备当前介质。
			if _, _, err := store.dir.Capacity(); err != nil {
				closeParkedStore(store)
				store = nil
			}
		}
	}
	if store == nil && r.options.AutoMount != nil {
		identity := *r.options.AutoMount
		if r.options.ResolveMountIdentity != nil {
			identity = r.options.ResolveMountIdentity(identity)
		}
		prepare := r.options.PrepareStorage
		if prepare == nil {
			prepare = storage.Prepare
		}
		mounted, err := prepare(job.ctx, r.options.Storage, identity)
		if err != nil {
			return fmt.Errorf("prepare recording storage: %w", err)
		}
		if mounted {
			slog.Info("recording storage automatically mounted")
		}
	}

	// 先取得介质排他锁和恢复结果，缺卡不应为了失败重试持续启动传感器。
	// 成功返回的 Store 只属于本次尝试，所有后续早退都要关闭它。
	options := r.options
	options.recoveryContext = job.ctx
	var err error
	// carried 来自同一已持锁目录，不能由普通文件名或未验证缓存构造。
	// 若不存在交接对象，重启/故障路径必须按原流程恢复存储。
	// 新 job 的取消上下文替换旧代际，旧取消不能让后续恢复立即失败。
	if store == nil {
		store, err = OpenStore(options)
	} else {
		// 保留原目录描述符与锁，只复核挂载代际；故障不降级到路径重开。
		store.options = options
		_, _, err = store.dir.Capacity()
		if err != nil {
			err = errors.Join(err, store.Close())
		}
	}
	if err != nil {
		return err
	}
	if err = job.ctx.Err(); err != nil {
		return errors.Join(err, store.Close())
	}
	// 首个非空快照已经同步到介质，才允许上层确认录像启动完成。
	noticeID := ""
	store.onCommit = func() {
		if options.OnRecording != nil && wantsCoverNotice(store.index, noticeID, options.SegmentSeconds, time.Now().UnixMicro()) {
			noticeID = store.index.ID
			notice := store.index
			notice.Marks = nil
			notice.Fragments = nil // 抓图线程按需重读已落盘的分片，回调不借出可变索引。
			notice.Reports = nil
			options.OnRecording(notice)
		}
		if options.Mode == "continuous" && len(store.index.Fragments) > 0 {
			job.readyOnce.Do(func() { job.ready <- nil })
		}
	}
	// 共享同一个 C 进程：有观看者时增加引用，无观看者时由 Recorder 首次启动。
	// 订阅独立有界，磁盘变慢不会在分发锁内等待此循环。
	lease, err := r.source.Acquire(job.ctx, media.Recorder)
	if err != nil {
		return errors.Join(err, store.Close())
	}
	// 硬件准备期间许可可能被撤销，登记前必须再次核对上下文。
	// 已经取消时释放刚取得引用，不能让控制面漏掉尚未登记的采集者。
	r.mu.Lock()
	if job.ctx.Err() != nil {
		r.mu.Unlock()
		// 摘除共享引用先于同步文件尾部，隐私关闭不等待卡缓存刷新。
		// 清理上下文独立于已取消的 job，保留有限时间让 C/SDK 正常退出。
		// 若还有 Viewer，Release 只撤销 Recorder，不停止共享进程。
		cleanup, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		err = lease.Release(cleanup)
		cancel()
		return errors.Join(err, store.Close(), job.ctx.Err())
	}
	job.lease = lease
	r.mu.Unlock()
	// 启停 AAC 都可能等待共享器，单独执行并收口，避免占用视频写入线程。
	audioContext, cancelAudio := context.WithCancel(job.ctx)
	defer cancelAudio()
	var recordEvents <-chan media.AudioEvent
	var audio *media.Audio
	var audioOperation <-chan recordingAudioResult
	var retryAudioAt time.Time
	const retryAudioInterval = 5 * time.Second
	dropAudio := func(cause error) {
		r.mu.Lock()
		job.audio = nil
		r.mu.Unlock()
		closing := audio
		done := make(chan recordingAudioResult, 1)
		audioOperation = done
		go func() {
			closing.Close()
			done <- recordingAudioResult{}
		}()
		audio, recordEvents = nil, nil
		retryAudioAt = time.Now().Add(retryAudioInterval)
		if job.ctx.Err() == nil {
			slog.Warn("recording AAC source interrupted", "error", cause)
		}
	}
	if options.Audio && options.OpenAudio == nil {
		slog.Warn("recording AAC executor unavailable")
	}
	// 分析线程与本次真实录像引用同寿命。关闭时只等待配置，不触碰 VPSS。
	detector := newTimeline(options.Detection)
	if options.Mode == "events" {
		detector.signals = &eventSignals{}
	}
	store.detector = detector
	dc, stopDetection := context.WithCancel(job.ctx)
	session := &detectionSession{changes: make(chan detectionChange), done: make(chan struct{})}
	r.mu.Lock()
	policy := r.policy
	detector.enabled.Store(policy.mask != 0)
	r.analysis = session
	r.mu.Unlock()
	go func() {
		detector.run(dc, r.source, session, policy)
		// 清除活动引用后再广播退出，重试者可以安全提交下次录像的意图。
		r.mu.Lock()
		r.analysis = nil
		r.mu.Unlock()
		close(session.done)
	}()
	engine := NewEngine(store, r.source.RequestKeyframe)
	checkStandby := engine.event != nil
	slog.Info("recording source acquired")
	var runErr error
	deletion := &deletePort{requests: make(chan deleteRequest), done: make(chan struct{})}
	r.mu.Lock()
	r.deletion = deletion
	r.mu.Unlock()
	// 存储写入与恢复都在此工作者中执行，SDK 回调只提供编码 AU。
	// 通道关闭、根退出或写入错误均进入同一回收路径。
	// 单次 Engine.Push 的内核磁盘等待不可强杀，但控制面可以并发释放引用。
loop:
	for {
		select {
		case <-job.ctx.Done():
			runErr = job.ctx.Err()
			break loop
		case req := <-deletion.requests:
			// 异步轮转必须先还回 Store，然后才能删除已完成的历史成员。
			if err = engine.waitRotation(); err != nil {
				req.result <- "IO_ERROR"
				runErr = err
				break loop
			}
			req.result <- store.deleteRecording(req.ctx, req.volume, req.id)
			if store.failed {
				runErr = errors.New("recording deletion transaction interrupted")
				break loop
			}
		case result := <-audioOperation:
			audioOperation = nil
			if result.err != nil && job.ctx.Err() == nil {
				retryAudioAt = time.Now().Add(retryAudioInterval)
				slog.Warn("recording AAC source not ready", "error", result.err)
			}
			if result.audio != nil {
				audio = result.audio
				recordEvents = audio.Events()
			}
		case event, ok := <-recordEvents:
			if !ok {
				dropAudio(errors.New("recording audio source closed"))
			} else if event.Direction == "record" && event.Generation == 1 && event.Code != 0 {
				dropAudio(fmt.Errorf("recording audio capture failed: code %d", event.Code))
			}
		case frame, ok := <-lease.Frames:
			if !ok {
				runErr = errors.New("recording source ended")
				break loop
			}
			received := time.Now()
			key := frame.Flags&media.FlagKeyframe != 0
			if audio == nil && audioOperation == nil && options.Audio && options.OpenAudio != nil && key && !received.Before(retryAudioAt) {
				done := make(chan recordingAudioResult, 1)
				audioOperation = done
				go func() {
					source, err := r.openRecordingAudio(audioContext, job, options.OpenAudio)
					done <- recordingAudioResult{source, err}
				}()
			}
			if audio != nil {
				wait := len(engine.samples) != 0 && (key || engine.eventEnding(frame.TimestampUS))
				if audioErr := collectRecordingAudio(job.ctx, engine, audio.AACFrames(), frame.TimestampUS, wait); audioErr != nil {
					dropAudio(audioErr)
				}
			}
			if err = job.ctx.Err(); err != nil {
				runErr = err
				break loop
			}
			pushStarted := time.Now()
			if err = engine.Push(frame); err != nil {
				runErr = err
				break loop
			}
			// 唯一消费者仍未取下一帧，队深是阻塞结束时实际已入队的 AU 数量。
			// 慢处理积压至少八帧才记录，扩大排队余量后仍能观测同等级延迟。
			// 待命不创建占位文件。目录已恢复、可解码视频和已启用检测的首个有效观察共同确认就绪。
			if checkStandby && !engine.waiting && detector.armed() {
				job.readyOnce.Do(func() { job.ready <- nil })
				checkStandby = false
			}
			if queued := len(lease.Frames); queued >= 8 && time.Since(received) >= 200*time.Millisecond {
				slog.Info("recording worker backlog", "sequence", frame.Sequence, "queued", queued,
					"audio_us", pushStarted.Sub(received).Microseconds(), "push_us", time.Since(pushStarted).Microseconds())
			}
		}
	}
	r.mu.Lock()
	r.deletion = nil
	close(deletion.done)
	r.mu.Unlock()
	cancelAudio()
	r.mu.Lock()
	if job.lease == lease {
		job.lease = nil
		job.audio = nil
	}
	r.mu.Unlock()
	cleanup, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	stopDetection()
	<-session.done
	releaseErr := lease.Release(cleanup)
	cancel()
	// 视频引用先归还。上一代音频启动或停止完全结束后才允许下次尝试。
	if audioOperation != nil {
		if result := <-audioOperation; result.audio != nil {
			result.audio.Close()
		}
	}
	if audio != nil {
		audio.Close()
	}
	// 此后只涉及 TF 文件，不能再次获取硬件或提交网络控制请求。
	// 清理结果由 done 发布给关闭请求；正常取消也不能掩盖实际关闭错误。
	r.mu.Lock()
	explicitHandoff := job.keepStore
	r.mu.Unlock()
	var closeErr error
	if (explicitHandoff || r.options.Standby != nil) && r.root.Err() == nil && errors.Is(runErr, context.Canceled) && releaseErr == nil {
		reason := "stop"
		if explicitHandoff {
			reason = "reconfigure"
		}
		closeErr = engine.Finish(reason)
		// Pause 可能已超时；尚未交给调用方的健康 Store 可留给停录后的删除。
		r.mu.Lock()
		if closeErr == nil && job.keepStore && r.root.Err() == nil {
			store.detector = nil
			job.retained = store
			store = nil
		}
		r.mu.Unlock()
		if store != nil {
			if closeErr == nil && r.root.Err() == nil {
				closeErr = r.options.Standby.Park(store)
			} else {
				closeErr = errors.Join(closeErr, store.Close())
			}
		}
	} else {
		closeErr = engine.Close()
	}
	r.mu.Lock()
	job.cleanupErr = errors.Join(releaseErr, closeErr)
	r.mu.Unlock()
	slog.Info("recording resources released", "dropped_input_frames", engine.Dropped)
	return errors.Join(runErr, releaseErr, closeErr)
}

// recordingAudioResult 交付单次启动或停止的结果，录像工作者负责接管返回的引用。
type recordingAudioResult struct {
	audio *media.Audio
	err   error
}

// openRecordingAudio 让音频引用跟随录像任务，只给启用采集的控制请求设时限。
func (r *Runner) openRecordingAudio(life context.Context, job *recordJob, open func(context.Context) (*media.Audio, error)) (*media.Audio, error) {
	audio, err := open(life)
	if err != nil {
		return nil, err
	}
	ctx, cancel := context.WithTimeout(life, 2*time.Second)
	defer cancel()
	audio.Invalidate("record", 1)
	err = audio.Set(ctx, "record", true, 1)
	if err == nil {
		// Stop 先取消 job，再取出音频引用。不能发布已进入收口的重连结果。
		r.mu.Lock()
		err = life.Err()
		if err == nil {
			job.audio = audio
		}
		r.mu.Unlock()
	}
	if err != nil {
		audio.Close()
		return nil, err
	}
	return audio, nil
}

// collectRecordingAudio 吸收已到达的 AAC，GOP 结束时最多等待 150ms。
// 音频未覆盖时由 Engine 保存视频，后续仍按各包的真实 PTS 接收音频。
func collectRecordingAudio(ctx context.Context, engine *Engine, frames <-chan media.AudioFrame, to uint64, wait bool) error {
	var deadline <-chan time.Time
	if wait {
		timer := time.NewTimer(150 * time.Millisecond)
		defer timer.Stop()
		deadline = timer.C
	}
	for {
		var sample media.AudioFrame
		var ok bool
		select {
		case <-ctx.Done():
			return ctx.Err()
		case sample, ok = <-frames:
		default:
			if !wait || engine.AudioReadyUntil(to) {
				return nil
			}
			select {
			case <-ctx.Done():
				return ctx.Err()
			case <-deadline:
				return nil
			case sample, ok = <-frames:
			}
		}
		if !ok {
			return errors.New("recording audio source closed")
		}
		if err := engine.PushAudio(sample); err != nil {
			return err
		}
	}
}

// StartReady 等待全时模式首次提交，或事件模式的介质、采集和检测待命条件。
// 失败时由配置事务调用 Pause 收口候选，并尽可能将仍有效的 Store 归还给旧策略。
func (r *Runner) StartReady(ctx context.Context) error {
	if err := r.SetAllowed(ctx, true); err != nil {
		return err
	}
	r.mu.Lock()
	job := r.job
	r.mu.Unlock()
	if job == nil {
		return errors.New("recording worker not started")
	}
	var result error
	select {
	case result = <-job.ready:
		// 就绪结果留给同一代后续等待者，不创建无界监听者。
		job.ready <- result
	case <-ctx.Done():
		result = ctx.Err()
	}
	// 就绪与超时可能同时变为可读，成功分支也必须重新检查操作预算。
	if result == nil {
		return ctx.Err()
	}
	return result
}

// Allowed 返回本写入器当前持有的启动意图，供配置失败时恢复旧代际。
// 只读取受锁保护的许可，不把它当作实际录制成功证明。
func (r *Runner) Allowed() bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.desired
}

// wantsCoverNotice 对全时录像保留每物理段一次通知。事件录像发送已进入抓图流程的
// 各次提交，使封面可以等到真实录像范围持久化。回填的过期预录段不会开始抓图。
func wantsCoverNotice(index Index, lastID string, segmentSeconds int, nowUS int64) bool {
	if index.InitBytes == 0 {
		return false
	}
	if index.Mode != "events" {
		return !index.Complete && index.ID != lastID
	}
	// 首次通知必须还有机会取得实拍画面；末次通知供工作者核对最后一个 GOP。
	return index.ID == lastID || (!index.Complete && nowUS < index.StartUTCUS+int64(segmentSeconds)*1_000_000)
}
