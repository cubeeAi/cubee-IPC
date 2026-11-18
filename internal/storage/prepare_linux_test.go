// 本文件使用人工 BPB、内存挂载表和真实临时目录验证自动准备的拒绝边界。
// 不调用 mount、格式化或读取主机真实块设备；主机结果不代表实卡挂载验收。
// 身份匹配测试不向产品注入假数据，也没有能从配置启用的测试后端。
// 测试入口直接调用纯校验或局部目录函数，公开 Prepare 仍要求 root 和真实块设备。
// 人工 BPB 只包含检查所需的固定头部，没有 FAT 表或可挂载的媒体内容。
// 挂载清单来自字符串，用于验证拒绝决策，不能当作已挂载卷的硬件证据。
// 目录回归使用 testing 自动回收的私有临时树，不操作 /dev 或 /mnt 下的实际卷。
// 真正的 proc FD 挂载语义另在主机私有命名空间验证，实卡挂载仍须上板验收。
package storage

import (
	"context"
	"encoding/binary"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"golang.org/x/sys/unix"
)

// mountTestIdentity 提供完整的人工专用卡合同，仅用于纯参数及元数据验证。
// 这些值不绑定用户板卡，生产配置不会从测试中取得默认身份。
func mountTestIdentity() MountIdentity {
	// 身份值刻意与用户卡不同，避免测试默认配置成为另一条生产授权路径。
	// 起点和大小仅表达一个合法范围，不能据此宣称介质存在或容量已测量。
	return MountIdentity{CardCID: "00112233445566778899aabbccddeeff", VolumeID: "1234abcd", StartSector: 32768, Sectors: 244244480}
}

// mountTestOptions 保持三个绝对路径的原有边界约束。
// 有效参数不等同于设备存在，测试不会真正打开这个设备名称。
func mountTestOptions() Options {
	// 路径满足原有绝对路径和严格子目录规则，本文件没有按此路径创建文件。
	// 后续负例仅改变某个字段，确保错误来自待验证的约束。
	return Options{Device: "/dev/mmcblk0p1", MountPoint: "/mnt/card", RecordingRoot: "/mnt/card/cubee/recordings"}
}

// fatTestSector 构造最小引导元数据，不构造可供内核挂载的完整文件系统。
// 所有字节仅用于检查固定偏移和整数范围，不携带用户录像或设备秘密。
func fatTestSector() []byte {
	// 固定 512 字节缓冲避免外部长度影响分配；签名及 BPB 字段按标准小端写入。
	// 其余字节保持零值，测试不复制真实用户卡的扇区或媒体。
	// 文件系统完整性和断电一致性不属于这份人工头部能够证明的内容。
	data := make([]byte, 512)
	binary.LittleEndian.PutUint16(data[11:13], 512)
	data[13], data[16], data[66] = 64, 2, 0x29
	binary.LittleEndian.PutUint16(data[14:16], 32)
	binary.LittleEndian.PutUint32(data[32:36], uint32(mountTestIdentity().Sectors))
	binary.LittleEndian.PutUint32(data[36:40], 30000)
	binary.LittleEndian.PutUint32(data[44:48], 2)
	binary.LittleEndian.PutUint32(data[67:71], 0x1234abcd)
	copy(data[82:90], "FAT32   ")
	data[510], data[511] = 0x55, 0xaa
	return data
}

// TestMountIdentityAndFATRejectChangedCard 验证身份和文件系统合同须同时成立。
// 路径、卷标或可写容量都不能替代已登记 CID、序列和边界。
// 各负例修改独立副本，避免一个错误遮盖另一个错误的断言。
func TestMountIdentityAndFATRejectChangedCard(t *testing.T) {
	// 先确认正常人工合同可通过，再施加错误，防止测试因基线本就无效而假成功。
	// 所有方法均纯读取输入，不允许“修复”夹具后返回成功。
	identity, options := mountTestIdentity(), mountTestOptions()
	if err := identity.Validate(options); err != nil {
		t.Fatal(err)
	}
	if err := verifyFAT32Identity(fatTestSector(), identity); err != nil {
		t.Fatal(err)
	}
	// 分区边界与内核实际对象核对；不能只读出相同 CID 就认为是同一分区。
	if err := matchCardAttributes(identity, identity.CardCID, "1", "1", "32768", "244244480"); err != nil {
		t.Fatal(err)
	}
	// 分别替换 CID、分区号、起点、长度及数字格式，覆盖同插槽与同卡错分区情形。
	// 只检查卷签名或总容量的实现会在这里错误接受部分案例。
	// 身份比较以错误表示拒绝，不应顺手重新登记测试给出的新值。
	for _, values := range [][4]string{
		{strings.Repeat("f", 32), "1", "32768", "244244480"},
		{identity.CardCID, "2", "32768", "244244480"},
		{identity.CardCID, "1", "0", "244244480"},
		{identity.CardCID, "1", "32768", "244244479"},
		{identity.CardCID, "1", "not-a-number", "244244480"},
	} {
		if err := matchCardAttributes(identity, values[0], values[1], "1", values[2], values[3]); err == nil {
			t.Fatal("accepted changed card attributes")
		}
	}
	// FAT 序列、总长度、签名及簇字段分别破坏，均须在挂载前失败。
	// 每次从原始好扇区重新构造，故障之间没有累积依赖。
	// 低字节原本为零的字段须改高字节，确保负例确实改变了待验证值。
	// 此检查用于保证挂载前拒绝错误格式，不是完整 FAT 诊断或修复测试。
	for _, change := range []func([]byte){
		func(b []byte) { b[67] ^= 1 }, func(b []byte) { b[32] ^= 1 }, func(b []byte) { b[510] = 0 },
		func(b []byte) { b[82] = 'X' }, func(b []byte) { b[13] = 3 }, func(b []byte) { b[66] = 0 },
		func(b []byte) { b[42] = 1 }, func(b []byte) { b[12] = 0 },
	} {
		sector := fatTestSector()
		change(sector)
		if err := verifyFAT32Identity(sector, identity); err == nil {
			t.Fatal("accepted invalid FAT identity or BPB")
		}
	}
	// 截断首扇区要在任何固定偏移访问之前拒绝，不能触发切片越界。
	if err := verifyFAT32Identity(make([]byte, 40), identity); err == nil {
		t.Fatal("accepted short boot sector")
	}
}

// TestMountIdentityRequiresExplicitMMCPartition 拒绝整卡、U 盘及不完整授权。
// Validate 是纯函数，构造或查询配置不得因此访问块设备。
func TestMountIdentityRequiresExplicitMMCPartition(t *testing.T) {
	// 只有 MMC 分区可取得自动权限，整卡和 U 盘不得作为便利替代。
	// 路径别名即使清洗后能指向同一节点，也必须在纯参数阶段明确失败。
	// 生产的设备开口限制与一般 Probe 不同，自动行为必须绑定明确的 MMC 分区。
	// 即使普通路径或 U 盘格式合法，也不能获得自动挂载授权。
	options := mountTestOptions()
	for _, device := range []string{"/dev/mmcblk0", "/dev/sda1", "/dev/mmcblk0p0", "/dev/../dev/mmcblk0p1"} {
		options.Device = device
		if err := mountTestIdentity().Validate(options); err == nil {
			t.Fatal("accepted unsafe automatic device", device)
		}
	}
	// 自动权限必须绑定完整身份，不能把空对象当成“接受任意 TF 卡”。
	options = mountTestOptions()
	// 旧配置的空对象不应变成通配授权，必须给出完整 CID、序列和分区范围。
	// 容量字段小于最小合法分区时，错误不能拖到实际 mount 才被发现。
	identity := mountTestIdentity()
	identity.CardCID = ""
	if err := identity.Validate(options); err == nil {
		t.Fatal("accepted missing CID")
	}
	identity = mountTestIdentity()
	identity.VolumeID = "xx34abcd"
	if err := identity.Validate(options); err == nil {
		t.Fatal("accepted invalid volume serial")
	}
	identity = mountTestIdentity()
	identity.Sectors = 1
	if err := identity.Validate(options); err == nil {
		t.Fatal("accepted impossible partition size")
	}
	// 已取消任务在 root 检查与设备打开之前退出，不需要真实主机块设备。
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	if _, err := Prepare(ctx, options, mountTestIdentity()); !errors.Is(err, context.Canceled) {
		t.Fatal(err)
	}
}

// TestPreparedMountRejectsConflictingAndPublicMounts 覆盖可复用与未挂载的不同状态。
// 现有错误卷、只读卷和权限不足的卷不能通过自动 remount 被静默修改。
// 相同设备另处挂载及嵌套挂载都拒绝，避免 FAT 出现多写视图。
func TestPreparedMountRejectsConflictingAndPublicMounts(t *testing.T) {
	// 基线包含整个分区根、正确设备号和固定隔离选项，表示允许安全复用的内存状态。
	// 它不会设置系统就绪文件，也不对主机真实挂载做任何变更。
	// 设备未挂载与挂错设备有不同结果，调用者不能把所有 false 都当成允许 mount。
	// 正常清单含全部私有掩码和错误转只读策略，避免正例缺省偷偷放宽条件。
	// 实际挂载对象不在主机创建，选择器只处理这份解析后的独立记录。
	line := "35 25 179:1 / /mnt/card rw,nosuid,nodev,noexec,noatime - vfat /dev/mmcblk0p1 rw,fmask=0177,dmask=0077,errors=remount-ro\n"
	device := unix.Mkdev(179, 1)
	for _, test := range []struct {
		name, table   string
		ready, failed bool
	}{
		// 未挂载允许后续准备；其余故障必须报告错误并保留现有状态。
		// 权限案例检测的是 FAT 超级块实际掩码，不能靠创建文件时写 0600 掩盖。
		// 嵌套卷即使来自同设备仍应拒绝，避免把子树当成独立专用根。
		{"unmounted", "", false, false}, {"prepared", line, true, false},
		{"wrong_device", strings.Replace(line, "179:1", "8:1", 1), false, true},
		{"read_only", strings.Replace(line, "rw,nosuid", "ro,nosuid", 1), false, true},
		{"executable", strings.Replace(line, ",noexec", "", 1), false, true},
		{"public_files", strings.Replace(line, "fmask=0177", "fmask=0022", 1), false, true},
		{"public_dirs", strings.Replace(line, "dmask=0077", "dmask=0000", 1), false, true},
		{"continue_errors", strings.Replace(line, "errors=remount-ro", "errors=continue", 1), false, true},
		{"stacked", line + line, false, true},
		{"elsewhere", strings.ReplaceAll(line, "/mnt/card", "/other-card"), false, true},
		{"nested", line + "36 35 179:1 / /mnt/card/cubee rw - vfat /dev/mmcblk0p1 rw\n", false, true},
	} {
		// 每个用例先经过真实解析器再进入决策，不能直接构造对象绕过字段解析。
		// 同时断言 ready 和 error，避免一个故障被当成普通未挂载而触发写操作。
		// 同时断言布尔状态和错误，未挂载允许准备，冲突则必须保留明确失败。
		// 两者不能都返回 false,nil，否则上层会把错误卷覆盖成新挂载。
		t.Run(test.name, func(t *testing.T) {
			entries, err := parseMounts(strings.NewReader(test.table))
			if err != nil {
				t.Fatal(err)
			}
			ready, err := preparedMount(entries, mountTestOptions(), device)
			if ready != test.ready || (err != nil) != test.failed {
				t.Fatal(ready, err)
			}
		})
	}
	// 内核可能省略前导零；重复、错误进制和空值仍须拒绝。
	if !mountMask("rw,fmask=177", "fmask", 0177) || mountMask("fmask=0177,fmask=177", "fmask", 0177) || mountMask("fmask=999", "fmask", 0177) {
		t.Fatal("invalid mask handling")
	}
}

// TestMountPointCannotHideFilesOrFollowLinks 使用真实临时目录检查写入边界。
// 即使目标可写，已有文件也不得被新挂载隐藏；软链接不被当作目录。
// 此用例不执行 mount，因此不改变主机挂载命名空间。
func TestMountPointCannotHideFilesOrFollowLinks(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, "card")
	// 首次准备仅在临时父目录下创建一个空叶子，返回 FD 后由测试关闭。
	// 随后放入用户文件，使拒绝路径面对真实存在的数据，而非不可访问的空路径。
	// 第一次创建空挂载点用于验证允许路径；之后写入文件模拟已有 NAND 内容。
	// 再次准备必须失败，不能隐藏文件或通过删除它让测试变成空目录。
	// 空挂载点仅创建最后一级；测试不要求或执行真实文件系统挂载。
	// 句柄关闭后再注入数据，保证第二次检查面对的是实际已有内容。
	// 临时树由本用例拥有，结束时不影响其他测试或用户存储。
	directory, err := emptyMountPoint(path)
	if err != nil {
		t.Fatal(err)
	}
	directory.Close()
	if err = os.WriteFile(filepath.Join(path, "preserve"), []byte("user data"), 0600); err != nil {
		t.Fatal(err)
	}
	if file, err := emptyMountPoint(path); err == nil {
		file.Close()
		t.Fatal("accepted nonempty mount point")
	}
	// 文件内容仍在，拒绝路径不能通过清空原目录来让下一次尝试通过。
	data, err := os.ReadFile(filepath.Join(path, "preserve"))
	if err != nil || string(data) != "user data" {
		t.Fatal("mount preparation changed existing data", err)
	}
	// 软链接目标本身存在且可读，失败不能归因于目标缺失。
	// 即使链接指向同一个测试目录，也不能绕过 NOFOLLOW 的对象身份约束。
	alias := filepath.Join(root, "alias")
	if err = os.Symlink(path, alias); err != nil {
		t.Fatal(err)
	}
	if file, err := emptyMountPoint(alias); err == nil {
		file.Close()
		t.Fatal("followed mount symlink")
	}
}

// TestRecordingTreeRejectsWrongFilesystemAndSymlinks 只测试逐级目录创建函数。
// 测试直接传真实临时目录的 st_dev，不将它冒充公开 Prepare 的块设备成功。
// 生产入口在调用该函数前仍须完成 CID、FAT 和可见挂载验证。
func TestRecordingTreeRejectsWrongFilesystemAndSymlinks(t *testing.T) {
	root := t.TempDir()
	// testing 子目录受主机 umask 影响；本夹具显式模拟 FAT 私有目录权限。
	if err := os.Chmod(root, 0700); err != nil {
		t.Fatal(err)
	}
	var stat unix.Stat_t
	if err := unix.Stat(root, &stat); err != nil {
		t.Fatal(err)
	}
	// 生产中设备号来自已打开分区的 rdev，本测试只借临时目录的 dev 验证局部边界。
	// 这种替身不能通过公开 Prepare 的块设备、CID 和 FAT 校验。
	options := Options{Device: "/dev/mmcblk0p1", MountPoint: root, RecordingRoot: filepath.Join(root, "cubee/recordings")}
	// 错误设备必须在第一层 mkdir 前失败，防止未挂载时在 NAND 造目录。
	// 错误设备号与真实临时根只差一位，保证路径本身仍有效可访问。
	// 错误必须来自身份约束，不能被路径缺失掩盖。
	if err := prepareRecordingTree(context.Background(), options, uint64(stat.Dev)^1); err == nil {
		t.Fatal("accepted wrong filesystem")
	}
	if _, err := os.Stat(filepath.Join(root, "cubee")); !os.IsNotExist(err) {
		t.Fatal("created tree before device check")
	}
	// 正常目录重复准备是幂等操作，不清空已经存在的录像目录。
	if err := prepareRecordingTree(context.Background(), options, uint64(stat.Dev)); err != nil {
		t.Fatal(err)
	}
	// 幂等重开必须保留已有文件内容，不允许以重建目录或清空历史换取成功。
	// 这是正常重启后恢复已有录像目录的基本要求。
	keep := filepath.Join(options.RecordingRoot, "preserve.mp4")
	if err := os.WriteFile(keep, []byte("preserve"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := prepareRecordingTree(context.Background(), options, uint64(stat.Dev)); err != nil {
		t.Fatal(err)
	}
	if data, err := os.ReadFile(keep); err != nil || string(data) != "preserve" {
		t.Fatal("existing recording changed", err)
	}
	// 祖先软链接即使指向同一文件系统也必须拒绝，不允许改走其他应用目录。
	// 链接与目标同属一个文件系统，故只检查 st_dev 的实现仍可能错误放行。
	// NOFOLLOW 与固定挂载 ID 必须共同保护每一级组件。
	alias := filepath.Join(root, "alias")
	if err := os.Symlink(filepath.Join(root, "cubee"), alias); err != nil {
		t.Fatal(err)
	}
	options.RecordingRoot = filepath.Join(alias, "new-recordings")
	if err := prepareRecordingTree(context.Background(), options, uint64(stat.Dev)); err == nil {
		t.Fatal("followed recording ancestor symlink")
	}
	// 挂载根本身不私有时，第一层目录也不能创建，避免先写入再检查权限。
	// 根目录权限检查必须先于第一个子目录创建，不能先写后拒绝。
	// 非私有根即使设备号正确也不足以授权准备。
	public := filepath.Join(root, "public-mount")
	if err := os.Mkdir(public, 0755); err != nil {
		t.Fatal(err)
	}
	publicOptions := Options{Device: options.Device, MountPoint: public, RecordingRoot: filepath.Join(public, "recordings")}
	if err := prepareRecordingTree(context.Background(), publicOptions, uint64(stat.Dev)); err == nil {
		t.Fatal("accepted public mount root")
	}
	if _, err := os.Stat(publicOptions.RecordingRoot); !os.IsNotExist(err) {
		t.Fatal("created directory before mount root privacy check")
	}
	// 当前挂载被改成非私有目录也应报错，不执行 chmod 伪造安全状态。
	// 该权限变化只发生在测试临时树，产品函数不负责修改它来逃避拒绝。
	// 结束后由 testing 清理，测试不会递归删除任何用户配置的挂载目录。
	if err := os.Chmod(filepath.Join(root, "cubee"), 0755); err != nil {
		t.Fatal(err)
	}
	// 先前合法的已有目录被改为公共权限时，再次准备应拒绝而非自动 chmod。
	// 程序不能替管理员猜测新权限是否允许继续保存私有录像。
	options.RecordingRoot = filepath.Join(root, "cubee/recordings")
	if err := prepareRecordingTree(context.Background(), options, uint64(stat.Dev)); err == nil {
		t.Fatal("accepted public directory")
	}
}
