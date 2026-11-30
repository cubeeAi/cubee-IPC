// 本文件使用真实临时文件与人工编码样本验证容器、索引及故障收口。
// 主机故障注入不代表 TF 断电或真实传感器验收已经通过。
// 临时文件后端验证的是真实文件操作顺序，不模拟 MPP 或真实 TF 驱动。
// 单元测试会主动关闭句柄模拟进程消失，但不会宣称这是物理断电实验。
// 测试时间戳由本地起点加确定间隔生成，正常断言不依赖 FAT mtime。
// 配额测试故意使用数 MiB 小空间，避免写满开发机或整张专用卡。
// 每个测试独占自己的临时目录，锁竞争只在明确的多描述符案例中制造。
// 人工样本长度用于施加压力，内容不是可播放视频或真实摄像片段。
// 容器和摘要验证通过只证明封装及提交一致，像素解码另由标准工具验证。
// 所有故障断言都在关闭写入对象后重新打开文件，不能只信任内存状态。
// 丢失的未提交尾部必须在查询中不可见，不能因为文件字节存在就补回时间轴。
// 恢复遇到已提交损坏要保留原证据，自动删除损坏文件不能让测试通过。
// 删除事务覆盖媒体仍在、索引已移到墓碑的中间状态。
// 正常删除结束必须没有正式索引、最终媒体和墓碑，三者需一起核对。
// 无关用户文件故意放在同一目录，防止清理按后缀或目录大小扩大范围。
// 实际可用量不足与应用配额耗尽是两种故障，分别用独立输入触发。
// 失败对象不可再提交，也不可在 Close 时把失败吞掉后发布尾部。
// 索引快照故障只破坏 rename，确保媒体已追加的非对称路径得到验证。
// 原始许可样例只用于参数集，不把第三方缓存里的媒体加入源码。
// 测试辅助接口未导出，生产 OpenStore 始终核对真实块设备。
// 运行这些测试不会挂载、卸载、分区、格式化或操作板卡 GPIO。
// 主机 race 结果覆盖 Go 并发访问，不代表板端内核驱动不存在阻塞。
// 预留空间测试不删除当前活动文件，失败后须留下可恢复 partial。
// 孤立小文件若无法证明仅初始化就改名保留，不能因名称“临时”而误删。
// 隔离保留本身不意味着文件可回看，其内容仍需人工修复或明确后续策略。
// Store 关闭后锁应释放，重启测试依靠同一路径重新取得真实 flock。
// 目录同步在主机确实执行，仍不能替代 FAT 掉电一致性和卡控制器验收。
// 这些断言聚焦跨文件事务、回看范围和清理优先级，避免只镜像函数实现。
package recording

import (
	"bytes"
	"context"
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"
	"github.com/bluenviron/mediacommon/v2/pkg/formats/mp4/codecs"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
	"golang.org/x/sys/unix"
)

// testDirectory 只存在于测试文件，无法从生产配置启用。
// 普通临时目录代替真实介质，同时保留排他创建、重命名和文件同步。
type testDirectory struct {
	// path 仅指向 testing 自动清理的私有临时目录，不能传生产卡目录。
	path string
	// root 用于真实原子重命名和目录同步，关闭职责归测试 Store。
	root *os.File
	// availableLimit 非零时注入可用空间不足，不伪造生产探测结果。
	availableLimit uint64
	// volumeID 注入已确认卷号，普通临时目录的默认值仍是未知。
	volumeID string
}

// newTestDirectory 打开已经创建的临时目录，不负责创建任何介质或挂载。
// 同一路径可独立打开两次，用于检查真正的 flock 排他行为。
// 失败直接终止测试，避免后续断言在缺失目录上意外通过。
func newTestDirectory(t *testing.T, path string) *testDirectory {
	t.Helper()
	root, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	return &testDirectory{path: path, root: root}
}

// Open 对创建采用 EXCL，防止测试后端悄悄截断历史导致错误断言通过。
// 测试名由自身生成，生产的路径和符号链接保护另由 storage 用例覆盖。
// 返回真实 os.File，使 fsync、stat 和 ReadAt 的行为参与回归。
func (d *testDirectory) Open(name string, create bool) (*os.File, error) {
	flags := os.O_RDONLY
	if create {
		flags = os.O_RDWR | os.O_CREATE | os.O_EXCL
	}
	return os.OpenFile(filepath.Join(d.path, name), flags, 0600)
}

// Writable 只重新打开已有文件，不用 TRUNC 提前抹掉恢复待验证的尾部。
// 截尾须在 Store 验证已提交内容后显式执行。
func (d *testDirectory) Writable(name string) (*os.File, error) {
	return os.OpenFile(filepath.Join(d.path, name), os.O_RDWR, 0600)
}

// Rename 保留内核 NOREPLACE 语义，而非用可覆盖的普通 rename 假装互斥。
// 同一真实目录中的索引发布和删除墓碑与生产操作顺序相同。
func (d *testDirectory) Rename(old, new string, replace bool) error {
	flags := uint(0)
	if !replace {
		flags = unix.RENAME_NOREPLACE
	}
	return unix.Renameat2(int(d.root.Fd()), old, int(d.root.Fd()), new, flags)
}

// Remove 只处理测试自己传入的单项，未提供递归清理接口。
// 测试结束由 testing 管理目录寿命，不能掩盖 Store 的清理缺陷。
func (d *testDirectory) Remove(name string) error { return os.Remove(filepath.Join(d.path, name)) }

// Identity 用私有临时目录模拟同一次挂载代际。
func (d *testDirectory) Identity() string { return d.path }

// VolumeID 返回该测试目录模拟的已核实卷号。
func (d *testDirectory) VolumeID() string { return d.volumeID }

// Names 枚举临时测试目录的当前名字。
func (d *testDirectory) Names(callback func(string) error) error {
	entries, err := os.ReadDir(d.path)
	if err != nil {
		return err
	}
	for _, entry := range entries {
		if err = callback(entry.Name()); err != nil {
			return err
		}
	}
	return nil
}

// Capacity 采用固定测试总量，并扣除真实文件长度来模拟空间压力。
// 该数字不描述板卡内存或 TF 实际容量，只驱动配额算法。
// availableLimit 单独覆盖物理可用量不足而逻辑配额仍有余量的情况。
func (d *testDirectory) Capacity() (uint64, uint64, error) {
	total := uint64(128 * 1024 * 1024)
	used := uint64(0)
	entries, err := os.ReadDir(d.path)
	if err != nil {
		return 0, 0, err
	}
	// 真实文件包含索引、临时文件和用户文件，不能只计入媒体 payload。
	// 目录读取或 stat 失败要返回，不能以零占用掩盖测试环境错误。
	for _, entry := range entries {
		stat, err := entry.Info()
		if err != nil {
			return 0, 0, err
		}
		used += uint64(stat.Size())
	}
	available := total - used
	// 可用量上限只收紧结果，不增加总容量，模拟真实卡满的保守方向。
	// 此值在单工作者测试内更新，不引入与生产不同的跨线程同步假设。
	if d.availableLimit != 0 && d.availableLimit < available {
		available = d.availableLimit
	}
	return total, available, nil
}

// Lock 使用与生产相同的内核文件锁，重复工作者必须立即失败。
// 锁文件继续保留在临时目录中，文件存在本身不代表锁仍被持有。
// 所有权由打开的文件句柄表达，关闭后下次恢复可重新获取。
func (d *testDirectory) Lock() (*os.File, error) {
	file, err := os.OpenFile(filepath.Join(d.path, ".cubee-recorder.lock"), os.O_RDWR|os.O_CREATE, 0600)
	if err != nil {
		return nil, err
	}
	// 第二个 Store 的句柄与第一个不同，仍应被同 inode 上的锁阻止。
	// 拒绝后关闭自己的文件，不能释放另一工作者已经持有的锁。
	if err = unix.Flock(int(file.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		file.Close()
		return nil, err
	}
	return file, nil
}

// Sync 在主机真实目录提交名称变更；无法代表 FAT 控制器的断电行为。
func (d *testDirectory) Sync() error { return d.root.Sync() }

// Close 只释放目录，不自动删除文件，恢复断言仍可读取上次证据。
func (d *testDirectory) Close() error { return d.root.Close() }

// testOptions 将可用配额缩小到数 MiB，避免测试需要写满真实存储卡。
// 测试目录不通过生产 OpenStore，因而不会伪造块设备预检成功。
func testOptions() Options {
	// 目标文件一秒用于快速触发轮转，四 MiB 配额触发循环删除。
	// 索引与下一 GOP 的预留仍保留，测试不以省略元数据压力换取成功。
	// 本地选项的介质路径仅满足参数约束，从未通过公开入口打开它。
	return Options{Storage: storage.Options{Device: "/dev/mmcblk0p1", MountPoint: "/mnt/mmcblk0p1", RecordingRoot: "/mnt/mmcblk0p1/cubee/recordings"}, Mode: "continuous", SegmentSeconds: 1, MaxBytes: 4 * 1024 * 1024, ReserveBytes: 4 * 1024 * 1024, UsagePercent: 95, MaxSegments: 16, SyncInterval: time.Second}
}

// testInit 的 SPS 为上游 MIT 容器测试中的解析样例，不是用户媒体。
// 这里只检查容器结构；人工切片不能证明真实视频可解码。
// 来源与许可保留于 THIRD_PARTY.md 和 mediacommon 原版 LICENSE。
func testInit(t *testing.T) []byte {
	t.Helper()
	// SPS/PPS 可被标准容器解析器读取，维度和 avcC 来源不靠伪造 moov。
	// 载荷测试另使用人工片段，因此本用例只声称容器结构及事务验证。
	// 测试样例出处固定在第三方许可说明，不保存任何用户摄像内容。
	header := fmp4.Init{Tracks: []*fmp4.InitTrack{{ID: 1, TimeScale: 1000000, Codec: &codecs.H264{SPS: []byte{0x67, 0x42, 0xc0, 0x28, 0xd9, 0x00, 0x78, 0x02, 0x27, 0xe5, 0x84, 0, 0, 3, 0, 4, 0, 0, 3, 0, 0xf0, 0x3c, 0x60, 0xc9, 0x20}, PPS: []byte{0x68, 0xce, 0x3c, 0x80}}}}}
	buffer := &boundedBuffer{limit: 65536}
	if err := header.Marshal(buffer); err != nil {
		t.Fatal(err)
	}
	return buffer.data
}

// testSamples 的载荷长度可控，用来施加配额压力，不保存真实摄像内容。
// 每组一个同步样本，时间单位与生产索引一致。
func testSamples(size int) []*fmp4.Sample {
	return []*fmp4.Sample{{Duration: 1000000, Payload: bytes.Repeat([]byte{0x65}, size)}}
}

// openTestStore 获取真正的文件锁，测试可覆盖多写入器互斥。
// 调用者负责模拟崩溃或按正常 Close 收口。
func openTestStore(t *testing.T, path string, options Options) *Store {
	t.Helper()
	// 直接调用内部构造只存在于本包测试，产品配置无法选择该后端。
	// 正常返回即将目录所有权交给 Store，不能在写入中提前关闭根描述符。
	store, err := openStore(newTestDirectory(t, path), options)
	if err != nil {
		t.Fatal(err)
	}
	return store
}

// TestCyclicQuotaDeletesOldestMediaAndIndex 验证容量触发真正的文件回收。
// 片段带递增采集时间，清理必须保留最近录像并同时更新索引。
// 普通用户文件不属于受管命名空间，不能在覆盖时被误删。
// 该测试写入数 MiB 临时数据，不灌满真实 TF 卡。
func TestCyclicQuotaDeletesOldestMediaAndIndex(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	store := openTestStore(t, path, options)
	// 在受管目录放一个无关 mp4，验证算法不以扩展名批量清空卡。
	// 清理必须从合法完整索引建立的集合中选取，而非扫描可疑用户文件。
	keep := filepath.Join(path, "user-not-a-recording.mp4")
	if err := os.WriteFile(keep, []byte("preserve"), 0600); err != nil {
		t.Fatal(err)
	}
	begin := time.Now().UnixMicro()
	init := testInit(t)
	// 递增 UTC 与 PTS 建立可判断的最早顺序，单个样本刻意接近配额压力。
	// 九次写入超过应用配额但远小于主机存储，确保触发的是循环回收。
	// 写入任何一步失败都终止，不能仅检查最后留下某个新文件。
	for n := 0; n < 9; n++ {
		if err := store.WriteGOP(init, uint64(n+1)*1000000, begin+int64(n)*1000000, testSamples(700*1024)); err != nil {
			t.Fatal(err)
		}
	}
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	dir := newTestDirectory(t, path)
	defer dir.Close()
	// 通过同一个查询层检查实际可回看集合，而非只读内存 history。
	// 保留数必须小于总写入数且仍有多个文件，既检测未清理也检测误清空。
	page, err := query(context.Background(), dir, begin, begin+10000000, 128, "")
	if err != nil || len(page.Clips) < 2 || len(page.Clips) >= 9 {
		t.Fatalf("retention page=%+v err=%v", page, err)
	}
	// 最早起点必须前移，证明真删了旧录像；最新起点必须完整保留。
	// 只检查总占用可能让“停止写新文件”或“删除最新文件”的错误通过。
	if page.Clips[0].StartUTCUS <= begin {
		t.Fatal("oldest recording was not recycled")
	}
	if page.Clips[len(page.Clips)-1].StartUTCUS != begin+8000000 {
		t.Fatal("newest recording lost")
	}
	// 逐一打开实际媒体并验证摘要与容器，防止索引列表正常而文件已损坏。
	// 循环覆盖必须同时保持媒体、索引、时间及字节边界相互一致。
	// 这不包含像素解码，实际可播放性通过另行的标准解码工具确认。
	for _, clip := range page.Clips {
		if _, err := os.Stat(filepath.Join(path, clip.ID+".mp4")); err != nil {
			t.Fatal(err)
		}
		index, err := readIndex(dir, clip.ID)
		if err != nil {
			t.Fatal(err)
		}
		file, err := dir.Open(clip.ID+".mp4", false)
		if err != nil {
			t.Fatal(err)
		}
		err = verifyCommitted(file, index)
		file.Close()
		if err != nil {
			t.Fatal(err)
		}
	}
	// 最后重新读取无关文件内容，名称存在不足以证明未被截断或替换。
	// 循环覆盖的授权限于受管且已完成索引关联的媒体，不扩展到目录其他内容。
	if data, err := os.ReadFile(keep); err != nil || string(data) != "preserve" {
		t.Fatal("unrelated file changed", err)
	}
	// 正常路径完成删除后不得留下墓碑，否则重启可能再次处理同一事务。
	// 无关文件在同一批断言核对，避免低配额误删用户内容。
	entries, _ := os.ReadDir(path)
	for _, entry := range entries {
		if filepath.Ext(entry.Name()) == ".deleting" {
			t.Fatal("unfinished deletion transaction")
		}
	}
}

// TestRecoveryUsesOnlyDurableIndex 模拟第二个分片写入后尚未发布索引。
// 恢复只能保留第一次同步的边界，未索引尾部必须被截去。
// 重启后的查询不能把未完成尾部显示为已有录像。
// 文件锁和句柄用真实关闭模拟进程退出，未调用正常收口逻辑。
func TestRecoveryUsesOnlyDurableIndex(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	// 延长文件时长和同步节拍，确保两次 GOP 都落在同一个活动文件内。
	// 显式第一次 checkpoint 建立已知持久边界，第二次留作未提交尾部。
	options.SegmentSeconds = 60
	options.SyncInterval = 30 * time.Second
	store := openTestStore(t, path, options)
	const originalVolume = "01AB32CD"
	store.dir.(*testDirectory).volumeID = originalVolume
	begin := time.Now().UnixMicro()
	init := testInit(t)
	if err := store.WriteGOP(init, 1000000, begin, testSamples(128)); err != nil {
		t.Fatal(err)
	}
	if err := store.checkpoint(); err != nil {
		t.Fatal(err)
	}
	// 保存第一次发布后的真实字节数，不能用预测容器长度推导恢复期望。
	// 索引 ID 同时用来检查改名后的媒体和恢复原因。
	// 记录第一次正式快照的字节值，后续比较不依赖恢复后的自报字段。
	// 第二 GOP 只改变内存与媒体尾部，不再调用 checkpoint。
	// 关闭原始文件和锁模拟进程退出，刻意绕过正常 Finish。
	committed := store.index.Bytes
	id := store.index.ID
	if err := store.WriteGOP(init, 2000000, begin+1000000, testSamples(128)); err != nil {
		t.Fatal(err)
	}
	if store.index.Bytes <= committed {
		t.Fatal("missing unsynchronized tail")
	}
	// 直接关闭三类句柄模拟进程退出，刻意绕过 Store.Close 正常提交。
	// 没有发送 SIGKILL 或对真实卡断电，因此测试只描述逻辑恢复。
	// 重新打开后必须自己重建历史，不能复用原进程内存中的 index。
	store.file.Close()
	store.lock.Close()
	store.dir.Close()
	// 模拟恢复时读取的卷号与录像首次提交时不同。
	recoveryDir := newTestDirectory(t, path)
	recoveryDir.volumeID = "1122ABCD"
	recovered, err := openStore(recoveryDir, options)
	if err != nil {
		recoveryDir.Close()
		t.Fatal(err)
	}
	if err := recovered.Close(); err != nil {
		t.Fatal(err)
	}
	// 最终文件长度要精确等于首次提交字节，不允许多保留一个看似完整的 GOP。
	// 恢复成功的名称必须为 mp4，partial 不能继续被误认为正在录制。
	// 恢复后最终媒体必须正好等于旧边界，既不能丢已提交数据也不能留新尾部。
	// 随后还需核对 complete 原因与分片数，避免只改文件长度未更新索引。
	stat, err := os.Stat(filepath.Join(path, id+".mp4"))
	if err != nil || stat.Size() != int64(committed) {
		t.Fatal("recovery retained uncommitted bytes", stat, err)
	}
	dir := newTestDirectory(t, path)
	defer dir.Close()
	index, err := readIndex(dir, id)
	if err != nil || !index.Complete || index.Reason != "recovered" || len(index.Fragments) != 1 {
		t.Fatal(index, err)
	}
	// 已冻结的报告与本地索引均须保留实际录制的卷号。
	if index.VolumeID != originalVolume || len(index.Reports) != 1 ||
		!bytes.Contains(index.Reports[0], []byte(originalVolume)) {
		t.Fatal("recovery changed the original recording volume")
	}
	// 已提交时刻应能定位，未提交第二段时刻必须明确返回缺口。
	// 此断言把截尾恢复和用户未来回看范围联系起来，不只检查文件存在。
	// 旧提交中的目标应仍可定位，说明恢复没有把全部录像当作损坏清空。
	// 未提交新尾部中的目标应无覆盖，不能从文件曾经较长推导已有视频。
	location, err := locate(context.Background(), dir, begin+500000)
	if err != nil || location.ID != id {
		t.Fatal(location, err)
	}
	if _, err = locate(context.Background(), dir, begin+1500000); err == nil {
		t.Fatal("query exposed lost tail")
	}
}

// TestCorruptCommittedDataIsPreserved 检查损坏的已提交媒体不会被覆盖或删除。
// 索引元数据正常但分片摘要不符，恢复必须明确失败。
// 这里模拟文件字节损坏，不把它表述成实卡故障注入结果。
func TestCorruptCommittedDataIsPreserved(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	store := openTestStore(t, path, options)
	if err := store.WriteGOP(testInit(t), 1000000, time.Now().UnixMicro(), testSamples(128)); err != nil {
		t.Fatal(err)
	}
	if err := store.checkpoint(); err != nil {
		t.Fatal(err)
	}
	id := store.index.ID
	// 只翻转已提交分片内部的一字节，索引 JSON 和文件总长度保持合法。
	// 该情况能区分真正的摘要校验与只按长度截尾的实现。
	// 破坏正式索引已承诺范围中的一个字节，长度和文件名均保持不变。
	// 仅 stat 或顶层 box 长度检查无法发现该故障，必须使用分片摘要。
	offset := int64(store.index.Fragments[0].Offset) + 20
	if _, err := store.file.WriteAt([]byte{0xff}, offset); err != nil {
		t.Fatal(err)
	}
	store.file.Close()
	store.lock.Close()
	store.dir.Close()
	// 重新构造 Store 使校验来自磁盘快照，测试不把错误索引注入内存。
	// 恢复报错之后原 partial 必须仍在，为修复或人工提取保留证据。
	// 不能通过删除损坏文件再返回成功来满足录像重启。
	dir := newTestDirectory(t, path)
	_, err := openStore(dir, options)
	dir.Close()
	if err == nil {
		t.Fatal("accepted corrupt committed fragment")
	}
	// 明确核对原 partial 还在，防止实现以删除损坏证据后返回错误蒙混通过。
	// 修复或丢弃真实已提交损坏属于后续明确操作，恢复不能自行代替用户决定。
	if _, err = os.Stat(filepath.Join(path, id+".partial")); err != nil {
		t.Fatal("corrupt footage removed", err)
	}
}

// TestDeletionTransactionResumes 验证删除墓碑先退出查询并能在重启后继续。
// 实际媒体删除前模拟中断，恢复应仅处理这一个受管文件对。
// 普通文件及其他已完成录像保持完整。
func TestDeletionTransactionResumes(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	store := openTestStore(t, path, options)
	begin := time.Now().UnixMicro()
	init := testInit(t)
	for n := 0; n < 3; n++ {
		if err := store.WriteGOP(init, uint64(n+1)*1000000, begin+int64(n)*1000000, testSamples(128)); err != nil {
			t.Fatal(err)
		}
	}
	if err := store.Finish("test"); err != nil {
		t.Fatal(err)
	}
	// 在索引已退出查询但媒体尚未删除的窗口模拟崩溃。
	// 这是墓碑事务的关键中间状态，正常最终状态无法证明恢复可继续。
	oldest := store.history[0].id
	if err := store.dir.Rename(oldest+".idx", oldest+".deleting", false); err != nil {
		t.Fatal(err)
	}
	store.lock.Close()
	store.dir.Close()
	// 恢复后仍有另外两段，证明墓碑不会扩散成目录级清理。
	// 只允许授权事务关联的媒体和索引退出，其他历史必须可用。
	recovered := openTestStore(t, path, options)
	if len(recovered.history) != 2 {
		t.Fatal("deletion recovery changed other recordings")
	}
	if err := recovered.Close(); err != nil {
		t.Fatal(err)
	}
	// 三个可能名称都应消失，不能只删 mp4 后留悬空索引或墓碑。
	// 重复恢复面对已删除项应容忍 ENOENT，而不是制造永久故障。
	for _, suffix := range []string{".mp4", ".idx", ".deleting"} {
		if _, err := os.Stat(filepath.Join(path, oldest+suffix)); !os.IsNotExist(err) {
			t.Fatal("deleted oldest file remains", suffix, err)
		}
	}
}

// TestDirectoryLockAndReserveFailClosed 验证第二个写入器不能并发接管。
// 空间不足时当前文件保持为可恢复状态，不删除未完成录像来伪造空间。
// 错误返回后不允许 Close 将失败尾部发布为完整文件。
func TestDirectoryLockAndReserveFailClosed(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	options.SegmentSeconds = 60
	store := openTestStore(t, path, options)
	// 第二个目录描述符指向相同临时路径，内核锁必须识别同一所有权。
	// 失败构造由测试自行关闭目录，不能释放第一个 Store 的锁。
	second := newTestDirectory(t, path)
	if _, err := openStore(second, options); err == nil {
		t.Fatal("two writers acquired one directory")
	}
	second.Close()
	if err := store.WriteGOP(testInit(t), 1000000, time.Now().UnixMicro(), testSamples(128)); err != nil {
		t.Fatal(err)
	}
	// 先创建一个活动文件，再把实际可用量压到一字节。
	// 逻辑配额尚有余量，因此错误必须来自独立的物理预留空间保护。
	id := store.index.ID
	store.dir.(*testDirectory).availableLimit = 1
	if err := store.WriteGOP(testInit(t), 2000000, time.Now().UnixMicro(), testSamples(128)); err == nil {
		t.Fatal("wrote beyond storage reserve")
	}
	// 失败后的 Close 只能回收句柄，不能重试发布活动尾部。
	// 后续恢复流程才能按持久快照决定哪些字节可保留。
	_ = store.Close()
	// 失败后 partial 存在并不等于尾部可回放，只表明恢复证据没有误删。
	// 最终 mp4 必须不存在，不能以完整文件名称对外误报成功。
	if _, err := os.Stat(filepath.Join(path, id+".partial")); err != nil {
		t.Fatal("active recording deleted", err)
	}
	if _, err := os.Stat(filepath.Join(path, id+".mp4")); !errors.Is(err, os.ErrNotExist) {
		t.Fatal("failed write published", err)
	}
}

// snapshotFailure 在索引发布点注入故障，媒体追加使用真实文件系统。
// 嵌入替身目录复用其他操作，避免把错误测试变成纯内存模拟。
type snapshotFailure struct {
	*testDirectory
	fail bool
}

// Rename 只拒绝索引快照替换，已发布旧索引保持可读。
// 此故障近似同步后发布失败，不等同真实断电或 FAT 损坏。
func (d *snapshotFailure) Rename(old, new string, replace bool) error {
	if d.fail && filepath.Ext(new) == ".idx" {
		return errors.New("injected snapshot publication failure")
	}
	return d.testDirectory.Rename(old, new, replace)
}

// TestSnapshotFailureCannotPublishTail 验证失败不会在正常 Close 时被掩盖。
// 已同步的旧索引应保留，后续写入必须拒绝，重开仅恢复旧提交前缀。
// 该故障覆盖媒体成功而元数据失败的非对称路径。
func TestSnapshotFailureCannotPublishTail(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	options.SegmentSeconds = 60
	dir := &snapshotFailure{testDirectory: newTestDirectory(t, path)}
	store, err := openStore(dir, options)
	if err != nil {
		t.Fatal(err)
	}
	begin := time.Now().UnixMicro()
	init := testInit(t)
	if err = store.WriteGOP(init, 1000000, begin, testSamples(128)); err != nil {
		t.Fatal(err)
	}
	if err = store.checkpoint(); err != nil {
		t.Fatal(err)
	}
	// 保存旧索引边界，再让新媒体追加成功而快照替换失败。
	// 这比直接让媒体写入报错更能覆盖双文件提交的不一致风险。
	id, committed := store.index.ID, store.index.Bytes
	// 强制第二个分片进入 checkpoint，再仅破坏原子快照发布。
	store.lastCheckpoint = time.Time{}
	dir.fail = true
	if err = store.WriteGOP(init, 2000000, begin+1000000, testSamples(128)); err == nil {
		t.Fatal("snapshot failure ignored")
	}
	// 失败对象不可再次提交，关闭也不能把尚未索引尾部发布为完整媒体。
	if err = store.WriteGOP(init, 3000000, begin+2000000, testSamples(128)); err == nil {
		t.Fatal("failed writer reused")
	}
	if err = store.Close(); err != nil {
		t.Fatal(err)
	}
	// 在重开之前先确认没有最终媒体名称，关闭不能把失败标志重置为成功。
	// 后续正常恢复允许发布旧前缀，但不能发布刚追加而未索引的第二段。
	if _, err = os.Stat(filepath.Join(path, id+".mp4")); !os.IsNotExist(err) {
		t.Fatal("failed tail published")
	}
	// 故障注入器退出后用正常后端恢复，从磁盘旧快照截去额外尾部。
	// 最终长度比较独立于 Store 内存，防止错误对象“记得”未提交数据。
	recovered := openTestStore(t, path, options)
	if err = recovered.Close(); err != nil {
		t.Fatal(err)
	}
	stat, err := os.Stat(filepath.Join(path, id+".mp4"))
	if err != nil || uint64(stat.Size()) != committed {
		t.Fatal("recovery exceeded durable boundary", stat, err)
	}
}

// TestUnindexedInitializationAndFootage 验证初次索引前中断不会无限积累空文件。
// 可证明仅含初始化数据的文件可清理；未知数据必须隔离保留，媒体不猜测删除。
// 普通用户文件也包含 partial 后缀，用来确认清理严格识别应用命名空间。
func TestUnindexedInitializationAndFootage(t *testing.T) {
	path := t.TempDir()
	// 两个受管 ID 独立，初始化清理与未知内容隔离不能互相影响。
	// 用户文件使用不符合受管 ID 的名称，确保后缀匹配不会误触发删除。
	empty := "rec-00001795000000000000-0000000000000001"
	unknown := "rec-00001795000000000001-0000000000000002"
	for name, data := range map[string][]byte{empty + ".partial": testInit(t), unknown + ".partial": []byte("uncertain footage"), "user.partial": []byte("preserve")} {
		if err := os.WriteFile(filepath.Join(path, name), data, 0600); err != nil {
			t.Fatal(err)
		}
	}
	// 残余 idx.tmp 不是提交证据，恢复不能拿它覆盖正式索引。
	if err := os.WriteFile(filepath.Join(path, empty+".idx.tmp"), []byte("unfinished"), 0600); err != nil {
		t.Fatal(err)
	}
	// 恢复只能删除能证明没有媒体的初始化文件，未知字节改名隔离保留。
	// 新 Store 关闭后再读实际目录，避免内存标记假装完成清理。
	store := openTestStore(t, path, testOptions())
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(path, empty+".partial")); !os.IsNotExist(err) {
		t.Fatal("empty initialization retained")
	}
	if _, err := os.Stat(filepath.Join(path, empty+".idx.tmp")); !os.IsNotExist(err) {
		t.Fatal("temporary index retained")
	}
	// 隔离保留原始未知字节，不把名称变化当作可播放或可回看的验收。
	data, err := os.ReadFile(filepath.Join(path, unknown+".orphan"))
	if err != nil || string(data) != "uncertain footage" {
		t.Fatal("unknown media lost", err)
	}
	if data, err = os.ReadFile(filepath.Join(path, "user.partial")); err != nil || string(data) != "preserve" {
		t.Fatal("unmanaged file changed", err)
	}
}
