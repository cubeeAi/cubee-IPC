// 启动快检只根据介质上的状态标记决定是否扫描，不以挂载成功代替一致性判断。
// 脏卷路径分为目录遍历和 FAT 顺序扫描。前者核对每个发布的数据范围，后者统计实际余量。
// 文件媒体区在这两阶段均不读取，用户文件名不会传出检查器。
// 计划阶段没有写描述符依赖，发现晚到的异常时丢弃内存中的全部修改。
// 录像文件的原始簇链和文件名始终由现有目录决定，快检不会创建替代索引。
// 双 FAT 的任一副本存在歧义时整卷保留现场，不能仅凭副本序号挑选。
// 现有格式化器和 Linux vfAT 使用 512 字节逻辑扇区及 FAT32 镜像布局。
// 已登记的 CID 与分区边界由调用者核对，BPB 校验不能替代这层设备身份。
package storage

import (
	"bytes"
	"context"
	"encoding/binary"
	"io"
)

const (
	fatSectorSize = 512
	// 簇指针只有低 28 位有效，不能把 FAT 表项的高四位混成地址。
	// FAT32 将 0x0ffffff8 及更大的值留给链尾，坏簇使用独立的前一个值。
	// 录制卷的启动状态同时涉及 Linux 的卷头状态位和 FAT 规范的保留项标记。
	fatMask        = 0x0fffffff
	fatEnd         = 0x0ffffff8
	fatBad         = 0x0ffffff7
	fatClean       = 1 << 27
	fatNoIOError   = 1 << 26
	fatBootDirty   = 1
	fatWindow      = 128 * 1024
	fatMaxClusters = 32 * 1024 * 1024 // 所有权位图最多占用 4 MiB。
	fatMaxPatches  = 128              // 卡外日志只保存受限数量的元数据扇区。
)

// FATCheckError 携带固定的上报原因；错误详情不包含录像名称或卡内容。
type FATCheckError struct {
	// Reason 用在普通存储属性中，必须与容量或挂载状态分开理解。
	// Err 供日志保留系统错误链。调用者在序列化前只选择 Reason 字段。
	// 修复结果中没有用户媒体内容，也不将失败伪装为授权执行格式化。
	Reason string
	Err    error
}

// Error 保留诊断原因和可选的系统调用错误。
func (e *FATCheckError) Error() string {
	if e.Err != nil {
		return e.Reason + ": " + e.Err.Error()
	}
	return e.Reason
}

// Unwrap 保留 I/O 与上下文错误的判断能力。
func (e *FATCheckError) Unwrap() error { return e.Err }

// fatFailure 生成不含底层 I/O 错误的检查结果。
func fatFailure(reason string) error { return &FATCheckError{Reason: reason} }

// fatLayout 的地址均由校验过的 BPB 计算，扇区偏移相对于分区。
type fatLayout struct {
	// sectors 是已与内核分区核对的总扇区数，dataStart 排除引导和所有 FAT。
	// clusters 不含编号 0 和 1，根目录的编号来自 BPB。
	// copies 可以为一或二，仅支持所有副本同步有效的布局。
	// info 和 backup 是保留区槽位，特定哨兵表示不存在。
	sectors, reserved, fatSectors, dataStart uint32
	clusters, root, clusterSectors           uint32
	copies, info, backup                     uint32
}

// fatPatch 记录整扇区的两种状态，重启可辨别该扇区是否已经提交。
type fatPatch struct {
	// Sector 不是包含分区表的整卡 LBA，不能直接用于整卡读写。
	// Before 记录保护性回读所需的完整块，包括未改动的保留字节。
	// After 是扫描确认的目标块。预期值和原值不同才有必要记录补丁。
	Sector uint32
	Before [fatSectorSize]byte
	After  [fatSectorSize]byte
}

// fatGeometry 校验簇号与 FAT 容量，拒绝不能证明几何的卷。
func fatGeometry(boot []byte) (fatLayout, error) {
	// BPB 的相对位置使用逻辑扇区，已由身份检查确认与分区设备单位一致。
	// FSInfo 位置与引导备份不得落在 FAT 或文件区，避免把计数计划写入目录。
	// 镜像被禁用时无法把不活动副本当作等价表，本实现报告不支持。
	// 用 64 位中间值计算保留区和 FAT 长度，保证 ARM 的地址范围与主机测试一致。
	le := binary.LittleEndian
	b := fatLayout{
		sectors: le.Uint32(boot[32:36]), reserved: uint32(le.Uint16(boot[14:16])),
		fatSectors: le.Uint32(boot[36:40]), copies: uint32(boot[16]),
		root: le.Uint32(boot[44:48]), clusterSectors: uint32(boot[13]),
		info: uint32(le.Uint16(boot[48:50])), backup: uint32(le.Uint16(boot[50:52])),
	}
	start := uint64(b.reserved) + uint64(b.fatSectors)*uint64(b.copies)
	if b.clusterSectors == 0 || b.fatSectors == 0 || b.copies < 1 || b.copies > 2 ||
		start >= uint64(b.sectors) || le.Uint16(boot[40:42]) != 0 ||
		(b.info != 0xffff && (b.info == 0 || b.info >= b.reserved)) ||
		(b.backup != 0 && b.backup != 0xffff && (b.backup >= b.reserved || b.backup == b.info)) {
		return b, fatFailure("fat_metadata_unsupported")
	}
	// 元数据之后必须容纳 FAT32 所规定的最小簇数。
	// 最后不足一簇的扇区不映射到文件，所有权表覆盖的是实际可用簇号。
	// FAT 填充区由格式化器对齐，检查不将任意填充内容解释成录像分配。
	// 根簇必须落在数据区，目录遍历不推断缺损卷的根位置。
	b.dataStart = uint32(start)
	b.clusters = (b.sectors - b.dataStart) / b.clusterSectors
	if b.clusters < 65525 || b.clusters > fatMask-16 ||
		uint64(b.clusters+2)*4 > uint64(b.fatSectors)*fatSectorSize || !b.valid(b.root) {
		return b, fatFailure("fat_metadata_invalid")
	}
	return b, nil
}

// valid 仅接受可以映射到分区数据区的簇号。
func (b fatLayout) valid(cluster uint32) bool { return cluster >= 2 && cluster < b.clusters+2 }

// readFATAt 在每次设备读取前检查取消，介质错误独立上报。
func readFATAt(ctx context.Context, disk io.ReaderAt, data []byte, off int64) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	// 同步 ReadAt 进入内核后由存储驱动控制，取消只阻止下一次读取。
	// 错误包含系统调用语义供本地运维诊断，属性上报只取固定原因。
	// 成功读取的缓冲区仍属于当前工作者，不跨阶段持有调用方引用。
	if _, err := disk.ReadAt(data, off); err != nil {
		return &FATCheckError{Reason: "fat_io_error", Err: err}
	}
	return nil
}

// fatHeader 是快速检查所需的少量扇区。卷标签和序列不属于修复对象。
type fatHeader struct {
	layout     fatLayout
	boot, info [fatSectorSize]byte
	head       [2][fatSectorSize]byte
	dirty      bool
}

// inspectFATHeader 检查 Linux 的引导扇区脏标记、FAT 头和 FSInfo。
// 备份引导只允许状态字节不同；无法确认几何时不推测修复。
func inspectFATHeader(ctx context.Context, disk io.ReaderAt, identity MountIdentity) (fatHeader, error) {
	var h fatHeader
	if err := readFATAt(ctx, disk, h.boot[:], 0); err != nil {
		return h, err
	}
	// 检查可用于已有排他设备描述符，也可用于重启日志的原始映像。
	// 两种读视图都要重新验证 FAT32 卷序列和分区长度。
	// 卷标和物模型使用的卷序列分别属于已登记数据，自动修复不重写。
	// 所有后续相对扇区读写都保持在这次确认的分区范围内。
	if err := verifyFAT32Identity(h.boot[:], identity); err != nil {
		return h, &FATCheckError{Reason: "fat_metadata_invalid", Err: err}
	}
	b, err := fatGeometry(h.boot[:])
	if err != nil {
		return h, err
	}
	h.layout = b
	h.dirty = h.boot[65]&fatBootDirty != 0
	// FSInfo 是缓存而不是簇所有权证据。0xffffffff 表示未知，内核可重算。
	// 明显越界的已知计数可以触发全扫，但只能以实际 FAT 和目录扫描结果更新。
	// 主 FSInfo 缺少签名时不从备用位置猜测替换数据。
	// 其它字段包括分配提示。修复只更新计数，提示与保留字节按原扇区保留。
	if b.info != 0xffff {
		if err = readFATAt(ctx, disk, h.info[:], int64(b.info)*fatSectorSize); err != nil {
			return h, err
		}
		le := binary.LittleEndian
		if le.Uint32(h.info[0:4]) != 0x41615252 || le.Uint32(h.info[484:488]) != 0x61417272 ||
			le.Uint32(h.info[508:512]) != 0xaa550000 {
			return h, fatFailure("fat_metadata_invalid")
		}
		free := le.Uint32(h.info[488:492])
		h.dirty = h.dirty || (free != 0xffffffff && free > b.clusters)
	}
	// Linux 在主引导设置当前挂载状态。备份中的旧状态不代表几何分叉。
	// 比较的是 BPB、卷身份、标签和签名，引导加载代码不参与录像读写。
	// 备份不存在的合法布局不创建新的保留扇区或搬动元数据。
	// 一旦两份几何不一致，尤其是起始簇或 FAT 长度，不能安全猜测真实目录。
	if b.backup != 0 && b.backup != 0xffff {
		var backup [fatSectorSize]byte
		if err = readFATAt(ctx, disk, backup[:], int64(b.backup)*fatSectorSize); err != nil {
			return h, err
		}
		if !bytes.Equal(h.boot[11:65], backup[11:65]) || !bytes.Equal(h.boot[66:90], backup[66:90]) ||
			backup[510] != 0x55 || backup[511] != 0xaa {
			return h, fatFailure("fat_boot_copies_differ")
		}
	}
	// 簇 0、1 是 FAT 保留项，处理时不套用普通文件链的终止值判断。
	// 簇 1 的读写错误位取反表示硬件错误，清洁位取反表示异常退出。
	// 当前健康卷每个副本只读首扇区。真正的文件所有权验证留给带异常标记的卷。
	// 对比首扇区也能发现两份头部中的分配项冲突，出现冲突时保持原状。
	for i := uint32(0); i < b.copies; i++ {
		if err = readFATAt(ctx, disk, h.head[i][:], int64(b.reserved+i*b.fatSectors)*fatSectorSize); err != nil {
			return h, err
		}
		first := binary.LittleEndian.Uint32(h.head[i][:4]) & fatMask
		flags := binary.LittleEndian.Uint32(h.head[i][4:8]) & fatMask
		// 介质明确记录 I/O 错误时，恢复健康标记会掩盖真实硬件故障。
		// 即使几何和两份表一致也不能把这个标志归类为可清除的掉电脏状态。
		// FAT 头的其它保留位不符合预期时，本流程不替卷重写 FAT 初始项。
		if flags&fatNoIOError == 0 {
			return h, fatFailure("fat_io_error")
		}
		if first != 0x0fffff00|uint32(h.boot[21]) || flags&(fatClean-1) != fatClean-1 {
			return h, fatFailure("fat_metadata_invalid")
		}
		h.dirty = h.dirty || flags&fatClean == 0
	}
	// 快速检查不会在两个副本之间推断哪份目录信息更新。
	// 可识别的清洁位差异用全量核对判定，副本内容的其它分歧直接阻止写入。
	// 对比使用值副本，不原地改动头部基线，以免写计划丢失原始字节。
	if b.copies == 2 && !bytes.Equal(h.head[0][:], h.head[1][:]) {
		// 只允许簇 1 的清洁位不一致。全扫还会逐项核对两张表。
		a, z := h.head[0], h.head[1]
		a[7] |= 8
		z[7] |= 8
		if a != z {
			return h, fatFailure("fat_copies_differ")
		}
		h.dirty = true
	}
	return h, nil
}

// fatTable 缓存一个窗口，避免文件链遍历按簇发起磁盘读取。
type fatTable struct {
	disk  io.ReaderAt
	ctx   context.Context
	fat   fatLayout
	start uint32
	len   uint32
	buf   [fatWindow]byte
}

// entry 读取首张 FAT，第二张表在提交前由顺序扫描核对。
func (t *fatTable) entry(cluster uint32) (uint32, error) {
	// 每项是四字节且簇号已经受几何与所有权检查保护。
	// 缓存窗口对齐到扇区，重复读取短链时可复用同一段 FAT。
	// 记录值的高四位为保留位，解释簇链接时剥离，写计划中原样保留。
	// 随机小文件及长链均使用同一读取路径，不把整张 FAT 常驻设备内存。
	pos := cluster * 4
	// 第一次访问尚无窗口，末个窗口用实际 FAT 长度截断。
	// 同一窗口的半开区间不包含末端，保证不会跨缓存读四字节值。
	// 读偏移先提升到 64 位，支持超过 4 GiB 的真实分区。
	if pos < t.start || pos >= t.start+t.len {
		t.start = pos / fatWindow * fatWindow
		t.len = uint32(min(uint64(fatWindow), uint64(t.fat.fatSectors)*fatSectorSize-uint64(t.start)))
		if err := readFATAt(t.ctx, t.disk, t.buf[:t.len], int64(t.fat.reserved)*fatSectorSize+int64(t.start)); err != nil {
			return 0, err
		}
	}
	return binary.LittleEndian.Uint32(t.buf[pos-t.start:]) & fatMask, nil
}

// fatScan 用同一位图标记文件及目录的簇所有权。重复引用包含链环和文件共享簇，
// 两者均可能需要截断文件。目录只保留当前递归路径的缓冲。
type fatScan struct {
	table fatTable
	used  []uint64
}

// claim 登记当前簇，阻止重复引用和指向空闲、坏簇或越界地址的链。
func (s *fatScan) claim(cluster uint32, reason string) (uint32, error) {
	// 长而连续的视频链可在同一个 FAT 缓冲窗口遍历许多项。
	// 逐簇检查取消意图保证这种情况下也能尽快退出。
	// 在建立完整所有权集合之前不生成任何写入修复。
	if err := s.table.ctx.Err(); err != nil {
		return 0, err
	}
	if !s.table.fat.valid(cluster) {
		return 0, fatFailure(reason)
	}
	// 同一个簇被遍历两次时继续沿链会误把另一文件当作本文件的后续内容。
	// 位图不保存每簇的路径或所有者指针，遇到冲突无需决定保留谁。
	// 目录 self/parent 两种引用由专门校验处理，不进入所有权计数。
	// 发现任何重复引用后整次计划失败，之前登记的簇不产生写入。
	slot, bit := cluster/64, uint64(1)<<(cluster%64)
	if s.used[slot]&bit != 0 {
		return 0, fatFailure("fat_cluster_cross_link")
	}
	s.used[slot] |= bit
	next, err := s.table.entry(cluster)
	if err != nil {
		return 0, err
	}
	if next < fatEnd && !s.table.fat.valid(next) {
		return 0, fatFailure(reason)
	}
	return next, nil
}

// file 按文件记录长度校验整条链；链长不符时保留原状并上报。
func (s *fatScan) file(cluster, size uint32) error {
	// 末簇可能只有部分字节属于文件，其余仍属于该文件的分配空间。
	// 零长度文件可以没有数据簇；存在矛盾分配时不替已有目录项清理链。
	// 当终点提前出现会缺失录像数据，超长链则需要修改现有文件链。
	// 两种修法均超出自动操作范围，调用方用同一稳定原因提示需要处理。
	clusterBytes := uint64(s.table.fat.clusterSectors) * fatSectorSize
	count := (uint64(size) + clusterBytes - 1) / clusterBytes
	// 空文件链以 0 表示没有分配，非零起点可能来自中途提交或目录损坏。
	// 不把这类现存文件的簇调入孤簇回收路径。
	// 材料是否最终组成有效视频仍由原有录像恢复逻辑判断，不由 FAT 校验决定。
	if count == 0 && cluster != 0 {
		return fatFailure("fat_file_truncation_required")
	}
	for i := uint64(0); i < count; i++ {
		next, err := s.claim(cluster, "fat_file_truncation_required")
		if err != nil {
			return err
		}
		if (next >= fatEnd) != (i+1 == count) {
			return fatFailure("fat_file_truncation_required")
		}
		cluster = next
	}
	return nil
}

// directory 只读取目录簇。结束标记后的旧条目不再引用文件，但后续目录簇仍被保护。
// 深度上限约束损坏目录树，不用卡内路径打开任何本地文件。
func (s *fatScan) directory(cluster, parent uint32, depth int) error {
	if depth > 24 {
		return fatFailure("fat_check_limit")
	}
	b := s.table.fat
	// 每层目录独占一个簇缓冲，递归读取子目录时不会覆盖父项。
	// 目录链的遍历数量同时受卷簇数、全局所有权位图和取消意图约束。
	// 完整的 LFN 序列可能跨簇边界，名称关联状态随目录链持续。
	// 文件在目录中只有短项才拥有簇，长名槽中的 UTF-16 字段绝不能当作簇号。
	start := cluster
	buf := make([]byte, int(b.clusterSectors)*fatSectorSize)
	ended, first := false, true
	var name fatLongName
	for {
		next, err := s.claim(cluster, "fat_directory_repair_required")
		if err != nil {
			return err
		}
		// 0x00 表示当前及后续槽位从文件系统视角均不可达。
		// 继续标记已分配的目录链可以避免释放尚属于该目录的空间。
		// 尾部磁盘内容不再用于发现文件，避免复活旧目录项。
		// 若 LFN 序列在终止前没有正式短项，则该损坏需要人工检查。
		if !ended {
			sector := b.dataStart + (cluster-2)*b.clusterSectors
			if err = readFATAt(s.table.ctx, s.table.disk, buf, int64(sector)*fatSectorSize); err != nil {
				return err
			}
			// 子目录首簇必须包含正确的自指和父指。根目录在 FAT32 不要求这两个条目。
			// 错误的父指有时可由普通 fsck 改写，但不是此处可以自动重建的关系。
			// 保留字段异常和目录长度无效同样都可能涉及目录内容调整。
			// 普通文件的短项只通过已验证的簇号和大小进入所有权遍历。
			// 目录树身份判断与扫描到的名称无关，只接受 FAT 自身的结构化引用。
			// 子目录递归不能使祖先路径上的跨目录别名合法化。
			// 格式化器初始化根目录时即使附有卷标，也没有子目录的自指约束。
			if first && depth > 0 && !fatDotEntries(buf, start, parent, b.root) {
				return fatFailure("fat_directory_repair_required")
			}
			for off := 0; off < len(buf); off += 32 {
				ent := buf[off : off+32]
				if ent[0] == 0 {
					if name.active {
						return fatFailure("fat_directory_repair_required")
					}
					ended = true
					break
				}
				// 删除标志明确告诉内核槽位不再生效，不保留删除条目的旧分配关系。
				// 活动的长名项却没有对应的活动短项时，视为目录不一致。
				// 卷标签的条目负责展示，既没有录像字节也不加入所有权扫描。
				// 不会根据扩展名删减校验范围，卡上的其它文件也应得到同样保护。
				if ent[0] == 0xe5 {
					if name.active {
						return fatFailure("fat_directory_repair_required")
					}
					continue
				}
				if ent[11] == 0xf {
					if !name.longEntry(ent) {
						return fatFailure("fat_directory_repair_required")
					}
					continue
				}
				if !name.shortEntry(ent[:11]) {
					return fatFailure("fat_directory_repair_required")
				}
				if (ent[11]&8 != 0 && ent[11]&0x10 == 0) ||
					(first && depth > 0 && off < 64) {
					continue
				}
				if ent[0] == '.' || ent[11]&0xc8 != 0 || ent[21]&0xf0 != 0 {
					return fatFailure("fat_directory_repair_required")
				}
				// 分支仅由已核对的短项属性决定，不尝试执行卡内路径或读链接目标。
				// 一个条目只能是目录或文件。交叉链接由递归层和普通文件共享的位图发现。
				// 目录簇本身属于分配范围，扫描结束时仍不可被当作未引用空间。
				// 验证只使用当前已登记卷，从一个目录跳到另一个卷不属于 FAT 布局。
				child := fatDirCluster(ent)
				size := binary.LittleEndian.Uint32(ent[28:32])
				if ent[11]&0x10 != 0 {
					if size != 0 {
						return fatFailure("fat_directory_repair_required")
					}
					err = s.directory(child, start, depth+1)
				} else {
					err = s.file(child, size)
				}
				if err != nil {
					return err
				}
			}
		}
		// 链尾必须没有未关联的长名槽，否则读写器对真实名称可能得出不同结论。
		// 只有完成这个目录的遍历，才能将块所有关系作为扫描统计的依据。
		// 父目录此时仍持有扫描位置，回退后按盘上顺序处理下一条记录。
		if next >= fatEnd {
			if name.active {
				return fatFailure("fat_directory_repair_required")
			}
			return nil
		}
		first, cluster = false, next
	}
}

// fatLongName 核对 LFN 项顺序及所属短项。长名损坏会使录像无法按原名称定位，
// 自检不应删除这些项或以短名替代后继续修复。
type fatLongName struct {
	active    bool
	remaining byte
	checksum  byte
}

// longEntry 接纳一个从高序号到低序号排列的长名片段。
func (n *fatLongName) longEntry(entry []byte) bool {
	// LSN 低位是连续序号，高位 LAST 标记序列开端。
	// FAT 长文件名最多 255 个 UTF-16 字符，由至多 20 个槽组成。
	// 保留位、类型字段与首簇字段有固定含义，异常值可能遮蔽真正的文件名。
	// 长名校验不解码也不上报实际的名称字符，仅核对短项关联。
	order := entry[0] & 0x1f
	if entry[0]&0xa0 != 0 || order == 0 || order > 20 || entry[12] != 0 ||
		binary.LittleEndian.Uint16(entry[26:28]) != 0 {
		return false
	}
	if entry[0]&0x40 != 0 {
		if n.active {
			return false
		}
		*n = fatLongName{true, order, entry[13]}
	}
	if !n.active || n.remaining != order || n.checksum != entry[13] {
		return false
	}
	n.remaining--
	return true
}

// shortEntry 让长名附属于其校验值匹配的正式目录项。
func (n *fatLongName) shortEntry(short []byte) bool {
	if !n.active {
		return true
	}
	// 短名校验使用 FAT 规定的八位循环移位加法，溢出按八位回绕。
	// 短项确认时剩余序号应已降至零，说明 sequence 完整。
	// 无论短项匹配是否成功，都不允许其长名污染下一条记录。
	// 目录扫描中的短项检查和媒体内容验证是不同步骤。
	var checksum byte
	for _, value := range short {
		checksum = (checksum>>1 | checksum<<7) + value
	}
	ok := n.remaining == 0 && n.checksum == checksum
	*n = fatLongName{}
	return ok
}

// fatDirCluster 组合短项的高低簇号，外层验证其保留位和范围。
func fatDirCluster(entry []byte) uint32 {
	return uint32(binary.LittleEndian.Uint16(entry[20:22]))<<16 |
		uint32(binary.LittleEndian.Uint16(entry[26:28]))
}

// fatDotEntries 避免从损坏的 . 和 .. 条目推断错误的文件所有关系。
func fatDotEntries(data []byte, self, parent, root uint32) bool {
	dot, up := data[:32], data[32:64]
	// 子目录必须能定位自身和正确的父目录。
	// FAT32 根目录没有传统的固定表位置，但一级子目录的父指兼容记录 0。
	// 接受的根引用约定只影响该父指，不承认普通文件链从簇 0 开始。
	to := fatDirCluster(up)
	return string(dot[:11]) == ".          " && string(up[:11]) == "..         " &&
		dot[11]&0x18 == 0x10 && up[11]&0x18 == 0x10 &&
		fatDirCluster(dot) == self && (to == parent || (parent == root && to == 0))
}

// planFATRepair 先完成文件所有权核对，再比较 FAT 和统计空闲簇。
// 只释放无法从任何目录项访问的簇。任何文件簇及目录本身都不写入。
func planFATRepair(ctx context.Context, disk io.ReaderAt, h fatHeader) ([]fatPatch, error) {
	b := h.layout
	if b.clusters > fatMaxClusters {
		return nil, fatFailure("fat_check_limit")
	}
	// 容量上限针对的是可寻址簇数量，不把卡的标称 GB 当作内存预算。
	// 每一位表示一个簇是否被可达目录或文件使用，不需保留完整链表。
	// 每一条链都在计数前验证，保证释放候选不会仅凭 FAT 是否非零决定。
	// 位图只读于后续顺序扫描，任何更改按整扇区在计划中单独保存。
	s := fatScan{table: fatTable{disk: disk, ctx: ctx, fat: b}, used: make([]uint64, (b.clusters+65)/64)}
	if err := s.directory(b.root, 0, 0); err != nil {
		return nil, err
	}
	var patches []fatPatch
	var free uint32
	// 顺序扫描窗口与目录阶段缓存各自有界，双表不会整张载入堆。
	// 按实际数据簇覆盖 FAT 范围，末扇区会保留无效簇号之后的填充。
	// 只有同位置、同低 28 位的普通分配表项才构成可核实镜像。
	var window [2][fatWindow]byte
	sectors := (b.clusters + 2 + 127) / 128
	for pos := uint32(0); pos < sectors; {
		count := min(sectors-pos, fatWindow/fatSectorSize)
		size := count * fatSectorSize
		for i := uint32(0); i < b.copies; i++ {
			if err := readFATAt(ctx, disk, window[i][:size], int64(b.reserved+i*b.fatSectors+pos)*fatSectorSize); err != nil {
				return nil, err
			}
		}
		// 同一逻辑扇区的两个副本同步处理，保留镜像各自的字节原值。
		// 整个计划通过前，不能向任何一张 FAT 单独提交修改。
		// 补丁的映射值限定在本簇的四字节范围内，不挪动别的目录或数据。
		// 如果某位置存在无法解释的镜像分歧，即使另一位置可修也停止整次写入。
		for j := uint32(0); j < count; j++ {
			n := pos + j
			original := [2][fatSectorSize]byte{
				[fatSectorSize]byte(window[0][j*fatSectorSize:]),
				[fatSectorSize]byte(window[1][j*fatSectorSize:]),
			}
			// 给镜像各自建立值副本，修复任一位置不破坏日志需要的原始数据。
			// 并存两个计划中的扇区副本无需为每项创建临时文件或分配缓冲。
			// 备用表不存在时同样使用明确的副本数量决定实际读取和写计划范围。
			target := original
			// 每扇区 128 个 FAT32 表项，起止均由已校验的簇总数确定。
			// 位图覆盖到最后一个有效簇，不将 FAT 对齐填充计为可用文件空间。
			// 原值缓存还保留末扇区填充和各副本自己的高位，写计划只改已确认的表项。
			end := min((n+1)*128, b.clusters+2)
			for cluster := n * 128; cluster < end; cluster++ {
				off := (cluster % 128) * 4
				a := binary.LittleEndian.Uint32(original[0][off:])
				z := binary.LittleEndian.Uint32(original[1][off:])
				if b.copies == 2 && (a^z)&fatMask != 0 &&
					(cluster != 1 || (a^z)&(fatMask^fatClean) != 0) {
					return nil, fatFailure("fat_copies_differ")
				}
				// 已引用簇在目录阶段已经核对，无论是大文件还是空目录都要原样保留。
				// 已标为坏的簇不能算入可用空间，也不会尝试从坏簇中读数据。
				// 空闲中包括现有空闲项和本次安全释放的尾簇，但不包括 FAT 保留项。
				// 未引用的整链可能仍可人工找回文件，只允许孤立的末簇元数据修整。
				used := s.used[cluster/64]&(uint64(1)<<(cluster%64)) != 0
				// 清洁位只在顺序扫描已经确认计划可安全完成后才会真正写入。
				// 簇 0 和 1 不属于可分配 dataStart，既不释放也不计入实际容量。
				// 状态项以或运算更新已核实的位，I/O 位和保留位原样保存。
				if cluster == 1 {
					binary.LittleEndian.PutUint32(target[0][off:], a|fatClean)
					binary.LittleEndian.PutUint32(target[1][off:], z|fatClean)
				} else if cluster >= 2 && !used && a&fatMask != fatBad {
					free++
					if value := a & fatMask; value != 0 {
						// 链状孤簇可能是断开目录引用的旧文件，不自动回收。
						if value < fatEnd {
							return nil, fatFailure("fat_orphan_data_recovery_required")
						}
						binary.LittleEndian.PutUint32(target[0][off:], a&^fatMask)
						binary.LittleEndian.PutUint32(target[1][off:], z&^fatMask)
					}
				}
			}
			// 每个扇区至多记录一次，恢复阶段可唯一验证实际值。
			// 预留两个修改槽用于可选的 FSInfo 和主引导，记录数始终有上界。
			// 以此限制卡外备份体积与进入写入阶段后的不可取消工作量。
			// 超出预算时保留不一致状态并报告，不分批提交无法保证完整性的修复。
			// 扇区修改的粒度支持掉电后验证物理块完整，区分计划前后两种状态。
			// 这里只输出内存计划，没有对设备做部分写入或强制回滚。
			// 普通挂载、通用格式化与快检对该计划结构均没有跨模块依赖。
			for i := uint32(0); i < b.copies; i++ {
				if target[i] != original[i] {
					if len(patches) >= fatMaxPatches-2 {
						return nil, fatFailure("fat_check_limit")
					}
					patches = append(patches, fatPatch{b.reserved + i*b.fatSectors + n, original[i], target[i]})
				}
			}
		}
		// 只有整个读取窗口都成功核对，才推进到下一段。
		// 每次设备读取都检查上下文，坏卡不会绕开已设置的检查预算。
		// 遇到内核长时间不返回的 I/O 仍保持独占，禁止多次并发启动扫描。
		pos += count
	}
	// 修改顺序让数据分配表先于计数缓存和主引导状态。
	// 计数只更新主 FSInfo，不覆写格式化时留下的备用引导或其它字段。
	// 返回空计划表示无需写入，可用于修复后的完整复查。
	// 存在备份事务时，调用方必须在卷挂载前验证实际扇区和当前扫描结果。
	if b.info != 0xffff && binary.LittleEndian.Uint32(h.info[488:492]) != free {
		info := h.info
		binary.LittleEndian.PutUint32(info[488:492], free)
		patches = append(patches, fatPatch{b.info, h.info, info})
	}
	// 主引导只清除异常卸载位，保留原卷号、状态字节的其它位和任何引导填充。
	// 写入顺序由补丁位置确定，最后处理主引导能让前面的 FAT 先同步。
	// 若只存在 FAT 清洁位问题，无需人为生成主引导补丁。
	if h.boot[65]&fatBootDirty != 0 {
		boot := h.boot
		boot[65] &^= fatBootDirty
		patches = append(patches, fatPatch{0, h.boot, boot})
	}
	return patches, nil
}
