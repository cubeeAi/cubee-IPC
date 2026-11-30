// 本文件验证录像预检的拒绝边界，不生成模拟硬件成功结论。
// 测试卷只由内存挂载表和临时目录组成，不访问真实 TF 卡。
package storage

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"golang.org/x/sys/unix"
)

// TestStoragePathBoundary 覆盖根分区、前缀碰撞、相对路径和控制字符。
// 非法路径必须在介质读取之前拒绝，不能隐式规范化为另一个目标。
// 正常路径只表示格式合法，尚未证明设备存在。
// 录像目录不能等于整个挂载点，以免与其他卡内用途混淆。
func TestStoragePathBoundary(t *testing.T) {
	// 正常样例的目录严格位于独立挂载点之下。
	// 三项位置全部为绝对路径，不依赖测试的当前目录。
	good := Options{"/dev/mmcblk0p1", "/mnt/card", "/mnt/card/cubee/recordings"}
	if err := good.Validate(); err != nil {
		t.Fatal(err)
	}
	// 下列每种输入都可能把录像导向非预期存储。
	// 即使字符串前缀相同，也不能视为合法路径包含关系。
	for _, bad := range []Options{
		// 根分区不能被当作存储卡。
		{good.Device, "/", "/cubee/recordings"},
		// 挂载点名字的相似前缀不能越过目录边界。
		{good.Device, "/mnt/card", "/mnt/card-old/recordings"},
		// 应用路径不能直接接管整个卷根。
		{good.Device, "/mnt/card", "/mnt/card"},
		// 点号组件不能被静默清理后接受。
		{good.Device, "/mnt/card", "/mnt/card/../recordings"},
		{good.Device, "/mnt/card", "recordings"},
		{good.Device, "/mnt/card", "/mnt/card/record\n"},
	} {
		// 失败应在纯参数阶段出现，不依赖真实介质才能发现路径越界。
		if err := bad.Validate(); err == nil {
			t.Fatalf("accepted unsafe target: %+v", bad)
		}
	}
}

// TestMountInventoryIdentity 验证挂载身份、只读状态和嵌套覆盖。
// 字符串来自 Linux mountinfo 格式，不读取真实挂载表。
// 即使路径名称相同，设备号不符也必须拒绝。
// 堆叠或子树挂载不能被当作整个预期分区。
// 所有失败分支使用明确原因，不允许回退根分区。
func TestMountInventoryIdentity(t *testing.T) {
	// 正常挂载记录包含真实格式的设备号、卷根、挂载和超级块选项。
	// 该内存输入不表示主机或板卡存在这张卡。
	line := "35 25 179:1 / /mnt/card rw,nosuid - vfat /dev/mmcblk0p1 rw\n"
	mounts, err := parseMounts(strings.NewReader(line))
	if err != nil {
		t.Fatal(err)
	}
	options := Options{"/dev/mmcblk0p1", "/mnt/card", "/mnt/card/cubee/recordings"}
	if _, reason := selectMount(mounts, options, 179, 1); reason != "" {
		t.Fatal(reason)
	}
	// 每个用例只改变相关风险条件，便于识别遗漏的拒绝边界。
	// 比较明确的失败原因，避免错误路径被另一条拒绝偶然掩盖。
	cases := []struct {
		name, table, reason string
		major, minor        uint32
	}{
		{"missing", "", "device_not_mounted", 179, 1},
		{"wrong_device", line, "wrong_mounted_device", 8, 1},
		{"vfs_ro", strings.Replace(line, "rw,nosuid", "ro,nosuid", 1), "read_only_mount", 179, 1},
		{"super_ro", strings.TrimSuffix(line, "rw\n") + "ro\n", "read_only_mount", 179, 1},
		{"stacked", line + line, "ambiguous_mount_point", 179, 1},
		{"bind_subtree", strings.Replace(line, " / /mnt", " /subtree /mnt", 1), "partition_subtree_mount", 179, 1},
		{"nested", line + "36 35 8:1 / /mnt/card/cubee rw - ext4 /dev/sda1 rw\n", "nested_recording_mount", 179, 1},
	}
	// 子测试共享不可变输入，不共享被修改的挂载状态。
	// 所有选择操作都只处理解析后的内存数据。
	for _, test := range cases {
		t.Run(test.name, func(t *testing.T) {
			entries, err := parseMounts(strings.NewReader(test.table))
			if err != nil {
				t.Fatal(err)
			}
			if _, reason := selectMount(entries, options, test.major, test.minor); reason != test.reason {
				t.Fatalf("reason=%q want=%q", reason, test.reason)
			}
		})
	}
}

// TestMountEscapesAndLimits 验证路径中空格、反斜杠及外部长度上限。
// 非法转义、非数字设备号和缺失字段必须整体失败。
// 不接受截断后的部分清单，因为它可能遗漏覆盖录像目录的挂载。
// 正常转义必须还原为真实路径，再参与身份匹配。
func TestMountEscapesAndLimits(t *testing.T) {
	// 转义后的挂载点必须与含空格的真实目录名称一致。
	// 不能把内核反斜杠序列误当作普通文件名。
	entries, err := parseMounts(strings.NewReader("35 25 179:1 / /mnt/card\\040data rw - vfat /dev/mmcblk0p1 rw\n"))
	if err != nil || len(entries) != 1 || entries[0].point != "/mnt/card data" {
		t.Fatalf("escaped mount: %+v %v", entries, err)
	}
	// 超限清单必须整体失败，不能保留可误判的前半部分。
	// 非法设备号和缺失字段也不能自动补全。
	for _, input := range []string{
		"35 25 x:1 / /mnt/card rw - vfat /dev/mmcblk0p1 rw\n",
		"35 25 179:1 / /mnt/card\\999 rw - vfat /dev/mmcblk0p1 rw\n",
		"35 25 179:1 / /mnt/card rw - vfat /dev/mmcblk0p1\n",
		strings.Repeat("x", 256*1024+1),
	} {
		if _, err := parseMounts(strings.NewReader(input)); err == nil {
			t.Fatal("accepted malformed mount inventory")
		}
	}
}

// TestProbeDoesNotCreateOrAcceptOrdinaryFiles 覆盖非块设备和目录缺失。
// 本测试把普通空文件作为错误设备输入，不模拟硬件帧或存储成功。
// 即使设备参数可读，程序也不能创建录像目录。
// 返回结构同时说明失败原因，供现场脚本识别。
func TestProbeDoesNotCreateOrAcceptOrdinaryFiles(t *testing.T) {
	// 所有测试文件位于 testing 管理的独立目录，结束后自动清理。
	// 不使用 /dev/mmcblk0p1 或生产挂载点。
	root := t.TempDir()
	device := filepath.Join(root, "device")
	if err := os.WriteFile(device, nil, 0600); err != nil {
		t.Fatal(err)
	}
	target := filepath.Join(root, "card", "recordings")
	// 普通文件即使可以打开，也必须在读取签名前拒绝。
	// 缺失的录像目录保持缺失，证明预检没有创建副作用。
	result, err := Probe(Options{device, filepath.Join(root, "card"), target})
	if err != nil || result.Ready || result.Reason != "not_block_device" {
		t.Fatalf("%+v %v", result, err)
	}
	// 检查父目录而非只检查叶子，连准备目录也不允许隐式创建。
	if _, err := os.Stat(filepath.Dir(target)); !os.IsNotExist(err) {
		t.Fatal("probe created or inspected unexpected path", err)
	}
}

// TestDirectoryWalkRejectsAncestorSymlink 验证逐层目录打开的所有权边界。
// 临时树中的链接指向可读真实目录，但仍必须拒绝。
// 正常真实目录允许只读打开，并由调用者关闭唯一描述符。
// 此检查不更改用户目录内容或权限。
func TestDirectoryWalkRejectsAncestorSymlink(t *testing.T) {
	root := t.TempDir()
	real := filepath.Join(root, "real")
	if err := os.Mkdir(real, 0700); err != nil {
		t.Fatal(err)
	}
	// 链接指向真实可读目录，失败原因必须是拒绝链接而非目标不存在。
	alias := filepath.Join(root, "alias")
	if err := os.Symlink(real, alias); err != nil {
		t.Fatal(err)
	}
	if fd, err := openDirectory(alias); err == nil {
		unix.Close(fd)
		t.Fatal("followed ancestor symlink")
	}
	// 对照组确认逐层打开可处理正常目录，避免实现无条件拒绝。
	// 测试接管返回的唯一描述符并显式关闭。
	fd, err := openDirectory(real)
	if err != nil {
		t.Fatal(err)
	}
	unix.Close(fd)
}

// TestBootSignatureReportsOnlyType 保证原始扇区内容不会进入诊断报告。
// 类型提示不等于文件系统损坏检查，也不意味着可以写入。
// 未知或短扇区明确保留 unknown。
// 测试用人工扇区，无用户数据。
func TestBootSignatureReportsOnlyType(t *testing.T) {
	// 先构造 exFAT 提示，再清空并构造 FAT32，防止旧字节干扰。
	// 短扇区单独测试，确保固定偏移读取前有边界检查。
	sector := make([]byte, 512)
	copy(sector[3:11], "EXFAT   ")
	// 报告只保留预定义类型，不能包含卷标、路径或扇区其他数据。
	if signature(sector) != "exfat" {
		t.Fatal("exfat signature")
	}
	// 清零后重新构造另一个类型，验证识别不依赖上次诊断状态。
	clear(sector)
	copy(sector[82:90], "FAT32   ")
	if signature(sector) != "fat32" || signature(sector[:100]) != "unknown" {
		t.Fatal("fat32 signature")
	}
}

// TestFATVolumeSerial 验证不同 FAT 扩展头的偏移和零值，损坏或未知格式均省略。
func TestFATVolumeSerial(t *testing.T) {
	const expected uint32 = 0x01AB32CD
	for _, test := range []struct {
		filesystem           string
		idOffset, typeOffset int
	}{{"FAT12", 39, 54}, {"FAT16", 39, 54}, {"FAT32", 67, 82}} {
		t.Run(test.filesystem, func(t *testing.T) {
			var sector [512]byte
			copy(sector[test.typeOffset:], test.filesystem+"   ")
			sector[510], sector[511] = 0x55, 0xaa
			sector[test.idOffset-1] = 0x29
			binary.LittleEndian.PutUint32(sector[test.idOffset:], expected)
			if got, ok := fatVolumeSerial(sector[:]); !ok || got != expected {
				t.Fatalf("read %s serial = %08X, known = %v", test.filesystem, got, ok)
			}
			// 全零仍是合法序列，是否已知取决于签名和挂载核对。
			binary.LittleEndian.PutUint32(sector[test.idOffset:], 0)
			if got, ok := fatVolumeSerial(sector[:]); !ok || got != 0 {
				t.Fatalf("read zero serial = %08X, known = %v", got, ok)
			}
			sector[test.idOffset-1] = 0
			if _, ok := fatVolumeSerial(sector[:]); ok {
				t.Fatal("accepted serial without extended BPB signature")
			}
		})
	}
	if _, ok := fatVolumeSerial(make([]byte, 511)); ok {
		t.Fatal("accepted truncated boot sector")
	}
}
