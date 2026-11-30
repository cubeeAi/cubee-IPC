// 删除入口复用固定目录、写锁和循环覆盖的磁盘墓碑。
// 一个逻辑录像可以包含多个同一身份的已完成物理文件。
// 外部业务 ID 只用于比较，真实路径由已核验的本地索引提供。
// 网络回执依赖实际结果，设备退出时由墓碑保留未收口的变化。
// 正在录制时由原写者操作，停录时临时接管同一把目录锁。
package recording

import (
	"context"
	"errors"
	"iter"
	"log/slog"
	"strings"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/storage"
	"golang.org/x/sys/unix"
)

// deleteRequest 将一项删除交给当前目录的唯一写者。回执槽允许关机后释放写者。
type deleteRequest struct {
	// ctx 来自设备根生命周期。已进入内核的动作由原写者负责完成。
	ctx context.Context
	// volume 指定原录像写入的挂载卷，id 指定已结束的逻辑段。
	volume, id string
	// result 为单槽，调用方取消等待后写者仍可释放资源。
	result chan string
}

// deletePort 与一轮活跃 Store 同寿命。关闭 done 表示此前未投递的工作可改走冷入口。
type deletePort struct {
	// requests 无缓冲。接收成功等同本轮 Store 成为该请求唯一所有者。
	requests chan deleteRequest
	// done 关闭后，未被写者接纳的请求可以改走停止录制入口。
	done chan struct{}
}

// CheckDeletionVolume 检查已挂载卡槽的真实 FAT 序列，用于批量任务准备阶段。
// 满卡仍可执行回收，卷号未知、只读或不可用时拒绝。
func CheckDeletionVolume(options storage.Options, volume string) string {
	// 卷验证结合挂载描述符与底层 FAT 引导信息。
	// 实际可用簇数量不足仍可核实卷号，用于删除后回收空间。
	// 探测失败不尝试挂载或修复介质。
	report, err := storage.Probe(options)
	if err != nil || report.VolumeID == "" {
		return "STORAGE_UNAVAILABLE"
	}
	if !strings.EqualFold(report.VolumeID, volume) {
		return "VOLUME_MISMATCH"
	}
	return ""
}

// DeleteRecordings 在唯一录像写者内逐段执行；空结果表示已实际删除或已确认不存在。
// 录像停止时临时取得同一排他锁，并用同一个 Store 恢复及删除入口处理整批。
func DeleteRecordings(ctx context.Context, options Options, runner *Runner, volume string, ids []string) iter.Seq[string] {
	// 上层按顺序消费结果并在分包处提交自己的持久日志。
	// 迭代器只借用清单，调用方不再需要更多结果时及时释放存储。
	// 录像运行时每次取得一个结果就把控制权交还录像循环。
	return func(yield func(string) bool) {
		// 清单中每个目标个别产出结果，部分失败不会覆盖之前的真实成功。
		// 进度分包由设备层决定，Store 不处理 MQTT 报文。
		for i, id := range ids {
			// 活跃期间逐项向写者交接。录像停止时同一份锁覆盖剩余清单，避免重复恢复目录。
			if code, handled := runner.deleteWhileRecording(ctx, volume, id); handled {
				if !yield(code) {
					return
				}
			} else {
				deleteWithoutRecorder(ctx, options, volume, ids[i:], yield)
				return
			}
		}
	}
}

// deleteWhileRecording 安全等待已接纳的 I/O 结果。退出的写者不会接收新的请求。
func (r *Runner) deleteWhileRecording(ctx context.Context, volume, id string) (string, bool) {
	if r == nil {
		return "", false
	}
	// Runner 锁仅用来取得当前写者入口，TF I/O 等待必须在锁外。
	// job 在发送请求之间可能退出或被新录制设置替换。
	r.mu.Lock()
	port := r.deletion
	r.mu.Unlock()
	if port == nil {
		return "", false
	}
	// 请求发送前检查生命周期与原端口关闭。
	// 发送已经成功时必须等待原端口的结果，避免同时从另一路重复改变媒体。
	req := deleteRequest{ctx: ctx, volume: volume, id: id, result: make(chan string, 1)}
	select {
	case <-ctx.Done():
		return "IO_ERROR", true
	case <-port.done:
		return "", false
	case port.requests <- req:
	}
	// 交接成功后只等待原写者。取消时由设备任务重启后重新核对介质。
	select {
	case <-ctx.Done():
		return "IO_ERROR", true
	// 这里得到单次磁盘事实，与随后向平台确认互相独立。
	case code := <-req.result:
		return code, true
	}
}

// deleteWithoutRecorder 先校验卷再取得写锁，错卷不会触发任何恢复副作用。
// 一轮共用一次 Store，全历史恢复的成本不随该轮 ID 数量重复。
func deleteWithoutRecorder(ctx context.Context, options Options, volume string, ids []string, yield func(string) bool) {
	// 冷路径使用已经挂载的目录，不创建新的介质、分区或挂载点。
	// 回收实际空间允许使用挂载正常的满卷。
	// 对确认范围之外的目录不会取得写入权限。
	code := "STORAGE_UNAVAILABLE"
	if ctx.Err() == nil {
		dir, err := storage.OpenDeletionDirectory(options.Storage)
		if err == nil {
			// 在 Store 恢复前核对固定目录真实 FAT 卷。
			// 选错卷时不能让初始化正常恢复流程影响不相关的介质。
			switch {
			case dir.VolumeID() == "":
			case !strings.EqualFold(dir.VolumeID(), volume):
				code = "VOLUME_MISMATCH"
			default:
				// 已恢复的同一挂载可以直接开始本批，首次打开仍受任务上下文约束。
				options.recoveryContext = ctx
				store, err := openDeletionStore(dir, options)
				if err == nil {
					// 执行权覆盖整批，结果提交后的索引供后续命令和回放使用。
					for _, id := range ids {
						if !yield(store.deleteRecording(ctx, volume, id)) {
							break
						}
					}
					// 故障 Store 由 Park 关闭，下次恢复会先处理已提交的墓碑。
					if err := options.Standby.Park(store); err != nil {
						slog.Warn("recording deletion store release failed", "error", err)
					}
					return
				}
				// 锁冲突意味着有另一代正规写者正在启动或退出。
				// 恢复错误保留磁盘证据，不能假设目标已经不存在。
				code = "IO_ERROR"
				if errors.Is(err, unix.EWOULDBLOCK) {
					code = "BUSY"
				}
			}
			_ = dir.Close()
		}
	}
	// 一次卷或恢复错误可以影响多项目标，逐项生成结果供平台准确统计。
	for range ids {
		if !yield(code) {
			return
		}
	}
}

// openDeletionStore 接管已核对卷号的目录。匹配时借用原写者，否则按当前挂载恢复。
// 成功后本函数接管 dir；失败时仍由调用方关闭 dir。
func openDeletionStore(dir directory, options Options) (*Store, error) {
	start := time.Now()
	store := options.Standby.take(options)
	if store != nil {
		if store.dir.Identity() == dir.Identity() && strings.EqualFold(store.dir.VolumeID(), dir.VolumeID()) {
			if err := dir.Close(); err != nil {
				slog.Warn("recording deletion probe directory close failed", "error", err)
			}
			slog.Info("recording deletion store ready", "reused", true, "elapsed_ms", time.Since(start).Milliseconds())
			return store, nil
		}
		closeParkedStore(store)
	}
	store, err := openStore(dir, options)
	if err == nil {
		slog.Info("recording deletion store ready", "reused", false, "elapsed_ms", time.Since(start).Milliseconds())
	}
	return store, err
}

// deleteRecording 只删除目标卷上属于同一已结束业务身份的物理成员。
// 未完成录像和索引冲突先整段失败，任何用户输入都不直接拼入路径。
func (s *Store) deleteRecording(ctx context.Context, volume, id string) string {
	// 失败的 Store 可能留有已提交墓碑，必须先重新打开恢复。
	// 取消发生后已完成结果仍是事实，未开启的目标保留原样。
	if ctx.Err() != nil || s.failed {
		return "IO_ERROR"
	}
	// 容量方法先校验固定目录仍属于当前可见挂载，且文件系统允许写入。
	// 即使目标不在索引，也先核实本次卷与目录范围。
	// 卷标签未知和设备号相同不构成同一卷证明。
	if _, _, err := s.dir.Capacity(); err != nil || s.dir.VolumeID() == "" {
		return "STORAGE_UNAVAILABLE"
	}
	if !strings.EqualFold(s.dir.VolumeID(), volume) {
		return "VOLUME_MISMATCH"
	}
	// 活动事件可能已经轮转若干已完成的物理成员，但整个逻辑事件仍进行中。
	// 全时文件当前身份也不能因暂时出现在目录索引而被回收。
	if s.eventID == id || s.file != nil && s.index.RecordingID == id {
		return "RECORDING_ACTIVE"
	}
	// 在内存中选择已恢复历史的摘要，不逐条读取不相关的媒体索引。
	// 复制目标摘要后才允许循环更新原历史切片。
	// 共享检测事件可关联多个录像，但每份物理媒体索引只代表一个逻辑录像。
	var clips []closedClip
	for _, clip := range s.history {
		if clip.logical == id {
			clips = append(clips, clip)
		}
	}
	// 先核实全部成员再修改目录。连续录像重号时不能猜测应当删除哪个文件。
	for _, clip := range clips {
		// 在写锁保护下逐个重新核对当前索引，未读完之前不开始删除。
		// 全时录像具有独一份物理文件，重号表示历史身份冲突。
		index, err := readIndex(s.dir, clip.id)
		if err != nil || !index.Complete || index.RecordingID != id || len(clips) > 1 && index.Mode != "events" {
			return "IO_ERROR"
		}
		// 临时联调期间允许没有原卷号的旧索引参与删除。
		// 目标卡仍由入口的实际卷检查固定。联调后恢复索引卷号核对。
	}
	// 历史已在写锁下从同一卷核对。缺项可能已被循环回收或上轮已完成。
	for _, clip := range clips {
		if ctx.Err() != nil {
			return "IO_ERROR"
		}
		// 后续成员发生 I/O 错误时此前已同步的变化仍保留。
		// 原写者退出后由目录恢复处理已登记的墓碑，以便相同请求幂等重试。
		if err := s.deleteRecordingClip(clip); err != nil {
			s.failed = true // 让同一写者退出，由开卡恢复接手已落盘的墓碑。
			return "IO_ERROR"
		}
	}
	return ""
}

// deleteRecordingClip 复用循环回收的事务。墓碑提交后撤销回放寻址，最后回收计费。
func (s *Store) deleteRecordingClip(clip closedClip) error {
	// 串行化捕获封面时重读索引到发布图片的窗口。
	// 删除后迟到抓图必须根据可见索引重新检查实际归属。
	// 已经形成的独立事件发件箱仍遵守其原有确认机制。
	s.catalog.coverCommit.Lock()
	defer s.catalog.coverCommit.Unlock()
	// 先撤销正式索引并提交墓碑，新的读取不应取得已进入删除的文件。
	// 同步完成后才能删除实际字节，断电恢复据此继续尚未完成的步骤。
	if err := s.dir.Rename(clip.id+".idx", clip.id+".deleting", false); err != nil {
		return err
	}
	if err := s.dir.Sync(); err != nil {
		return err
	}
	// 失效对应挂载代际的热寻址条目，其它逻辑录像保持有效。
	// 正在运行的读取者下次核对索引时看到删除状态。
	s.catalog.forgetPath(s.dir.Identity(), clip.logical, clip.id)
	if err := s.removeTombstone(clip.id); err != nil {
		return err
	}
	// 历史与配额只在一个成员完成持久提交后扣减。
	// 清除切片尾部引用，复用旧容量不会长期持有已删对象。
	for i, old := range s.history {
		if old.id == clip.id {
			copy(s.history[i:], s.history[i+1:])
			s.history[len(s.history)-1] = closedClip{}
			s.history = s.history[:len(s.history)-1]
			break
		}
	}
	s.used -= clip.bytes
	s.historyChanges++
	return nil
}
