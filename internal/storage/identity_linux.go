// 本文件核对自动挂载所需的实卡身份，不负责挂载、格式化或修复。
// 路径和设备号只标识插槽，CID、卷序列与分区边界共同绑定已准备的专用卡。
// 自动权限独立于 recording.enabled：旧配置不登记身份就继续要求外部预先挂载。
// 本层不依赖 MQTT、网络或媒体 SDK，核对失败不会启动传感器。
// CID 标识卡，卷序列标识格式化代际；分区起点和长度约束介质上的确切范围。
// 四项必须同时匹配，避免同一插槽换卡或旧配置指向新文件系统。
// 识别时不向日志输出原始引导扇区、文件内容或完整配置。
// FAT32 BPB 的隐藏扇区字段不用于推断起点，实际起点读取内核 sysfs。
package storage

import (
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"unsafe"

	"golang.org/x/sys/unix"
)

// mmcPartition 只接受明确的 MMC 分区节点，不能把整卡或 U 盘作为自动目标。
// 捕获组区分控制器名称与分区号；所有字段仍需与内核 sysfs 实际对象核对。
var mmcPartition = regexp.MustCompile(`^/dev/(mmcblk[0-9]+)p([1-9][0-9]*)$`)

// MountIdentity 是用户显式登记的专用卡身份，缺省不授予挂载权限。
// 复制或换卡后必须重新登记，不自动把任何可写 FAT 卡当成已有录像介质。
// 标识不是密钥；它防止操作错卡，不宣称可以鉴别克隆或恶意伪造介质。
type MountIdentity struct {
	// CardCID 是内核 MMC 驱动提供的 128 位 CID，使用 32 位十六进制文本。
	CardCID string `json:"card_cid"`
	// VolumeID 是 FAT32 引导扇区中的 32 位序列，采用八位十六进制数值文本。
	VolumeID string `json:"volume_id"`
	// StartSector 与 Sectors 使用 sysfs 约定的 512 字节扇区，不以容量估算替代。
	StartSector uint64 `json:"start_sector"`
	Sectors     uint64 `json:"sectors"`
}

// Validate 仅检查身份合同与明确的 MMC 分区路径，不读取设备。
// 所有身份字段必须完整；不允许只凭卷标或 /dev 名称启用自动挂载。
func (identity MountIdentity) Validate(options Options) error {
	if err := options.Validate(); err != nil {
		return err
	}
	// 自动挂载只支持明确的 MMC 分区，普通只读诊断仍可保留自身通用设备检查。
	// 路径保持原样校验，不把 ../ 或符号别名清洗成另一个写入目标。
	if len(options.Device) > 128 || mmcPartition.FindStringSubmatch(options.Device) == nil {
		return errors.New("automatic recording mount requires an explicit MMC partition")
	}
	// 自动目录组件与写入者使用相同叶子名约束，配置错误须在任何 mkdir 之前发现。
	if !safeLeaf(filepath.Base(options.MountPoint)) {
		return errors.New("invalid automatic recording mount point name")
	}
	relative := strings.TrimPrefix(options.RecordingRoot, options.MountPoint+"/")
	// 录像根只能由安全叶子组件构成，避免挂载成功后才发现最后一级名字非法。
	// 已经存在的只读查询路径规则不因此扩展或自动清洗。
	for _, component := range strings.Split(relative, "/") {
		if !safeLeaf(component) {
			return errors.New("invalid automatic recording directory name")
		}
	}
	// DecodeString 同时拒绝非十六进制字符；长度先限制，避免外部字符串决定分配。
	for _, field := range []struct {
		value  string
		length int
	}{{identity.CardCID, 32}, {identity.VolumeID, 8}} {
		if len(field.value) != field.length {
			return errors.New("automatic recording mount requires full card and volume identities")
		}
		if _, err := hex.DecodeString(field.value); err != nil {
			return errors.New("invalid automatic recording mount identity")
		}
	}
	// 上限覆盖正常 TF 容量，同时保证与 512 相乘及边界求和不会溢出 uint64。
	// 这里不要求重分区，也不依据这个配置写入分区表。
	if identity.StartSector == 0 || identity.Sectors < 65536 || identity.Sectors > 0xffffffff || identity.StartSector > 1<<41 {
		return errors.New("invalid automatic recording partition geometry")
	}
	return nil
}

// ValidVolumeID 检查协议中的 FAT 卷序列是否为八位 ASCII 十六进制。
func ValidVolumeID(value string) bool {
	if len(value) != 8 {
		return false
	}
	for _, c := range value {
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f' || c >= 'A' && c <= 'F') {
			return false
		}
	}
	return true
}

// fatVolumeSerial 从标准 FAT 扩展 BPB 识别卷序列。
// 扇区或扩展签名缺失时归属未知，不能上报未确认的四字节值。
func fatVolumeSerial(sector []byte) (uint32, bool) {
	if len(sector) != 512 || sector[510] != 0x55 || sector[511] != 0xaa {
		return 0, false
	}
	offset := 0
	switch {
	case signature(sector) == "fat32":
		offset = 67
	case signature(sector) == "fat16" || string(sector[54:62]) == "FAT12   ":
		offset = 39
	}
	if offset == 0 || sector[offset-1] != 0x29 {
		return 0, false
	}
	return binary.LittleEndian.Uint32(sector[offset : offset+4]), true
}

// mountedFATVolumeID 用挂载目录描述符核实引导扇区中的卷号。
// 同一块设备号可能被重新使用，只有引导扇区和目录实际所属 FAT 超级块一致才报告。
func mountedFATVolumeID(fd int, sector []byte) string {
	expected, known := fatVolumeSerial(sector)
	if !known {
		return ""
	}
	// Linux ARMv7 和主机使用 _IOR('r', 0x13, __u32)，结果写入固定宽度的本机整数。
	const fatGetVolumeID = 0x80047213
	var serial uint32
	_, _, errno := unix.Syscall(unix.SYS_IOCTL, uintptr(fd), fatGetVolumeID, uintptr(unsafe.Pointer(&serial)))
	if errno != 0 || serial != expected {
		return ""
	}
	return fmt.Sprintf("%08X", serial)
}

// readKernelValue 只读取一个短 sysfs 属性，失败不使用上一次启动的缓存。
// 路径由可信内核设备号构造，不接受卡内文件或平台下发的任意路径。
func readKernelValue(path string) (string, error) {
	file, err := os.Open(path)
	if err != nil {
		return "", fmt.Errorf("read recording device attribute: %w", err)
	}
	// 多读一字节可识别真正超限，不能把截断结果误认为完整内核属性。
	// 关闭错误同样导致本次核对失败，不把旧值或空字符串作为有效身份。
	data, readErr := io.ReadAll(io.LimitReader(file, 257))
	closeErr := file.Close()
	if readErr != nil || closeErr != nil || len(data) > 256 {
		return "", errors.New("invalid recording device attribute")
	}
	return strings.TrimSpace(string(data)), nil
}

// verifyCardIdentity 对打开的块设备核对内核映射、CID、分区号和边界。
// FD 在整个准备事务内保持打开；sysfs 查询使用其实际 major:minor，而非同名猜测。
// 最后读取同一描述符的 FAT 头，避免卡身份与另一分区内容混用。
func verifyCardIdentity(file *os.File, options Options, identity MountIdentity, device uint64) error {
	a, err := readCardAttributes(options, device)
	if err != nil {
		return err
	}
	if err = matchCardAttributes(identity, a.cid, a.partition, a.expectedPartition, a.start, a.sectors); err != nil {
		return err
	}
	// 只读取已打开分区的首扇区；内容只用于校验，不把原始引导数据写日志。
	// 首扇区校验不会改变脏卷标记，也不会写回 FSInfo 或引导备份。
	// 错误格式必须交由明确的介质维护流程处理，不自动转换成支持的类型。
	var sector [512]byte
	if _, err = file.ReadAt(sector[:], 0); err != nil {
		return fmt.Errorf("read recording FAT identity: %w", err)
	}
	return verifyFAT32Identity(sector[:], identity)
}

// cardAttributes 保存内核报告的块分区数据。格式化和自动挂载用同一份命名与设备映射检查。
type cardAttributes struct {
	cid, partition, expectedPartition, start, sectors string
}

// readCardAttributes 从已打开对象的设备号读取实际卡和分区的 sysfs 属性。
func readCardAttributes(options Options, device uint64) (cardAttributes, error) {
	link := fmt.Sprintf("/sys/dev/block/%d:%d", unix.Major(device), unix.Minor(device))
	// major:minor 来自已打开对象的 st_rdev，不能用设备节点所在的 st_dev 替代。
	// 只解析 sysfs 的受信内核链接，不跟随卡内提供的路径。
	// 设备号复用仍需后面的 CID、边界和卷序列再次确认。
	actual, err := filepath.EvalSymlinks(link)
	if err != nil {
		return cardAttributes{}, fmt.Errorf("resolve recording partition identity: %w", err)
	}
	// 路径末级名称、真实父块设备和登记分区号都必须一致。
	// 这也排除 loop、U 盘或手工创建同名设备节点映射到其他块对象的情况。
	names := mmcPartition.FindStringSubmatch(options.Device)
	if names == nil || filepath.Base(actual) != filepath.Base(options.Device) || filepath.Base(filepath.Dir(actual)) != names[1] {
		return cardAttributes{}, errors.New("recording device is not the configured MMC partition")
	}
	// 属性均来自已解析的内核对象，不能从 /dev/ 的字符串拼出另一个磁盘路径。
	cid, err := readKernelValue(filepath.Join(filepath.Dir(actual), "device/cid"))
	if err != nil {
		return cardAttributes{}, err
	}
	partition, err := readKernelValue(filepath.Join(actual, "partition"))
	if err != nil {
		return cardAttributes{}, err
	}
	start, err := readKernelValue(filepath.Join(actual, "start"))
	if err != nil {
		return cardAttributes{}, err
	}
	sectors, err := readKernelValue(filepath.Join(actual, "size"))
	if err != nil {
		return cardAttributes{}, err
	}
	return cardAttributes{cid, partition, names[2], start, sectors}, nil
}

// matchCardAttributes 是纯校验，供边界回归使用，不会返回伪造硬件数据。
// 字符串解析失败与数值不匹配都拒绝；错误不泄露卡标识本身。
func matchCardAttributes(identity MountIdentity, cid, partition, expectedPartition, start, sectors string) error {
	// 使用完整 uint64 解析 sysfs 扇区数，32 位 ARM 不经过 int 转换。
	// 错误文本只说明是哪类约束失败，不打印卡内数据或假设容量。
	first, err1 := strconv.ParseUint(start, 10, 64)
	count, err2 := strconv.ParseUint(sectors, 10, 64)
	if !strings.EqualFold(cid, identity.CardCID) || partition != expectedPartition || err1 != nil || err2 != nil || first != identity.StartSector || count != identity.Sectors {
		return errors.New("recording card identity or partition geometry changed")
	}
	return nil
}

// verifyFAT32Identity 只接受已准备的 FAT32 头和登记序列，不据签名触发转换。
// BPB 的总扇区必须与实际分区吻合，损坏或旧格式保持原状并返回错误。
// 此检查不代替 FAT 一致性检查，也不承诺脏卷在断电后仍能正常挂载。
func verifyFAT32Identity(sector []byte, identity MountIdentity) error {
	// 固定偏移访问以完整 512 字节输入为前提，短扇区直接拒绝。
	// 字符串签名只是格式合同的一部分，后续还需 BPB 版本、长度与登记序列吻合。
	if len(sector) != 512 || sector[510] != 0x55 || sector[511] != 0xaa || string(sector[82:90]) != "FAT32   " {
		return errors.New("recording partition is not the prepared FAT32 volume")
	}
	cluster := sector[13]
	// FAT32 不使用 FAT16 的根目录项数和 FAT 长度字段；版本只接受当前标准零版本。
	// 簇大小需为非零的二次幂，文件系统元数据不允许超出分区边界。
	if binary.LittleEndian.Uint16(sector[11:13]) != 512 || cluster == 0 || cluster > 128 || cluster&(cluster-1) != 0 ||
		binary.LittleEndian.Uint16(sector[14:16]) == 0 || sector[16] < 1 || sector[16] > 2 ||
		binary.LittleEndian.Uint16(sector[17:19]) != 0 || binary.LittleEndian.Uint16(sector[19:21]) != 0 ||
		binary.LittleEndian.Uint16(sector[22:24]) != 0 || binary.LittleEndian.Uint32(sector[36:40]) == 0 ||
		binary.LittleEndian.Uint16(sector[42:44]) != 0 || binary.LittleEndian.Uint32(sector[44:48]) < 2 || sector[66] != 0x29 {
		return errors.New("recording FAT32 geometry or version is invalid")
	}
	// 保留区及两份 FAT 的长度先用 uint64 求和，拒绝超过分区的元数据。
	// 这里只验证挂载前能确认的 BPB 边界，不读取或修复整张 FAT。
	// 总扇区是 FAT32 的 32 位字段，配置的扇区上限与此一致。
	// 乘法和加法提升到 uint64，不能在 ARMv7 上由 FAT 长度触发整数回绕。
	// 匹配头部只证明可尝试挂载，最终还须内核挂载及目录后置检查通过。
	metadata := uint64(binary.LittleEndian.Uint16(sector[14:16])) + uint64(sector[16])*uint64(binary.LittleEndian.Uint32(sector[36:40]))
	if metadata >= identity.Sectors {
		return errors.New("recording FAT32 metadata exceeds partition")
	}
	// FAT 序列按小端读取后转为规范十六进制数值，避免把字节显示顺序误当序列。
	// 格式化会改变该代际；程序拒绝旧授权，不替用户接受新卡内容。
	if uint64(binary.LittleEndian.Uint32(sector[32:36])) != identity.Sectors ||
		!strings.EqualFold(fmt.Sprintf("%08x", binary.LittleEndian.Uint32(sector[67:71])), identity.VolumeID) {
		return errors.New("recording FAT32 volume identity changed")
	}
	return nil
}
