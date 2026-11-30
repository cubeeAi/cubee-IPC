// Package storage 核对录像介质，所有容量来自实际内核与设备。
// Probe 始终只读；开机修复只在已登记卡未挂载并由启动检查独占时执行。
// 检查是当时快照；后续写入者仍须持有目录描述符并处理拔卡。
package storage

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"golang.org/x/sys/unix"
)

// Options 明确指定录像分区、挂载点和本应用目录。
// 三个路径必须是规范绝对路径，录像目录必须严格位于挂载点之下。
type Options struct {
	// Device 只能指向真实块设备，拒绝字符设备及末端符号链接。
	Device string `json:"device"`
	// MountPoint 必须是该分区的独立挂载点，不能使用根分区。
	MountPoint string `json:"mountPoint"`
	// RecordingRoot 不接受通过软链接或嵌套挂载切换到其他目录。
	RecordingRoot string `json:"recordingRoot"`
}

// Report 只包含存储元数据，不包含卷中文件名或用户内容。
// Ready 表示本次只读检查通过，不等同于写入、耐久或录像验收。
type Report struct {
	// Options 保留显式检查目标，便于与实板记录对照。
	Options
	// Ready 和 Reason 区分介质不可用与诊断程序自身失败。
	Ready  bool   `json:"ready"`
	Reason string `json:"reason"`
	// Signature 是有限的引导扇区类型提示，不代替文件系统完整性检查。
	Signature string `json:"signature,omitempty"`
	// Filesystem 来自实际挂载表，未挂载时保持为空。
	Filesystem string `json:"filesystem,omitempty"`
	// VolumeID 只报告已由引导扇区和挂载目录共同确认的 FAT 卷序列。
	VolumeID string `json:"volumeId,omitempty"`
	// mountID 绑定本次卷号观测，打开写入目录时只复用同一挂载代际的结果。
	mountID string
	// TotalBytes 和 AvailableBytes 使用实际块大小，后者扣除了保留块。
	UsedBytes      uint64 `json:"usedBytes,omitempty"`
	TotalBytes     uint64 `json:"totalBytes,omitempty"`
	AvailableBytes uint64 `json:"availableBytes,omitempty"`
}

// mount 保存本诊断需要的 mountinfo 字段。
// 挂载源路径不参与身份判断；设备身份以内核 major:minor 校验。
type mount struct {
	// point 是解码后的挂载路径，root 是分区中被挂载的子树。
	// kind 是实际挂载驱动名称，不能由引导签名推断代替。
	point, root, kind string
	// major 和 minor 来自内核字段，后续与块设备 rdev 比较。
	major, minor uint32
	// readOnly 汇总 VFS 与超级块的只读标志。
	readOnly bool
	// vfsOptions/fsOptions 保留隔离与权限掩码，供显式自动准备校验；只读预检不改写它们。
	vfsOptions, fsOptions string
}

// Validate 拒绝路径别名、控制字符和根分区目标。
// 只做纯参数检查，适合在任何设备访问之前调用。
func (o Options) Validate() error {
	// 路径不做自动清洗，以免拼写错误静默改变写入目标。
	// 控制字符也不能进入结构化诊断和后续 shell 参数。
	for _, path := range []string{o.Device, o.MountPoint, o.RecordingRoot} {
		if !filepath.IsAbs(path) || filepath.Clean(path) != path || strings.IndexFunc(path, func(value rune) bool { return value < 32 || value == 127 }) >= 0 {
			return errors.New("storage paths must be clean absolute paths without control characters")
		}
	}
	// 严格子目录保证录像和介质挂载的职责分开。
	// 根分区不能作为介质丢失时的替代目标。
	if o.MountPoint == "/" || !beneath(o.RecordingRoot, o.MountPoint) {
		return errors.New("recording root must be strictly beneath a non-root mount point")
	}
	return nil
}

// beneath 按路径分隔符比较，避免 /card-old 通过 /card 的前缀检查。
// 调用者须先完成规范路径校验。
func beneath(path, parent string) bool {
	return strings.HasPrefix(path, parent+"/")
}

// Probe 读取分区签名、挂载身份和实际可用容量。
// 设备或目录不可用时返回 Ready=false 及原因，参数和读取故障返回 error。
// 所有打开的描述符在返回前关闭，程序从不请求写权限。
func Probe(o Options) (Report, error) {
	// 默认不可用；只有完成设备、挂载、目录和容量检查才设置 Ready。
	// 所有早退都不能留下虚假的容量或成功标志。
	report := Report{Options: o}
	if err := o.Validate(); err != nil {
		return report, err
	}
	// O_NOFOLLOW 拒绝设备路径末端的符号链接。
	// 不运行外部命令，不让环境变量决定目标设备。
	fd, err := unix.Open(o.Device, unix.O_RDONLY|unix.O_CLOEXEC|unix.O_NOFOLLOW|unix.O_NONBLOCK, 0)
	if err != nil {
		report.Reason = "device_unavailable"
		return report, fmt.Errorf("open recording device: %w", err)
	}
	// 将原始描述符交给唯一的 os.File，之后只由 defer 关闭。
	// 保留打开状态直到核对挂载身份，避免中途重新解释设备路径。
	device := os.NewFile(uintptr(fd), o.Device)
	defer device.Close()
	// fstat 查询刚刚打开的对象，不能只检查同名路径的文件属性。
	// rdev 表示设备身份，dev 表示设备节点所在文件系统，两者不可混用。
	var stat unix.Stat_t
	if err = unix.Fstat(fd, &stat); err != nil {
		return report, fmt.Errorf("stat recording device: %w", err)
	}
	// 普通文件和字符设备不是本阶段允许的录像介质。
	// 此处返回正常诊断失败，调用方可按 Reason 区分权限和类型错误。
	if stat.Mode&unix.S_IFMT != unix.S_IFBLK {
		report.Reason = "not_block_device"
		return report, nil
	}
	// 最多读取一扇区，输出仅为已识别的类型，不输出原始内容。
	// 不完整扇区也必须报告读取失败。
	var sector [512]byte
	if _, err = device.ReadAt(sector[:], 0); err != nil {
		return report, fmt.Errorf("read recording boot sector: %w", err)
	}
	// 类型提示只用于说明兼容性，不触发驱动加载或介质转换。
	// 后续始终依据真实挂载表选择文件系统和设备。
	report.Signature = signature(sector[:])
	// 使用当前进程的挂载命名空间，不能借用另一个进程的挂载结论。
	// 读取过程不调用 mount，也不会产生自动挂载的写入副作用。
	table, err := os.Open("/proc/self/mountinfo")
	if err != nil {
		return report, fmt.Errorf("open mount inventory: %w", err)
	}
	// 解析完成后立即关闭只读清单；错误时不使用部分解析结果。
	// 总字节和单行限制共同约束诊断内存。
	mounts, err := parseMounts(table)
	table.Close()
	if err != nil {
		return report, err
	}
	// 身份使用无符号内核设备号，避免 ARMv7 整数宽度截断。
	// 相同挂载点名称仍可能来自 U 盘或根分区，必须核对 major:minor。
	selected, reason := selectMount(mounts, o, unix.Major(uint64(stat.Rdev)), unix.Minor(uint64(stat.Rdev)))
	if reason != "" {
		report.Reason = reason
		return report, nil
	}
	// 只有独立挂载点与设备身份确认后才报告实际文件系统。
	// 未挂载时保留字段为空，不能把引导签名当作挂载成功。
	report.Filesystem = selected.kind
	// 逐层 O_NOFOLLOW 打开目录，拒绝任意祖先目录中的软链接。
	// 描述符固定已核对的目录，随后容量查询不重新解析路径。
	directory, err := openDirectory(o.RecordingRoot)
	if err != nil {
		report.Reason = "recording_directory_unavailable"
		return report, fmt.Errorf("open recording directory without symlinks: %w", err)
	}
	// 本函数独占目录描述符，所有返回路径均释放。
	// 查询不修改目录权限，也不检查或列出用户录像文件。
	defer unix.Close(directory)
	if err = unix.Fstat(directory, &stat); err != nil {
		return report, fmt.Errorf("stat recording directory: %w", err)
	}
	// 设备号二次核对可发现检查挂载表后目录被替换的多数情况。
	// 诊断仍不是未来写入者的持久授权或挂载锁。
	if unix.Major(uint64(stat.Dev)) != selected.major || unix.Minor(uint64(stat.Dev)) != selected.minor {
		report.Reason = "directory_device_changed"
		return report, nil
	}
	// 从已打开目录读取实际文件系统统计，不重新根据路径查找。
	// 目录被卸载时此描述符仍指向原文件系统，不会自动转到 NAND。
	var capacity unix.Statfs_t
	if err = unix.Fstatfs(directory, &capacity); err != nil {
		return report, fmt.Errorf("read recording capacity: %w", err)
	}
	// 挂载表之后再次检查只读状态，覆盖检查期间改为只读的情况。
	// 设备健康和写入成功仍需后续实测，不能由本标志推断。
	if capacity.Flags&unix.ST_RDONLY != 0 {
		report.Reason = "read_only_filesystem"
		return report, nil
	}
	if capacity.Bsize <= 0 {
		return report, errors.New("invalid recording filesystem block size")
	}
	// 先检查乘法范围，ARMv7 也使用完整 uint64 容量。
	// Bavail 与 Bfree 不同，不能把保留块计算为可录制空间。
	block := uint64(capacity.Bsize)
	if capacity.Bfree > capacity.Blocks {
		return report, errors.New("invalid filesystem free blocks")
	}
	if uint64(capacity.Blocks) > ^uint64(0)/block || uint64(capacity.Bavail) > ^uint64(0)/block {
		return report, errors.New("recording capacity exceeds uint64 range")
	}
	// 总容量与当前可用空间均按文件系统提供的块大小换算。
	// 不把设备标称容量或 Linux/MMZ 内存当作录像可用空间。
	report.UsedBytes = uint64(capacity.Blocks-capacity.Bfree) * block
	report.TotalBytes = uint64(capacity.Blocks) * block
	report.AvailableBytes = uint64(capacity.Bavail) * block
	// 使用当前目录的文件系统类型和描述符核实卷号。卡满时仍可报告已确认的标识。
	if capacity.Type == unix.MSDOS_SUPER_MAGIC {
		if volumeID := mountedFATVolumeID(directory, sector[:]); volumeID != "" {
			if mountID, mountErr := descriptorMountID(directory); mountErr == nil {
				report.VolumeID, report.mountID = volumeID, mountID
			}
		}
	}
	// 这里只拒绝完全无空间；未来录像器还须施加片段与保留余量预算。
	// 本工具不会为了通过检查而删除最旧文件。
	if report.AvailableBytes == 0 {
		report.Reason = "no_available_space"
		return report, nil
	}
	report.Ready, report.Reason = true, "read_only_preflight_passed"
	return report, nil
}

// signature 只识别本阶段涉及的 FAT 类型。
// unknown 保留不支持的情况，不据签名判断卷损坏或建议自动格式化。
func signature(sector []byte) string {
	// 访问固定偏移之前检查整扇区长度，拒绝短输入。
	// 所有分支都只返回预定义类型名，不返回任何扇区原文。
	if len(sector) < 512 {
		return "unknown"
	}
	if string(sector[3:11]) == "EXFAT   " {
		return "exfat"
	}
	if string(sector[82:90]) == "FAT32   " {
		return "fat32"
	}
	if string(sector[54:62]) == "FAT16   " {
		return "fat16"
	}
	return "unknown"
}

// parseMounts 有界解析内核挂载快照，不接受截断后的部分清单。
// 每行最多 64 KiB，总表最多 256 KiB；超限时明确拒绝。
func parseMounts(input io.Reader) ([]mount, error) {
	// 多读取一个字节用于识别真正超限，而不是接受刚好被截断的清单。
	// 任何读取故障均中止本次诊断。
	data, err := io.ReadAll(io.LimitReader(input, 256*1024+1))
	if err != nil || len(data) > 256*1024 {
		return nil, errors.New("mount inventory unavailable or exceeds 256 KiB")
	}
	// Scanner 的默认单行上限为 64 KiB，长行在末尾统一检查错误。
	// 空挂载表得到未挂载结果，不构造默认设备。
	scanner := bufio.NewScanner(strings.NewReader(string(data)))
	var mounts []mount
	for scanner.Scan() {
		fields := strings.Fields(scanner.Text())
		// 可选 mountinfo 字段数量不固定，必须定位独立的分隔符。
		// 分隔符之后至少需要文件系统、源和超级块选项。
		separator := -1
		for i, value := range fields {
			if value == "-" {
				separator = i
				break
			}
		}
		if len(fields) < 10 || separator < 6 || separator+3 >= len(fields) {
			return nil, errors.New("invalid mount inventory line")
		}
		// major:minor 必须由恰好两个十进制无符号数构成。
		// 不能把解析失败的设备号回退为根文件系统或零设备。
		identity := strings.Split(fields[2], ":")
		if len(identity) != 2 {
			return nil, errors.New("invalid mount device identity")
		}
		major, e1 := strconv.ParseUint(identity[0], 10, 32)
		minor, e2 := strconv.ParseUint(identity[1], 10, 32)
		// 挂载路径中的空格被内核转义，先解码再比较路径边界。
		// 遇到未知转义时拒绝整表，避免遗漏真实覆盖关系。
		root, e3 := unescape(fields[3])
		point, e4 := unescape(fields[4])
		if e1 != nil || e2 != nil || e3 != nil || e4 != nil || !filepath.IsAbs(point) {
			return nil, errors.New("invalid mount path or device number")
		}
		// VFS 与超级块任一只读标志都使录像不可用。
		// 完整逗号项比较，不把其他选项的子串当作 ro。
		readOnly := option(fields[5], "ro") || option(fields[separator+3], "ro")
		// 每行仅保留本次身份与容量检查所需字段。
		// mount source 和可选标签不会进入诊断输出。
		mounts = append(mounts, mount{point: point, root: root, kind: fields[separator+1], major: uint32(major), minor: uint32(minor), readOnly: readOnly, vfsOptions: fields[5], fsOptions: fields[separator+3]})
	}
	// 扫描器超限也是失败，不能把已读前半张表当作完整快照。
	if err := scanner.Err(); err != nil {
		return nil, fmt.Errorf("scan mount inventory: %w", err)
	}
	return mounts, nil
}

// option 按独立项匹配 mountinfo 中的文件系统选项。
func option(options, name string) bool {
	for _, value := range strings.Split(options, ",") {
		if value == name {
			return true
		}
	}
	return false
}

// unescape 只接受内核对空格、制表符、换行和反斜杠的四种转义。
// 未知或不完整转义不按原文猜测，以免选错挂载点。
func unescape(value string) (string, error) {
	var out strings.Builder
	for i := 0; i < len(value); i++ {
		if value[i] != '\\' {
			out.WriteByte(value[i])
			continue
		}
		if i+3 >= len(value) {
			return "", errors.New("short mount escape")
		}
		// 转义必须刚好匹配内核的固定八进制形式，不能接受任意字符替换。
		// 输入已经过长度检查，下面切片不会越界。
		escaped := value[i : i+4]
		decoded, ok := map[string]byte{"\\040": ' ', "\\011": '\t', "\\012": '\n', "\\134": '\\'}[escaped]
		// 路径解码失败必须使整条挂载记录失效，不能保留含歧义的名字。
		if !ok {
			return "", errors.New("unknown mount escape")
		}
		out.WriteByte(decoded)
		i += 3
	}
	return out.String(), nil
}

// selectMount 要求独立挂载点、整个分区和完全相符的块设备身份。
// 对堆叠挂载、录像路径上的嵌套挂载或 bind 子树一律拒绝。
func selectMount(mounts []mount, o Options, major, minor uint32) (mount, string) {
	var selected mount
	// 同名挂载多次出现时无法可靠判定可见层，保守拒绝。
	// 子目录覆盖即使来自同一设备，也可能改变应用数据归属。
	count := 0
	for _, entry := range mounts {
		if entry.point == o.MountPoint {
			selected = entry
			count++
		}
		if beneath(entry.point, o.MountPoint) && (entry.point == o.RecordingRoot || beneath(o.RecordingRoot, entry.point)) {
			return mount{}, "nested_recording_mount"
		}
	}
	// 缺少独立挂载是正常的未就绪状态，不尝试创建挂载目录。
	// 后续必须先解决介质兼容性，再进行显式写入验收。
	if count == 0 {
		return mount{}, "device_not_mounted"
	}
	if count != 1 {
		return mount{}, "ambiguous_mount_point"
	}
	// 只接受整个文件系统根，避免把已挂载卷的任意子树当成专用卷。
	if selected.root != "/" {
		return mount{}, "partition_subtree_mount"
	}
	if selected.major != major || selected.minor != minor {
		return mount{}, "wrong_mounted_device"
	}
	// VFS 或超级块任一只读即可阻止录制，不能依赖调用者是 root。
	// 不尝试通过重新挂载改变设备当前保护状态。
	if selected.readOnly {
		return mount{}, "read_only_mount"
	}
	return selected, ""
}

// openDirectory 从根目录开始逐层只读打开，不跟随任何符号链接。
// 失败只关闭已拥有的描述符，不创建或清除路径。
func openDirectory(path string) (int, error) {
	fd, err := unix.Open("/", unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
	// 无法取得起点时不再尝试其他目录，也不从工作目录开始解析。
	if err != nil {
		return -1, err
	}
	// 参数校验已排除相对路径和点号组件。
	// 每次 openat 都以刚刚持有的目录为基准，不再次拼接绝对路径。
	for _, component := range strings.Split(strings.TrimPrefix(path, "/"), "/") {
		next, openErr := unix.Openat(fd, component, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
		// 取得下一级句柄后即释放父级，最大同时持有两个目录描述符。
		// 失败也释放父级，避免路径深度放大文件句柄占用。
		unix.Close(fd)
		if openErr != nil {
			return -1, openErr
		}
		fd = next
	}
	return fd, nil
}
