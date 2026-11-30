// 用稀疏镜像和带计数的写入器验证 FAT 操作边界，不借用现场用户的介质或录像。
// 固定几何保持 FAT32 簇数下限与两份镜像关系，全部偏移可以与生产校验路径对照。
// 通过保留的非零字节检查数据区没有被触碰，不用虚构的挂载结果替代实板验证。
// 测试在临时目录生成备份，故意中断的状态可供下一阶段真实从文件重读。
// 错误分支同时检查原因与未创建写计划，避免把返回错误误解为一定没有副作用。
package storage

import (
	"bytes"
	"context"
	"encoding/binary"
	"errors"
	"io"
	"os"
	"path/filepath"
	"testing"
)

const (
	testFATReserved = 6
	testFATLength   = 512
	testFATClusters = 65534
	testFATData     = testFATReserved + 2*testFATLength
)

// testFATDisk 仅写入含目录、代表性簇链和标记的扇区，其余用稀疏镜像。
// 文件内容使用非零哨兵检测越界写入，与板上正常 FAT32 具备相同的头部结构。
func testFATDisk(t *testing.T) (*os.File, MountIdentity) {
	t.Helper()
	// 不需要创建循环设备或设备节点。生产身份检查以同一 FAT32 头部约束替代硬件身份。
	// 镜像大小满足最小 FAT32 卷，同时保持仅该场景相关的几个扇区分配磁盘空间。
	// 簇布局有可重现的边界，重复运行不依赖默认格式化器选择。
	// 测试清理在完成所有断电恢复断言之后关闭描述符。
	disk, err := os.CreateTemp(t.TempDir(), "fat-*.img")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { disk.Close() })
	// 卷号采用本次故障案例的兼容值，镜像级单测不依赖伪造 MMC 硬件。
	// 文件逻辑长度对应登记分区长度，验证形状边界与真实设备一致。
	// 测试使用两个表和备用引导，不依赖宿主机是否安装 FAT 驱动。
	id := MountIdentity{VolumeID: "6B09D82E", Sectors: testFATData + testFATClusters}
	if err = disk.Truncate(int64(id.Sectors) * fatSectorSize); err != nil {
		t.Fatal(err)
	}
	le := binary.LittleEndian
	// 主引导模拟异常卸载，备份保留创建时的清洁状态。
	// 引导的非标状态仍必须保留原卷号、序列签名和目录几何。
	// 空闲计数刻意包含旧分配，以验证更新不会借用不可信的计数字段。
	// 只有两份 FAT 之间的差异才会触发镜像分歧原因。
	var boot, info, fat, dir [fatSectorSize]byte
	// 引导标识模拟正常格式化器输出，保障初检也覆盖签名约定。
	// 预先保存干净的备用引导，主引导单独带异常标记。
	// 卷标签中的下划线不会因为采取默认修复策略而被改写。
	copy(boot[3:], "mkdosfs ")
	le.PutUint16(boot[11:], fatSectorSize)
	boot[13] = 1
	le.PutUint16(boot[14:], testFATReserved)
	boot[16], boot[21] = 2, 0xf8
	le.PutUint32(boot[32:], uint32(id.Sectors))
	le.PutUint32(boot[36:], testFATLength)
	le.PutUint32(boot[44:], 2)
	le.PutUint16(boot[48:], 1)
	le.PutUint16(boot[50:], 3)
	boot[66], boot[510], boot[511] = 0x29, 0x55, 0xaa
	le.PutUint32(boot[67:], 0x6b09d82e)
	copy(boot[71:], "CUBEE_REC  FAT32   ")
	writeTestSector(t, disk, 3, boot[:])
	boot[65] = fatBootDirty
	writeTestSector(t, disk, 0, boot[:])
	// 空闲计数的定位取决于 FSInfo 签名。
	// 记录非零的后续分配提示，分隔需要更新的计数字段。
	// 容量同时扣除根目录、两个录像簇、未释放尾簇及已标记坏簇。
	le.PutUint32(info[0:], 0x41615252)
	le.PutUint32(info[484:], 0x61417272)
	le.PutUint32(info[488:], testFATClusters-5)
	le.PutUint32(info[492:], 7)
	le.PutUint32(info[508:], 0xaa550000)
	writeTestSector(t, disk, 1, info[:])
	// 簇 2 是根目录，3→4 是录像，簇 5 是未引用的尾簇，6 是坏簇。
	// 介质描述符和 FAT 状态位与分配项使用同一个头部扇区。
	// 主引导触发慢扫，模拟 Linux `fat[1]` 仍干净但卷头为脏的情况。
	// 镜像的文件本身没有损坏，即允许修复的测试只涉及分配元数据。
	for i, value := range []uint32{0x0ffffff8, fatMask, fatMask, 4, fatMask, fatMask, fatBad} {
		le.PutUint32(fat[i*4:], value)
	}
	writeTestSector(t, disk, testFATReserved, fat[:])
	writeTestSector(t, disk, testFATReserved+testFATLength, fat[:])
	// 目录第一条文件记录的大小跨越两个簇，避免只校验起始簇的实现也能通过。
	// 文件数据可任意编码，FAT 检查不需要理解 MP4 容器内容。
	// 坏簇旁边的孤立尾簇是自动修复候选，坏簇本身在计数时应保留。
	// 三块数据哨兵也覆盖了两个文件簇及孤簇，验证没有读取后重写媒体内容。
	copy(dir[:], "CAM00001MP4")
	dir[11] = 0x20
	le.PutUint16(dir[26:], 3)
	le.PutUint32(dir[28:], fatSectorSize+11)
	writeTestSector(t, disk, testFATData, dir[:])
	writeTestSector(t, disk, testFATData+1, bytes.Repeat([]byte{0xa6}, fatSectorSize))
	writeTestSector(t, disk, testFATData+2, bytes.Repeat([]byte{0x59}, fatSectorSize))
	writeTestSector(t, disk, testFATData+3, bytes.Repeat([]byte{0x29}, fatSectorSize))
	return disk, id
}

// writeTestSector 填充或修改一个镜像扇区，不执行平台 I/O。
func writeTestSector(t *testing.T, disk *os.File, sector uint32, data []byte) {
	t.Helper()
	if _, err := disk.WriteAt(data, int64(sector)*fatSectorSize); err != nil {
		t.Fatal(err)
	}
}

// readTestSector 读取完整镜像扇区，比较前后值可验证修复边界。
func readTestSector(t *testing.T, disk *os.File, sector uint32) (data [fatSectorSize]byte) {
	t.Helper()
	if _, err := disk.ReadAt(data[:], int64(sector)*fatSectorSize); err != nil {
		t.Fatal(err)
	}
	return
}

// TestFATRepairKeepsRecording 验证两个 FAT 副本同步、空闲计数、卷身份和录像数据。
func TestFATRepairKeepsRecording(t *testing.T) {
	disk, id := testFATDisk(t)
	// 捕获完整目录扇区，包含未使用内容和文件自己的条目。
	// 同一个测试同时确认允许的改动确实发生，避免无操作路径误通过。
	// 卷标签校验与 FAT 链校验分别断言，防止把清洁状态误用为重建卷身份。
	// 随后还会核对坏簇不增为可用空间。
	dir := readTestSector(t, disk, testFATData)
	fileA, fileB := readTestSector(t, disk, testFATData+1), readTestSector(t, disk, testFATData+2)
	orphan := readTestSector(t, disk, testFATData+3)
	checker := NewStartupCheck(filepath.Join(t.TempDir(), "repair.json"))
	if err := checker.repair(t.Context(), disk, id, nil); err != nil {
		t.Fatal(err)
	}
	if readTestSector(t, disk, testFATData) != dir ||
		readTestSector(t, disk, testFATData+1) != fileA || readTestSector(t, disk, testFATData+2) != fileB ||
		readTestSector(t, disk, testFATData+3) != orphan {
		t.Fatal("repair changed a directory or data sector")
	}
	// 恢复后重新用快速路径读取实值，检查再次开机无需进入慢扫。
	// 备份已删除意味着卷可以被挂载，不残留可被不必要重放的写计划。
	// 如果测试只检查返回值，很难发现主 boot 已更新而另一张 FAT 忘记写入。
	// 引导中的卷标文本与空格填充保持原值，不随 fsck 重新定义。
	h, err := inspectFATHeader(t.Context(), disk, id)
	if err != nil || h.dirty || h.head[0] != h.head[1] {
		t.Fatalf("header after repair: dirty=%t: %v", h.dirty, err)
	}
	le := binary.LittleEndian
	// 首簇仍需指向原有第二簇，禁止按文件长度臆造另一条链。
	// 孤簇的 FAT 项虽然可清除，原数据及目录本身均未改动。
	// 计数随可用簇变化，用户可见卷名仍保持实际原值。
	if le.Uint32(h.head[0][12:16]) != 4 || le.Uint32(h.head[0][20:24]) != 0 ||
		le.Uint32(h.head[0][24:28]) != fatBad || le.Uint32(h.info[488:492]) != testFATClusters-4 ||
		string(h.boot[71:82]) != "CUBEE_REC  " {
		t.Fatal("repair changed the wrong FAT entries or volume label")
	}
	if _, err := os.Stat(checker.path); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("verified repair left an active journal: %v", err)
	}
}

// TestFATRepairRefusesFileChanges 验证截断、交叉引用和镜像冲突均不会落盘。
func TestFATRepairRefusesFileChanges(t *testing.T) {
	// 每一种损坏都从独立镜像开始，前一子测试的写入不会污染后一项。
	// 具体原因交给遥测映射，文件路径、槽号和帧内容不属于协议字段。
	// 截短危险由目录规定的长度超过真实链模拟，跨链指向同一簇模拟共享簇。
	// 镜像冲突放在首扇区之后的表项用于覆盖快检之后的判断。
	// 目录类型冲突和不明孤链同样必须保留，不因现有其它可修元数据而提交部分方案。
	for _, reason := range []string{"fat_file_truncation_required", "fat_cluster_cross_link", "fat_copies_differ", "fat_directory_repair_required", "fat_orphan_data_recovery_required"} {
		t.Run(reason, func(t *testing.T) {
			disk, id := testFATDisk(t)
			dir := readTestSector(t, disk, testFATData)
			fat := readTestSector(t, disk, testFATReserved)
			switch reason {
			case "fat_file_truncation_required":
				binary.LittleEndian.PutUint32(dir[28:], fatSectorSize*3)
			case "fat_cluster_cross_link":
				copy(dir[32:64], dir[:32])
				copy(dir[32:43], "CAM00002MP4")
			// 第一扇区保持匹配，因此检查必须进入慢路径才能定位镜像问题。
			// 检查结果必须明确区分 FAT 副本冲突和卷头不可读。
			// 测试不替用户作出覆盖任一副本的选择。
			case "fat_copies_differ":
				// 冲突出现在第一扇区之外，必须由全量镜像检查检出。
				binary.LittleEndian.PutUint32(fat[32:], fatEnd)
				writeTestSector(t, disk, testFATReserved+testFATLength+1, fat[:])
			case "fat_directory_repair_required":
				dir[11] = 0x10
			case "fat_orphan_data_recovery_required":
				// 未引用的链可能是目录已脱落的历史文件，原样保留两张表。
				binary.LittleEndian.PutUint32(fat[20:], 7)
				binary.LittleEndian.PutUint32(fat[28:], fatMask)
				writeTestSector(t, disk, testFATReserved, fat[:])
				writeTestSector(t, disk, testFATReserved+testFATLength, fat[:])
			}
			writeTestSector(t, disk, testFATData, dir[:])
			// 修改后的目录是损坏测试基线，不能比较回未注入故障的初始镜像。
			// 无论发现错误前已经拟定多少改动，都不允许发布写前备份。
			// 再次读 boot 的脏标记能够捕获提早清洁卷的错误实现。
			// 目录逐扇区对比还保护了短文件名及后续空闲条目的数据。
			boot := readTestSector(t, disk, 0)
			check := NewStartupCheck(filepath.Join(t.TempDir(), "repair.json"))
			err := check.repair(t.Context(), disk, id, nil)
			var failure *FATCheckError
			if !errors.As(err, &failure) || failure.Reason != reason {
				t.Fatalf("got %v, want %s", err, reason)
			}
			if readTestSector(t, disk, 0) != boot ||
				readTestSector(t, disk, testFATData) != dir {
				t.Fatal("unsafe repair modified media")
			}
			// 拒绝阶段应发生在任何写计划持久提交之前。
			// 遗留日志会在下一次启动产生真实行为，不只是测试内部对象。
			// 检查目录和卷头未改动之外，也检查没有创建这个事务。
			if _, err = os.Stat(check.path); !errors.Is(err, os.ErrNotExist) {
				t.Fatalf("unsafe repair persisted a write plan: %v", err)
			}
		})
	}
}

// interruptedFAT 模拟同步日志之后、写到第二个扇区时断电。
type interruptedFAT struct {
	*os.File
	writes int
}

func (d *interruptedFAT) WriteAt(data []byte, offset int64) (int, error) {
	d.writes++
	// 第一次写入经过真实操作系统文件接口，后面的调用立刻报告短写。
	// 这种注入能覆盖 FAT 副本被部分更新的状态，而非只测试进入事务前失败。
	// 不重置已经落地的日志文件，重新创建检查器会像设备重启一样访问正式日志。
	if d.writes > 1 {
		return 0, io.ErrUnexpectedEOF
	}
	return d.File.WriteAt(data, offset)
}

// TestFATRepairResumesAfterPowerLoss 复用卡外备份，并拒绝扇区已被外部改写的卷。
func TestFATRepairResumesAfterPowerLoss(t *testing.T) {
	// 第一轮模拟可识别的部分提交，第二轮再模拟一个无法解释的扇区修改。
	// 成功路径应重读计划并完成两份镜像，不能仅凭同卷身份强制重放。
	// 冲突路径原样保留备份，方便人工诊断中断位置。
	// 比较备用 FAT 的一个填充字节也应失败，因为日志回退以整扇区为边界。
	for _, changed := range []bool{false, true} {
		disk, id := testFATDisk(t)
		path := filepath.Join(t.TempDir(), "repair.json")
		check := NewStartupCheck(path)
		if err := check.repair(t.Context(), &interruptedFAT{File: disk}, id, nil); err == nil {
			t.Fatal("injected power loss was ignored")
		}
		// 重启从真正的磁盘文件取计划，不保留先前栈上的指针。
		// 计划含两张 FAT、FSInfo 与引导的四个扇区，保持明确边界。
		// 第二套检查器只能凭当前设备读值与卡外计划确认安全。
		// 若直接采信日志，前一阶段之外发生的写入可能被静默覆盖。
		backup, err := loadFATJournal(path)
		if err != nil || backup == nil || len(backup.Patches) != 4 {
			t.Fatalf("pending repair not durable: %v", err)
		}
		if changed {
			p := backup.Patches[1]
			sector := readTestSector(t, disk, p.Sector)
			sector[len(sector)-1] ^= 1
			writeTestSector(t, disk, p.Sector, sector[:])
		}
		// 恢复不复用之前的内存所有权表或缓存扇区。
		// 所有内容取自当前卷和重新打开的卡外事务。
		// 部分完成时可以安全重放，未预期的更新仍然必须拒绝。
		err = NewStartupCheck(path).repair(t.Context(), disk, id, backup)
		// 两种结果分别对应真实续接成功和保留不确定的原卡状态。
		// 失败原因必须与不匹配的原扇区绑定，不宣称是别的录像故障。
		// 这样平台错误信息可以区分一般断电和需要人工检查的修改。
		if changed {
			var failure *FATCheckError
			if !errors.As(err, &failure) || failure.Reason != "fat_repair_sector_changed" {
				t.Fatalf("modified sector accepted after restart: %v", err)
			}
		} else if err != nil {
			t.Fatalf("repair did not resume: %v", err)
		}
		// 两个子场景在同一大测试中串行执行，提前释放真实镜像 FD。
		// 测试完成不会保留 临时目录之外的任何写入日志。
		// 镜像的清理由测试临时目录负责。
		disk.Close()
	}
}

// TestFATCleanFastPath 验证正常卷只检查固定头部，取消时不继续读介质。
func TestFATCleanFastPath(t *testing.T) {
	disk, id := testFATDisk(t)
	// 正常关机的卷走不改动介质的路径，可以避免每次重启扫描完整目录。
	// 镜像在测试中故意移除数据区，若误入慢扫将由真实读错误揭示。
	// 取消检查单独验证设备初次访问就能收到停止意图。
	// 这个快速检查测试不会把只读设备文件模拟成实际挂载成功。
	boot := readTestSector(t, disk, 0)
	boot[65] = 0
	writeTestSector(t, disk, 0, boot[:])
	checker := NewStartupCheck(filepath.Join(t.TempDir(), "repair.json"))
	// 目录读不到时，清洁标记仍只走轻量检查。
	if err := disk.Truncate(testFATData * fatSectorSize); err != nil {
		t.Fatal(err)
	}
	if err := checker.repair(t.Context(), disk, id, nil); err != nil {
		t.Fatal(err)
	}
	// 取消在初次读取前已经生效，阻止状态检查启动额外工作。
	// 测试不把上下文取消等同于可以强行终止正在进行的卡内 I/O。
	// 只要未进入实际写入阶段，再启动时仍按真实状态选择快查或慢扫。
	ctx, cancel := context.WithCancel(t.Context())
	cancel()
	if err := checker.repair(ctx, disk, id, nil); !errors.Is(err, context.Canceled) {
		t.Fatalf("cancellation: %v", err)
	}
}

// TestFATCheckLongRecordingName 用含一个长名槽的目录验证 VFAT 关联。
// 正式录像通过长文件名定位，长名错配不能降级成按短名称继续修复。
// 一个短文件名仍然可以指向正确媒体簇，但旧索引保存的是对应的长文件名。
// 因此故障必须从目录的关联校验检出，单看 FAT 分配仍会误判为健康。
// 同一结构分别测试接受和拒绝，避免只要看到长名就一律阻止开机。
// 成功分支仍包含原先的孤簇与脏标记，因此需要执行真实元数据修复。
func TestFATCheckLongRecordingName(t *testing.T) {
	for _, invalid := range []bool{false, true} {
		// 仅修改根目录，不改变它拥有的簇或录像条目本身的分配链。
		disk, id := testFATDisk(t)
		dir := readTestSector(t, disk, testFATData)
		copy(dir[32:64], dir[:32])
		clear(dir[:32])
		// 0x41 表示这条长名只含一个槽且是序列开端。
		// 0x0f 是 VFAT 长名属性。其它保留位仍用清零值。
		dir[0], dir[11] = 0x41, 0x0f
		// 短名 CAM00001MP4 的校验值。先用有效槽，随后注入错配。
		dir[13] = 17
		if invalid {
			dir[13]++
		}
		// UTF-16 字符分布于 LFN 固定区域，与 FAT 簇指针不重叠。
		// 末字符后有零终止位，剩余填充使用 0xffff。
		// 只注入关联校验值错误，使名称编码与 FAT 结构的其它内容保持有效。
		for i, pos := range []int{1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30} {
			value := uint16(0xffff)
			if i < 11 {
				value = uint16("rec-001.mp4"[i])
			} else if i == 11 {
				value = 0
			}
			binary.LittleEndian.PutUint16(dir[pos:], value)
		}
		writeTestSector(t, disk, testFATData, dir[:])
		check := NewStartupCheck(filepath.Join(t.TempDir(), "repair.json"))
		err := check.repair(t.Context(), disk, id, nil)
		// 长名错配可能影响历史录像可定位性，所以禁止借修复接口删除条目。
		// 合法长名则走普通保守修复，目录扇区在两种情况下均原样保留。
		if invalid {
			var failure *FATCheckError
			if !errors.As(err, &failure) || failure.Reason != "fat_directory_repair_required" {
				t.Fatalf("bad recording name: %v", err)
			}
		} else if err != nil {
			t.Fatalf("valid recording name: %v", err)
		}
		if readTestSector(t, disk, testFATData) != dir {
			t.Fatal("check changed the long-name directory entry")
		}
	}
}
