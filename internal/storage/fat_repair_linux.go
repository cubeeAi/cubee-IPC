// 开机自检沿用当前已登记卡配置和唯一存储介质的约束。
// 检查与网络和录像写入解耦，摄像头关闭时也可准备回看所需的介质。
// 只有启动检查能建立 FAT 修复事务，格式化验证仍使用原有挂载入口。
// 先只读判定健康状态，再为可能写入的操作获取块设备排他权限。
// 断电日志位于设备控制状态旁，格式仅服务于未完成的同卷修复。
// 写前和写后的校验基于实际卡内容，旧成功记录不作为新一轮写入许可。
package storage

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"os"
	"path/filepath"
	"slices"
	"time"

	"golang.org/x/sys/unix"
)

const fatJournalLimit = 768 * 1024

// StartupCheck 串行化启动观察者和录像工作者的准备事务。
// 已判定需要人工处理的同一张卡在本次插入期间不反复全扫。
type StartupCheck struct {
	// path 位于设备持久化控制目录，登记卷未挂载时也可读写。
	// gate 是可取消的单槽工作许可，不依赖观察者和录像工作者的启动次序。
	// blocked 和 failure 只在持有该槽时访问，阻止同一异常介质频繁全扫。
	// 启动实例与设备根上下文同生命周期，重启不会延用内存中的拒绝结果。
	path    string
	gate    chan struct{}
	blocked MountIdentity
	failure error
}

// NewStartupCheck 使用卡外持久目录保存未完成修复的元数据。
func NewStartupCheck(path string) *StartupCheck {
	return &StartupCheck{path: path, gate: make(chan struct{}, 1)}
}

// Prepare 复用正常挂载检查，仅在登记卡尚未挂载时运行启动检查。
func (s *StartupCheck) Prepare(ctx context.Context, options Options, identity MountIdentity) (bool, error) {
	// 等待前一个持有者退出时可响应请求取消。
	// 内核 I/O 尚未返回时不会另起事务，即使请求超时也保留单写者。
	// 普通挂载成功或确认缺卡后清除旧原因，后续观测按实际介质刷新。
	// 对已挂载可写卷直接复用原有约束，运行时不打开块设备写描述符。
	select {
	case s.gate <- struct{}{}:
		defer func() { <-s.gate }()
	case <-ctx.Done():
		return false, ctx.Err()
	}
	mounted, err := prepare(ctx, options, identity, s.check)
	if errors.Is(err, os.ErrNotExist) || err == nil {
		s.blocked, s.failure = MountIdentity{}, nil
	}
	return mounted, err
}

// check 在读写候选之前检查快速标记。需要修复或恢复事务时，以 O_EXCL
// 锚定同一块设备，拒绝本进程或另一挂载命名空间已占用的卷。
func (s *StartupCheck) check(parent context.Context, options Options, identity MountIdentity, partition *os.File, device uint64) error {
	// 检查回调已通过内核设备身份校验，缓存无法给不同的卡制造匹配。
	// 短路已经确认的问题是为了避免同一坏卡继续全量扫描。
	// 正常可写挂载无需此回调，观察者直接使用当前内核事实。
	if s.blocked == identity && s.failure != nil {
		return s.failure
	}
	// 扫描时间预算覆盖两次全扫，控制与观看无需等待这段 I/O。
	// 父上下文取消属于工作者回收，不将它记作介质损坏或永久拒绝。
	// 若是自检自身耗尽预算，报告固定原因并保留实际卡状态供人工处理。
	// 错误缓存是内存状态。经观察确认为缺卡后允许同一登记卡重新检查。
	ctx, cancel := context.WithTimeout(parent, 2*time.Minute)
	defer cancel()
	err := s.checkCard(ctx, options, identity, partition, device)
	if errors.Is(err, context.DeadlineExceeded) && parent.Err() == nil {
		err = &FATCheckError{Reason: "fat_check_timed_out", Err: err}
	}
	// 只缓存有明确原因的检查结果，挂载竞争等临时错误仍可以重试。
	// 本地可记录安全的错误链，普通遥测只用固定的原因码。
	// 错误缓存由 gate 保护，观察者不读取后台尚未写完的状态。
	var failure *FATCheckError
	if errors.As(err, &failure) {
		s.blocked, s.failure = identity, err
		slog.Warn("recording FAT auto repair blocked", "reason", failure.Reason, "error", err)
	}
	return err
}

// checkCard 边界内的每个写入都使用同一排他描述符。打开写描述符后重新核对身份与
// 文件系统标记，防止检查期间换卡或者向另一个挂载正在使用的 FAT 卷写入。
func (s *StartupCheck) checkCard(ctx context.Context, options Options, identity MountIdentity, partition *os.File, device uint64) (result error) {
	// 备份不能写到需要修复的卷。此处以设备既有控制状态路径锚定卡外位置。
	// 先检查有无未结束事务，再决定是否走健康快检。
	// 否则上次掉电如果恰好已经写入清洁位，可能把仍需验证的卷直接挂载。
	// 读取日志失败要明确阻止继续准备，不能把不可读记录当成未开始。
	if filepath.Clean(s.path) != s.path || !filepath.IsAbs(s.path) ||
		s.path == options.MountPoint || beneath(s.path, options.MountPoint) {
		return fatFailure("fat_repair_backup_unavailable")
	}
	pending, err := loadFATJournal(s.path)
	if err != nil {
		return &FATCheckError{Reason: "fat_repair_backup_unavailable", Err: err}
	}
	// 常见路径只读固定头部，无需打开写句柄或查看目录内容。
	// 有持久日志意味着先前可能已开始写入，仍须判定实际扇区状态。
	// 快检通过后由外层再核对身份和挂载点，然后才能正常挂载。
	if pending == nil {
		h, err := inspectFATHeader(ctx, partition, identity)
		if err != nil || !h.dirty {
			return err
		}
	}
	// O_EXCL 由内核阻止已挂载的块设备并发裸写。
	// 只读描述符通过验证只代表检查目标，读写前须确认重新打开的是同一设备。
	// 打开期间不能依赖用户可变的路径或分区号推断卡身份。
	// 外部装置等在验证后已经占用卷时交回普通准备流程处理竞争。
	fd, err := unix.Open(options.Device, unix.O_RDWR|unix.O_EXCL|unix.O_CLOEXEC|unix.O_NOFOLLOW|unix.O_NONBLOCK, 0)
	if err != nil {
		// 已并发挂载时允许上层稍后复查，不记为卡损坏。
		if errors.Is(err, unix.EBUSY) {
			return fmt.Errorf("recording partition busy during FAT check: %w", err)
		}
		return &FATCheckError{Reason: "fat_repair_write_unavailable", Err: err}
	}
	disk := os.NewFile(uintptr(fd), options.Device)
	defer func() { result = errors.Join(result, disk.Close()) }()
	// 内核设备号与文件类型用刚打开的描述符检查，不信任路径元数据。
	// 原先的 CID、分区边界及卷序列全部仍需匹配。
	// 即使分区节点下次启动得到相同编号也不能继承另一个卷的写授权。
	// 本函数拥有设备描述符直到所有读写完成，关闭后才允许正常挂载。
	var stat unix.Stat_t
	if err = unix.Fstat(fd, &stat); err != nil || stat.Mode&unix.S_IFMT != unix.S_IFBLK || uint64(stat.Rdev) != device {
		return &FATCheckError{Reason: "fat_device_changed", Err: err}
	}
	if err = verifyCardIdentity(disk, options, identity, device); err != nil {
		return &FATCheckError{Reason: "fat_device_changed", Err: err}
	}
	return s.repair(ctx, disk, identity, pending)
}

// fatJournal 保留分区登记身份和整扇区的原始值/计划值。只有完成复查才删除。
type fatJournal struct {
	// Identity 同时绑定 CID、容量和卷序列，换卡不会继承旧修复授权。
	// Patches 按验证后的提交顺序存放整扇区，便于续接和回读。
	// 结构不存挂载路径、用户媒体数据或采集状态。
	Identity MountIdentity
	Patches  []fatPatch
}

// loadFATJournal 限制日志大小和扇区数量，避免损坏的卡外文件驱动越界读写。
func loadFATJournal(path string) (*fatJournal, error) {
	f, err := os.Open(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	defer f.Close()
	// 普通读取失败包括权限异常或损坏，因此只有不存在才代表无待处理任务。
	// 读取上限覆盖最坏的 JSON 扇区编码，而非由介质声明决定内存规模。
	// 日志中只含分区身份和受限的元数据字节，不保存录像数据。
	// 如果格式不能解析，则保留现场，既不采用日志也不写回默认状态。
	data, err := io.ReadAll(io.LimitReader(f, fatJournalLimit+1))
	if err != nil {
		return nil, err
	}
	// 空计划没有事务意义，也无从判断曾写过哪些值。
	// 每个字节最多四个字符的最坏 JSON 编码受记录数和文件长度双重限制。
	// 恢复只依赖边界内的正式记录和当前介质，不使用进程中的旧引用。
	var j fatJournal
	if len(data) > fatJournalLimit || json.Unmarshal(data, &j) != nil ||
		len(j.Patches) == 0 || len(j.Patches) > fatMaxPatches {
		return nil, errors.New("invalid FAT repair journal")
	}
	return &j, nil
}

// saveFATJournal 先同步临时文件，再原子发布并同步卡外目录。
// FAT 的首次扇区写入必须晚于备份的持久提交。
func saveFATJournal(path string, j *fatJournal) error {
	dir := filepath.Dir(path)
	// 临时文件的缺省权限是 0600，创建在最终文件同目录以便原子替换。
	// 当同步或重命名失败时，仅清理本次临时文件。
	// 恢复前只认可已同步到磁盘目录的正式日志文件。
	// 成功修复删除日志之前，断电均能重新读取原值与目标值。
	f, err := os.CreateTemp(dir, ".cubee-fat-repair-*")
	if err != nil {
		return err
	}
	defer os.Remove(f.Name())
	// 临时文件先写完并同步，避免进程中断把已保存的备份替换成半段 JSON。
	// 关闭时还能捕获普通写入未及时反馈的错误。
	// 父目录成功同步之后才拥有发生断电时可查找的副本。
	err = json.NewEncoder(f).Encode(j)
	if err == nil {
		err = f.Sync()
	}
	if err = errors.Join(err, f.Close()); err != nil {
		return err
	}
	if err = os.Rename(f.Name(), path); err != nil {
		return err
	}
	return syncFATJournalDir(path)
}

// syncFATJournalDir 确保发布或删除日志可以跨突然断电恢复。
func syncFATJournalDir(path string) error {
	// 同步的对象是卡外事务目录，保证重命名后的路径可以跨重启查找。
	// 删除事务也要同步目录，避免完成后正常挂载又拾取过时日志。
	// 不依靠卷内任何路径承载这一步。
	dir, err := os.Open(filepath.Dir(path))
	if err != nil {
		return err
	}
	return errors.Join(dir.Sync(), dir.Close())
}

// fatOriginalView 只覆盖本次日志中的原始扇区，以便在补写前根据实际目录
// 和原始 FAT 重新推导同一份计划。
type fatOriginalView struct {
	io.ReaderAt
	original map[uint32][fatSectorSize]byte
}

// ReadAt 先要求整段数据从真实卡读成功，覆盖仅用于还原已认可的扇区。
// 其余区段直接使用实际数据，目录和非补丁位置若发生变化仍参与二次检查。
// 原始视图不提供写接口，无法被传到提交阶段写回设备。
// 跨扇区的窗口也逐段使用正确起点，避免误叠加到相邻簇项上。
func (v fatOriginalView) ReadAt(b []byte, off int64) (int, error) {
	n, err := v.ReaderAt.ReadAt(b, off)
	if err != nil {
		return n, err
	}
	// 读取窗口可能从扇区中间开始，先按偏移算出当次片段长度。
	// 不在计划内的区域直接取真实卷数据，覆盖原值不扩大磁盘读取范围。
	// 片段按字节向前推进，保留真实 ReaderAt 的返回量。
	for p := 0; p < n; {
		address := off + int64(p)
		skip := int(address % fatSectorSize)
		count := min(n-p, fatSectorSize-skip)
		if sector, ok := v.original[uint32(address/fatSectorSize)]; ok {
			copy(b[p:p+count], sector[skip:skip+count])
		}
		p += count
	}
	return n, nil
}

// resumeFATPlan 比较卡身份和每个扇区的实值。遇到撕裂写或外部修改即停止。
// 即使所有扇区看似匹配，也必须重新扫描，确认日志仍只影响安全元数据。
func resumeFATPlan(ctx context.Context, disk io.ReaderAt, identity MountIdentity, pending *fatJournal) (fatOriginalView, error) {
	view := fatOriginalView{disk, make(map[uint32][fatSectorSize]byte, len(pending.Patches))}
	// 设备节点名未变时仍可能已换卡或格式化，因此必须先确认完整登记身份。
	// 待恢复日志只能在其绑定的卷继续生效，不根据当前路径临时改写。
	// 不同身份的日志保持原状以供排查。
	if pending.Identity != identity {
		return view, fatFailure("fat_repair_card_changed")
	}
	// 恢复中的每个原值必须可与现在的扇区状态参照。
	// 不允许相同位置在日志内有两个互相冲突的版本。
	// 位置受已重新核实的分区长度约束，先验限制不取代后续重新生成计划。
	// 任何一个扇区不匹配都可能是撕裂写或外部修复，宁可保留备份供人工检查。
	var current [fatSectorSize]byte
	for _, patch := range pending.Patches {
		if _, found := view.original[patch.Sector]; found || uint64(patch.Sector) >= identity.Sectors {
			return view, fatFailure("fat_repair_backup_invalid")
		}
		if err := readFATAt(ctx, disk, current[:], int64(patch.Sector)*fatSectorSize); err != nil {
			return view, err
		}
		if current != patch.Before && current != patch.After {
			return view, fatFailure("fat_repair_sector_changed")
		}
		view.original[patch.Sector] = patch.Before
	}
	return view, nil
}

// fatRepairDisk 支持设备扇区读写和持久同步，测试可使用稀疏 FAT32 镜像。
type fatRepairDisk interface {
	io.ReaderAt
	io.WriterAt
	Sync() error
}

// repair 在任何磁盘写入前核对整个方案，完成后再次读取已写扇区和完整检查结果。
// 写入后即使中途失败，也保留卡外备份供下次启动安全续接。
func (s *StartupCheck) repair(ctx context.Context, disk fatRepairDisk, identity MountIdentity, pending *fatJournal) error {
	// 新事务以实际卡为只读计划来源，恢复事务以真实卡加原值覆盖为来源。
	// 两条路径统一验证头部和所有权，使恢复也执行与首次写入相同的规则。
	// 正常关机留下干净标志时，健康路径不扫描目录或读取全部 FAT。
	// 所有实际写入都发生在计划生成及备份成功之后。
	var source io.ReaderAt = disk
	if pending != nil {
		view, err := resumeFATPlan(ctx, disk, identity, pending)
		if err != nil {
			return err
		}
		source = view
	}
	header, err := inspectFATHeader(ctx, source, identity)
	if err != nil {
		return err
	}
	// 没有异常标记也没有事务时无需全扫。
	// 有未完成记录时，即使当前标志已经变干净，也要从原始视图验证先前计划。
	// 这覆盖了已完成主引导写入但尚未来得及确认整个结果的掉电场景。
	if !header.dirty && pending == nil {
		return nil
	}
	patches, err := planFATRepair(ctx, source, header)
	if err != nil {
		return err
	}
	// 无计划且没有前次事务表示完整扫描未发现需要更新的状态。
	// 已经有备份的场景必须精确匹配原计划，不认为空计划可以丢弃备份。
	// 任何文件影响已在计划前报告，未生成补丁绝不能用于模拟执行成功。
	if pending == nil && len(patches) == 0 {
		return nil
	}
	if err = ctx.Err(); err != nil {
		return err
	}
	// 计划再验证包括补丁顺序、原值和最终值，任何区别都不猜测如何合并。
	// 保存成功但写前取消留下日志，下一次启动可用同一原值重新推导。
	// 计划只存在于卡外文件和当前进程，用户在 TF 卡放同名文件不会被加载。
	// 唯一介质工作者在同步与验证完成前不会发布可用状态。
	if pending == nil {
		if err = saveFATJournal(s.path, &fatJournal{identity, patches}); err != nil {
			return &FATCheckError{Reason: "fat_repair_backup_unavailable", Err: err}
		}
	} else if !slices.Equal(pending.Patches, patches) {
		return fatFailure("fat_repair_plan_changed")
	}
	// 备份落盘期间仍可以取消；进入写阶段后保留事务完整性。
	if err = ctx.Err(); err != nil {
		return err
	}
	if err = writeFATPlan(disk, patches); err != nil {
		return err
	}
	// 回读实际修复后的头部，不能取修复计划内的预计数据代替观察。
	// 第二次全扫确认此刻没有剩余的元数据修复，也没有文件链异常。
	// 核对完成前的断电或 I/O 错误保留日志，普通挂载不得越过待验证状态。
	// 仅验证通过并同步日志删除后才允许上层尝试挂载。
	header, err = inspectFATHeader(ctx, disk, identity)
	if err != nil {
		return err
	}
	remaining, err := planFATRepair(ctx, disk, header)
	if err != nil {
		return err
	}
	if header.dirty || len(remaining) != 0 {
		return fatFailure("fat_repair_verify_failed")
	}
	// 只有写回、逐项回读和完整扫描都通过才允许清理。
	// 只删除卡外固定路径中的已结束记录，不处置 TF 卡内容。
	// 清理或目录同步失败阻止本轮挂载，以便后续检查真实事务状态。
	if err = os.Remove(s.path); err == nil {
		err = syncFATJournalDir(s.path)
	}
	if err != nil {
		return &FATCheckError{Reason: "fat_repair_backup_unavailable", Err: err}
	}
	slog.Info("recording FAT auto repair verified", "volume_id", identity.VolumeID, "sectors", len(patches))
	return nil
}

// writeFATPlan 二次核对原值，整扇区写入后同步并逐项回读。主引导脏标记
// 排在最后，避免普通检查在其它修复仍未落盘时把卷视作清洁。
func writeFATPlan(disk fatRepairDisk, patches []fatPatch) error {
	// 提交面对可能已经写过一部分的介质，每个位置按原值、目标值或冲突区分。
	// 已是目标值的扇区跳过，以保持重启续接幂等。
	// 单扇区写入失败后仍保留原始备份，避免盲目继续写后续扇区。
	// 主引导在计划末尾，切换清洁标记前同步此前 FAT 更新。
	// 结束时硬件同步和逐项读取均通过才返回，保持成功状态与真实磁盘一致。
	var current [fatSectorSize]byte
	for _, p := range patches {
		offset := int64(p.Sector) * fatSectorSize
		if err := readFATAt(context.Background(), disk, current[:], offset); err != nil {
			return err
		}
		// 续接已完成的扇区不用重复刷卡，只有原值匹配时才写入。
		// 另一种值代表已出现未知修改或撕裂写，必须留下日志和原卡可供确认。
		// 保护按整扇区比较，同时涵盖不准备主动改变的周围字节。
		if current == p.After {
			continue
		}
		if current != p.Before {
			return fatFailure("fat_repair_sector_changed")
		}
		if p.Sector == 0 {
			if err := disk.Sync(); err != nil {
				return &FATCheckError{Reason: "fat_io_error", Err: err}
			}
		}
		if n, err := disk.WriteAt(p.After[:], offset); err != nil || n != fatSectorSize {
			return &FATCheckError{Reason: "fat_io_error", Err: errors.Join(err, io.ErrShortWrite)}
		}
	}
	// 有或没有主引导补丁都必须同步 FAT 及计数扇区。
	// 每个位置的最终字节需要从设备回读，不能用提交内存中的值替代。
	// 读回的确认与随后第二次所有权扫描是互补的验证。
	if err := disk.Sync(); err != nil {
		return &FATCheckError{Reason: "fat_io_error", Err: err}
	}
	for _, p := range patches {
		if err := readFATAt(context.Background(), disk, current[:], int64(p.Sector)*fatSectorSize); err != nil {
			return err
		}
		if current != p.After {
			return fatFailure("fat_repair_verify_failed")
		}
	}
	return nil
}
