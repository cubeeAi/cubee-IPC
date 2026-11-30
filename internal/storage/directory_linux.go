// 本文件将已核对的录像目录固定到描述符，后续写入不重新解析绝对路径。
// 挂载丢失或被替换时拒绝操作，不会退回 NAND 中的同名目录。
// 安全边界分为介质身份、根目录身份和叶子文件名三层。
// Probe 首先确认配置设备为块设备，且其 major:minor 对应独立可写挂载。
// 根目录使用逐级 NOFOLLOW 打开，固定后所有操作采用 fd 相对寻址。
// 后续 Check 再验证 mount ID，避免同一设备号重用或重新插卡复用旧授权。
// 文件名不接受路径分隔符，索引与媒体不能跨出固定目录。
// 即使检查之后立即卸载，已经固定的 fd 也不会重新解释为 NAND 同名路径。
// 这并不阻止内核向已卸载原文件系统返回 I/O 错误，上层仍需正常收口。
// 重新挂载或换卡后，调用者必须关闭旧对象，再走完整的公开打开流程。
// 接口不提供递归删除、自动格式化、修复或 fallback 存储。
// 挂载只读变化和实际可用空间由每批操作核对，预检成功不是永久可写保证。
// 文件句柄必须先于目录关闭，目录对象不追踪或强行回收调用方的借出句柄。
// 操作错误不得转成伪容量、伪成功或新的空目录。
// 真实文件系统的 Sync 失败必须向上保留，不能把 rename 成功视为耐久确认。
// 查卡与应用启动是两个步骤；当前接口从不修改开机挂载配置。
// 读者不持写入锁，但通过原子快照和已提交 Bytes 避免看见写到一半的索引。
// 此层只约束文件系统访问，哪些历史可删仍由录像层严格验证索引后决定。
package storage

import (
	"errors"
	"fmt"
	"io"
	"os"
	"strconv"
	"strings"

	"golang.org/x/sys/unix"
)

// Directory 独占根目录描述符，方法只接受单个安全文件名。
// 生命周期由录像工作者管理，Close 前须停止全部文件操作。
// 不提供创建挂载点或自动格式化的入口。
type Directory struct {
	// root 固定打开时的文件系统，避免卸载后的路径回退。
	root *os.File
	// options 在打开后不可变，每次操作仍按同一设备及根目录约束核对。
	options Options
	// mountID 区分同一设备号上的重新挂载或另一张卡。
	mountID string
	// volumeID 是与该挂载代际绑定的 FAT 序列。无法核实时留空。
	volumeID string
	// device 保存目录自身 st_dev；它不能用设备节点所在的 st_dev 替代。
	device uint64
	// identity 绑定挂载、设备及目录 inode，供进程内派生目录状态辨认换卡与目录替换。
	identity string
}

// OpenDirectory 先完成只读预检，再固定目录及其挂载身份。
// 缺失目录保持缺失；调用者不能通过此函数绕过介质准备。
// 返回对象只属于当前挂载，重新插卡必须重新打开。
func OpenDirectory(options Options) (*Directory, error) {
	return openCheckedDirectory(options, false)
}

// OpenDeletionDirectory 允许在已确认可写但没有空闲簇的卷上回收文件。
func OpenDeletionDirectory(options Options) (*Directory, error) {
	return openCheckedDirectory(options, true)
}

// openCheckedDirectory 固定同一挂载代际。仅删除入口可继续处理满卷。
func openCheckedDirectory(options Options, allowFull bool) (*Directory, error) {
	// 第一次 Probe 排除未挂载、错分区、只读及软链接等配置问题。
	// 这只是快照，接下来必须固定描述符并再次核对挂载代际。
	// 本入口不创建目录，介质准备与实际写入授权在调用之前完成。
	report, err := Probe(options)
	if err != nil {
		return nil, err
	}
	if !report.Ready && !(allowFull && report.Reason == "no_available_space") {
		return nil, fmt.Errorf("recording storage not ready: %s", report.Reason)
	}
	// 逐级 O_NOFOLLOW 确保任一祖先目录都不能用链接跳到其他卷。
	// 成功后将原始 fd 交给唯一 os.File，后续只由 Directory 关闭。
	fd, err := openDirectory(options.RecordingRoot)
	if err != nil {
		return nil, fmt.Errorf("pin recording directory: %w", err)
	}
	directory := &Directory{root: os.NewFile(uintptr(fd), options.RecordingRoot), options: options}
	// 失败时释放刚取得的唯一描述符，不保留半初始化对象。
	var stat unix.Stat_t
	if err = unix.Fstat(fd, &stat); err != nil {
		directory.Close()
		return nil, err
	}
	// 先记录实际对象的设备号，再读 fdinfo 获取挂载身份，二者含义不同。
	// 同设备号重新插卡或重新挂载仍需新对象，不能沿用旧目录作为写许可。
	directory.device = uint64(stat.Dev)
	directory.mountID, err = descriptorMountID(fd)
	if err == nil {
		err = directory.Check()
	}
	if err != nil {
		directory.Close()
		return nil, err
	}
	// 探测和固定写入目录之间可能换卡。同一代际才允许把探测到的卷号交给录像索引。
	if directory.mountID == report.mountID {
		directory.volumeID = report.VolumeID
	}
	directory.identity = fmt.Sprintf("%s:%d:%d", directory.mountID, stat.Dev, stat.Ino)
	return directory, nil
}

// Identity 返回已固定目录的身份，业务读取仍逐次执行挂载复核。
func (d *Directory) Identity() string { return d.identity }

// VolumeID 返回打开时确认的卷号，调用者仍须遵守目录生命周期和挂载检查。
func (d *Directory) VolumeID() string { return d.volumeID }

// descriptorMountID 从 fdinfo 读取描述符实际所属挂载。
// 不根据 /dev 路径推断，设备号复用也不能复用旧目录对象。
func descriptorMountID(fd int) (string, error) {
	// 使用当前进程 fdinfo，不访问其他进程描述符，也不依赖可替换的路径。
	// fd 数值只在对象寿命内使用，读取完成立即关闭 proc 文件。
	file, err := os.Open("/proc/self/fdinfo/" + strconv.Itoa(fd))
	if err != nil {
		return "", fmt.Errorf("read directory mount identity: %w", err)
	}
	defer file.Close()
	data, err := io.ReadAll(io.LimitReader(file, 4097))
	if err != nil || len(data) > 4096 {
		return "", errors.New("invalid directory fdinfo size")
	}
	// 只读取小型固定格式字段，额外读取一字节用于确认没有截断大输入。
	// 挂载标识必须是完整十进制整数，解析失败不能退回猜测设备号。
	for _, line := range strings.Split(string(data), "\n") {
		fields := strings.Fields(line)
		if len(fields) == 2 && fields[0] == "mnt_id:" {
			if _, err := strconv.ParseUint(fields[1], 10, 64); err == nil {
				return fields[1], nil
			}
		}
	}
	return "", errors.New("directory mount identity unavailable")
}

// Check 在每批文件操作前验证原挂载仍在当前命名空间可见。
// 重新挂载会生成新 mount ID，旧对象不得继续作为新卡的写入授权。
// 数据操作始终使用固定目录描述符，不会写到卸载后的 NAND 路径。
func (d *Directory) Check() error {
	// 检查使用调用者当前挂载命名空间，与实际文件操作所在环境一致。
	// 限制总读取大小，异常挂载清单直接失败，不在内存保留无界文本。
	// 调用期间挂载仍可能变化，因此实际写操作还必须坚持 fd 相对寻址。
	file, err := os.Open("/proc/self/mountinfo")
	if err != nil {
		return fmt.Errorf("read recording mounts: %w", err)
	}
	data, err := io.ReadAll(io.LimitReader(file, 256*1024+1))
	file.Close()
	if err != nil || len(data) > 256*1024 {
		return errors.New("recording mount inventory unavailable")
	}
	// 同时核对可见挂载点和挂载 ID，拒绝旧卷及被覆盖的目录。
	found := false
	for _, line := range strings.Split(string(data), "\n") {
		fields := strings.Fields(line)
		// 匹配最初固定的挂载代际，再验证路径及只读标志。
		// 同路径上后来覆盖另一卷不能让旧描述符获得继续写入的授权。
		if len(fields) >= 6 && fields[0] == d.mountID {
			point, decodeErr := unescape(fields[4])
			if decodeErr != nil || point != d.options.MountPoint || option(fields[5], "ro") {
				return errors.New("recording mount changed or became read-only")
			}
			found = true
		}
	}
	if !found {
		return errors.New("recording mount removed or replaced")
	}
	// 复用严格挂载解析，禁止后来出现的嵌套或堆叠挂载。
	mounts, err := parseMounts(strings.NewReader(string(data)))
	if err != nil {
		return err
	}
	if _, reason := selectMount(mounts, d.options, unix.Major(d.device), unix.Minor(d.device)); reason != "" {
		return fmt.Errorf("recording directory isolation failed: %s", reason)
	}
	// 最后核对仍然打开的目录对象，不能用 pathname 的 stat 替代。
	// 即使检查与卸载交错，fd 也只指向原卷；卡错误由系统调用返回。
	// 此机制保证不转写 NAND，但并不宣称热拔卡不会损坏 FAT。
	var stat unix.Stat_t
	if err = unix.Fstat(int(d.root.Fd()), &stat); err != nil {
		return err
	}
	if uint64(stat.Dev) != d.device {
		return errors.New("recording directory device changed")
	}
	return nil
}

// safeLeaf 限制所有文件操作只发生在根目录内。
// 文件名不接受路径组件、控制字符和特殊点号目录。
func safeLeaf(name string) bool {
	if len(name) == 0 || len(name) > 128 || name == "." || name == ".." {
		return false
	}
	// 允许的 ASCII 字符同时适用于 FAT 名称及日志标识。
	// 拒绝斜杠和反斜杠；名称清洗会改变身份，因此选择明确拒绝。
	for _, c := range name {
		if !(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '-' || c == '_' || c == '.') {
			return false
		}
	}
	return true
}

// Open 只打开普通文件，不跟随符号链接。
// create=true 时排他创建，绝不截断同名历史录像。
// 所有返回文件的关闭职责移交调用者。
func (d *Directory) Open(name string, create bool) (*os.File, error) {
	if !safeLeaf(name) {
		return nil, errors.New("invalid recording file name")
	}
	if err := d.Check(); err != nil {
		return nil, err
	}
	// 读文件加 NONBLOCK，避免恶意 FIFO 在类型检查前阻塞。
	// 写入只能排他新建普通文件；不能借 create 来覆盖历史或链接目标。
	// NOFOLLOW 约束最后一级，与打开根目录时的逐级检查配合。
	flags := unix.O_RDONLY | unix.O_CLOEXEC | unix.O_NOFOLLOW | unix.O_NONBLOCK
	if create {
		flags = unix.O_RDWR | unix.O_CREAT | unix.O_EXCL | unix.O_CLOEXEC | unix.O_NOFOLLOW
	}
	// openat 始终相对固定根 fd，绝对路径仅用于诊断而不再解析。
	// 创建权限为 0600，FAT 实际权限还受已验证挂载掩码约束。
	fd, err := unix.Openat(int(d.root.Fd()), name, flags, 0600)
	if err != nil {
		return nil, fmt.Errorf("open recording file: %w", err)
	}
	file := os.NewFile(uintptr(fd), name)
	var stat unix.Stat_t
	// 对已经打开的对象检查类型，不能仅依据目录条目的名称。
	if err = unix.Fstat(fd, &stat); err != nil || stat.Mode&unix.S_IFMT != unix.S_IFREG {
		file.Close()
		return nil, errors.New("recording object is not a regular file")
	}
	// 只有普通文件类型验证通过才移交关闭职责。
	// 此前的失败路径均在本函数释放描述符，调用者不会拿到半有效对象。
	return file, nil
}

// Rename 在同一固定目录内原子发布文件或索引快照。
// 调用者持有录像器排他锁；replace=false 时拒绝覆盖历史目标。
func (d *Directory) Rename(old, new string, replace bool) error {
	if !safeLeaf(old) || !safeLeaf(new) {
		return errors.New("invalid recording rename")
	}
	if err := d.Check(); err != nil {
		return err
	}
	// 索引快照允许替换已有索引；媒体发布与墓碑创建禁止覆盖。
	// NOREPLACE 交给内核原子处理，不能用先 stat 后 rename 的竞态模拟。
	// 不支持该内核操作时直接返回错误，不能静默降低历史保护。
	flags := uint(0)
	if !replace {
		flags = unix.RENAME_NOREPLACE
	}
	return unix.Renameat2(int(d.root.Fd()), old, int(d.root.Fd()), new, flags)
}

// Remove 只删除指定的单个目录项，不递归处理任何目录。
// 上层必须先验证本应用文件标识、提交状态和删除事务。
func (d *Directory) Remove(name string) error {
	if !safeLeaf(name) {
		return errors.New("invalid recording removal")
	}
	if err := d.Check(); err != nil {
		return err
	}
	// 仅 unlink 一个目录项，不使用递归删除，也不跟随目录符号链接。
	// 是否属于已完成录像由上层索引事务确认，存储层不猜测可删除历史。
	return unix.Unlinkat(int(d.root.Fd()), name, 0)
}

// Names 以固定大小批次读取目录，避免文件数量决定瞬时分配大小。
// callback 可在达到上限后返回错误，调用者不得忽略超限结果。
func (d *Directory) Names(callback func(string) error) error {
	if err := d.Check(); err != nil {
		return err
	}
	// 为每次遍历单独打开目录流，偏移不污染长期持有的根描述符。
	// 不按路径重新打开根，卸载后也不会开始扫描同名 NAND 目录。
	fd, err := unix.Openat(int(d.root.Fd()), ".", unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
	if err != nil {
		return err
	}
	file := os.NewFile(uintptr(fd), d.options.RecordingRoot)
	defer file.Close()
	// 批量数量固定为 64，目录大小不能决定一次分配的容量。
	// 回调错误立即停止扫描，上层超限或取消不会被当作正常 EOF。
	// 末批条目可能与 EOF 同时返回，必须先处理实际条目再结束。
	for {
		entries, err := file.ReadDir(64)
		for _, entry := range entries {
			if e := callback(entry.Name()); e != nil {
				return e
			}
		}
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
	}
}

// Capacity 使用固定目录的实际文件系统容量，Available 扣除保留块。
// 在卡异常时返回错误，不把标称容量或另一挂载的空间作为替代。
func (d *Directory) Capacity() (total, available uint64, err error) {
	if err = d.Check(); err != nil {
		return
	}
	// 容量查询不重新按绝对路径 statfs，保持与正在写入的固定文件系统一致。
	// 若挂载已移除，前置 Check 先失败，旧 fd 的历史统计不再作为授权。
	var stat unix.Statfs_t
	if err = unix.Fstatfs(int(d.root.Fd()), &stat); err != nil {
		return
	}
	if stat.Bsize <= 0 || stat.Flags&unix.ST_RDONLY != 0 {
		err = errors.New("recording filesystem is read-only or invalid")
		return
	}
	// 先校验乘法再从块数换算字节，32 位 ARM 使用 uint64 保留完整容量。
	// Bavail 扣除文件系统保留空间，不能以 Bfree 或标称卡容量替代。
	// 删除后的实际簇释放也通过下一次此检查确认，而非凭逻辑字节猜测。
	block := uint64(stat.Bsize)
	if uint64(stat.Blocks) > ^uint64(0)/block || uint64(stat.Bavail) > ^uint64(0)/block {
		err = errors.New("recording capacity overflow")
		return
	}
	return uint64(stat.Blocks) * block, uint64(stat.Bavail) * block, nil
}

// Sync 持久提交目录项；失败必须向上报告，不能伪造文件已发布。
func (d *Directory) Sync() error { return d.root.Sync() }

// Close 释放唯一的根目录描述符，调用方须先关闭所有子文件。
// 关闭对象之后不得再次调用其他方法。
func (d *Directory) Close() error { return d.root.Close() }

// Lock 获取固定目录中的进程级排他锁，重复启动立即失败。
// 锁文件内容不承载配置或鉴权，关闭描述符自动释放锁。
func (d *Directory) Lock() (*os.File, error) {
	if err := d.Check(); err != nil {
		return nil, err
	}
	// 锁文件可复用但绝不截断，内容不作为进程仍存活的证据。
	// 内核 flock 随描述符关闭释放，断电后留下零字节文件不阻止恢复。
	// NOFOLLOW 与随后 Fstat 防止把链接或特殊文件当作锁对象。
	fd, err := unix.Openat(int(d.root.Fd()), ".cubee-recorder.lock", unix.O_RDWR|unix.O_CREAT|unix.O_CLOEXEC|unix.O_NOFOLLOW, 0600)
	if err != nil {
		return nil, err
	}
	file := os.NewFile(uintptr(fd), ".cubee-recorder.lock")
	var stat unix.Stat_t
	if err = unix.Fstat(fd, &stat); err != nil || stat.Mode&unix.S_IFMT != unix.S_IFREG {
		file.Close()
		return nil, errors.New("invalid recording lock object")
	}
	// 非阻塞获取保证重复写入器立即失败，不在后台等待接管未知代际。
	// 上层持锁范围覆盖恢复、正常录制、循环删除及最终文件提交。
	if err = unix.Flock(fd, unix.LOCK_EX|unix.LOCK_NB); err != nil {
		file.Close()
		return nil, errors.New("recording directory already owned")
	}
	return file, nil
}

// FileStamp 是已完成文件的轻量变更依据，不含重挂载后可能变化的 inode。
type FileStamp struct {
	Size     int64 `json:"size"`
	Modified int64 `json:"mtimeNs"`
}

// FileStamp 在固定根描述符上读取文件元数据。它只用于发现快照是否需要重读索引。
// 调用方须先打开并核对当前挂载；实际读写仍走完整的存储检查。
func (d *Directory) FileStamp(name string) (FileStamp, error) {
	if !safeLeaf(name) {
		return FileStamp{}, errors.New("invalid recording file name")
	}
	var stat unix.Stat_t
	if err := unix.Fstatat(int(d.root.Fd()), name, &stat, unix.AT_SYMLINK_NOFOLLOW); err != nil {
		return FileStamp{}, err
	}
	if stat.Mode&unix.S_IFMT != unix.S_IFREG {
		return FileStamp{}, errors.New("recording object is not a regular file")
	}
	return FileStamp{Size: stat.Size, Modified: stat.Mtim.Nano()}, nil
}

// Writable 只重新打开本应用已有的未提交文件，不能创建或截断新目标。
// 恢复者须先核对索引与分片摘要，再显式截取最后已提交边界。
func (d *Directory) Writable(name string) (*os.File, error) {
	if !safeLeaf(name) || !strings.HasSuffix(name, ".partial") {
		return nil, errors.New("only partial recordings may be recovered")
	}
	if err := d.Check(); err != nil {
		return nil, err
	}
	// 恢复入口不含 CREAT 或 TRUNC，文件不存在时不能生成空替代物。
	// 只允许 partial 后缀，避免恢复代码误改已经发布的 mp4 历史。
	// 验证内容后截尾由上层显式执行，此函数只移交可写描述符。
	fd, err := unix.Openat(int(d.root.Fd()), name, unix.O_RDWR|unix.O_CLOEXEC|unix.O_NOFOLLOW|unix.O_NONBLOCK, 0)
	if err != nil {
		return nil, err
	}
	file := os.NewFile(uintptr(fd), name)
	// 取得 fd 后再次核对对象类型，不依赖打开之前目录项的表面信息。
	// 失败关闭唯一新句柄，调用者不会承担未返回对象的释放职责。
	// 恢复截尾不跟随链接，也不允许借此修改已完成文件名称。
	// 调用者需持 Store 排他锁，防止另一写入器同时改变此 partial。
	// 该句柄仍固定原挂载，后续内核错误须由同步或截尾调用向上报告。
	var stat unix.Stat_t
	if err = unix.Fstat(fd, &stat); err != nil || stat.Mode&unix.S_IFMT != unix.S_IFREG {
		file.Close()
		return nil, errors.New("recovery target is not a regular file")
	}
	return file, nil
}
