// 只统计存储接口的实际访问，不按主机文件系统的延迟推算 TF 卡性能。
package recording

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// saveReport 供独立的旧版恢复用例使用，每次从实际目录验证可靠上报配额。
// 增量配额与确认归还是 TestQuotaCountsOnlyCommittedFiles 的覆盖范围。
func saveReport(dir directory, index Index) error { return new(reportQuota).save(dir, index) }

// countingDirectory 转发同一目录的全部事务，区分读正式索引和排他创建临时文件。
type countingDirectory struct {
	directory                          // 故障和所有权语义沿用原目录，只替换计数入口。
	lists, indexes, events, covers int // 区分昂贵的重枚举与对单个目标的可见性复核。
}

// Open 统计打开尝试，因此也包含查询一个尚不存在的目标事件。
func (d *countingDirectory) Open(name string, create bool) (*os.File, error) {
	if !create { // 写临时索引的次数不属于回放读放大。
		switch filepath.Ext(name) {
		case ".idx": // 包括每 GOP 的可见性复核。
			d.indexes++
		case ".event": // 目标尚未入队的 ENOENT 也算一次尝试。
			d.events++
		case ".cover": // 终态候选应在第一次检查后从稳态读量中消失。
			d.covers++
		}
	}
	return d.directory.Open(name, create) // 返回原错误，测试不会因计数器绕过真实验证。
}

// Names 用于区分重新枚举 TF 目录与对已知文件的定点复核。
func (d *countingDirectory) Names(fn func(string) error) error {
	d.lists++
	return d.directory.Names(fn)
}

// TestCatalogRecoveryAndLookup 用生产恢复流程建立一千条身份，之后使用全新的观看会话。
// 每个索引的业务身份与冻结报告相符，硬链接只复用相同的合成媒体内容。
func TestCatalogRecoveryAndLookup(t *testing.T) {
	path, target, start := playbackFixture(t) // 正式 Engine 产出可解封装的初始化和三个合成 GOP。
	for n := 1; n < 1000; n++ {               // 种子占一条，另外生成 999 个业务身份。
		clip := target
		clip.ID = fmt.Sprintf("rec-%020d-%016x", clip.StartUTCUS, n) // 物理名字仍编码相同合法起始时间，不用随机顺序作为排序依据。
		clip.RecordingID = fmt.Sprintf("rec-%032x", n)               // 业务身份与物理名字分别校验。
		packets, err := buildReports(clip, clip.ReportedAt)          // 生成与新业务身份匹配的冻结数据，走完整恢复校验。
		if err != nil {
			t.Fatal(err)
		}
		clip.Reports = packets // 每份快照使用自己的业务事件。
		data, err := json.Marshal(clip)
		if err != nil {
			t.Fatal(err)
		}
		for suffix, b := range map[string][]byte{".idx": data, ".sent": []byte("1")} { // 已上报的旧段保留进度证明，使测试只衡量寻址。
			if err = os.WriteFile(filepath.Join(path, clip.ID+suffix), b, 0600); err != nil {
				t.Fatal(err)
			}
		}
		if err = os.Link(filepath.Join(path, target.ID+".mp4"), filepath.Join(path, clip.ID+".mp4")); err != nil { // 各逻辑片段内容相同，硬链接避免生成大量相同载荷。
			t.Fatal(err)
		}
	}
	c := new(Catalog) // 协调器生命周期长于写者和观看。
	options := testOptions()
	options.MaxSegments = 16384 // 小型配额测试的默认片段数不足以容纳本次样本。
	options.Catalog = c         // 同一个目录对象注入真实写者和后面的两个观看会话。
	// 打开写者并完成恢复；读取者不共享媒体文件或录像锁。
	store := openTestStore(t, path, options)
	// 写者活跃时缺项是权威结果，陈旧的客户端列表不应退回目录全扫。
	missing := &countingDirectory{directory: newTestDirectory(t, path)}                   // 枚举计数只包含本次查找，排除启动恢复的开销。
	_, missErr := c.openPlayback(t.Context(), missing, "rec-unknown", start, time.Time{}) // 合法但尚未分配的业务身份用于触发缺项。
	if PlaybackCode(missErr) != "RECORDING_NOT_FOUND" || missing.lists != 0 {
		t.Fatal("missing id rescanned live catalog", missErr)
	}
	if err := store.Close(); err != nil { // 停录仍应能使用已经恢复的卡目录。
		t.Fatal(err)
	}
	for _, id := range []string{target.RecordingID, fmt.Sprintf("rec-%032x", 999)} { // 分别打开种子和另一条历史，排除命中单个会话提示的可能。
		dir := &countingDirectory{directory: newTestDirectory(t, path)}
		src := &PlaybackSource{open: func() (directory, error) { return dir, nil }, catalog: c} // 每一轮从空的观看会话起步。
		r, err := src.Open(t.Context(), id, start, time.Time{})                                 // 定位到该段首个 IDR，读取器构造时校验真实 GOP。
		if err != nil {
			t.Fatal(err)
		}
		if err = r.Close(); err != nil { // 验收包括释放每次打开的目录 FD。
			t.Fatal(err)
		}
		t.Logf("1000 indexes, new session: directory scans=%d index opens=%d", dir.lists, dir.indexes)
		if dir.lists != 0 || dir.indexes != 2 { // 一次读正式索引，另一次复查首分片仍可见。
			t.Fatal("lookup reread unrelated history")
		}
	}
	// 空目录模拟另一个挂载代际；旧身份提示不能让它读到前一张卡。
	other := t.TempDir()
	_, err := c.openPlayback(t.Context(), newTestDirectory(t, other), target.RecordingID, start, time.Time{}) // 两张卡故意共用 Catalog，测试以固定目录身份做隔离。
	if PlaybackCode(err) != "RECORDING_NOT_FOUND" {
		t.Fatal(err)
	}
}

// TestQuotaCountsOnlyCommittedFiles 离线积压后写一条新报告，并验证 ACK 清理的实际字节。
// 已持久化的一千条旧文件真实存在，常规写入不能逐个重开它们。
func TestQuotaCountsOnlyCommittedFiles(t *testing.T) {
	path, clip, _ := playbackFixture(t) // 种子自带一个完整的已发布事件。
	dir := &countingDirectory{directory: newTestDirectory(t, path)}
	defer dir.Close()
	for n := 0; n < 1000; n++ { // 与审核时的 1001 条离线积压规模一致。
		name := fmt.Sprintf("rec-%020d-%016x.event", clip.StartUTCUS, n)
		if err := os.WriteFile(filepath.Join(path, name), []byte("size-only fixture"), 0600); err != nil { // 计费只需文件实际大小，这些合成旧条目不会被当作协议包发送。
			t.Fatal(err)
		}
	}
	var q reportQuota
	if err := q.restore(t.Context(), dir); err != nil { // 一次启动统计独立于切段的热路径。
		t.Fatal(err)
	}
	count, bytes := q.count, q.bytes // 基线记录同时用于检查幂等重试和删除。
	if count != 1001 {
		t.Fatalf("initial count %d", count)
	}
	dir.events, dir.lists = 0, 0                                     // 划定测量窗口，排除初始逐文件计费。
	clip.ID = fmt.Sprintf("rec-%020d-%016x", clip.StartUTCUS, 20000) // 新物理 ID 与全部历史不同。
	if err := q.save(dir, clip); err != nil {                        // 一次完整发布包含文件同步、名称发布和目录同步。
		t.Fatal(err)
	}
	t.Logf("1001 pending events: directory scans=%d event opens=%d", dir.lists, dir.events)
	if dir.lists != 0 || dir.events != 1 || q.count != count+1 || q.bytes <= bytes { // 计数常量不能靠遗漏新报告的费用实现。
		t.Fatal("incremental accounting failed")
	}
	// 同一报告重投不收费。重复删除也不能产生负计数或占用其他报告的预算。
	if err := q.save(dir, clip); err != nil {
		t.Fatal(err)
	}
	if err := q.remove(dir, clip.ID); err != nil { // 真实移除后才允许归还本项配额。
		t.Fatal(err)
	}
	if err := q.remove(dir, clip.ID); !errors.Is(err, os.ErrNotExist) { // ENOENT 是幂等清理结果，不能再次减少计数。
		t.Fatal(err)
	}
	if q.count != count || q.bytes != bytes {
		t.Fatal("removed wrong quota")
	}
}

// TestCoverQueueRetiresAndRediscovers 先恢复一批已上报封面，再模拟循环淘汰。
// 过期索引不复活媒体，已冻结但未确认的结果在无媒体时仍要送回上层。
func TestCoverQueueRetiresAndRediscovers(t *testing.T) {
	path := t.TempDir()
	dir := &countingDirectory{directory: newTestDirectory(t, path)}
	defer dir.Close()
	var id string
	var state CoverState
	for n := 0; n < 24; n++ { // 三批连续终态任务覆盖轮转前进与退出。
		id = fmt.Sprintf("rec-%020d-%016x", MinUTCUS, n) // 每个封面有独立的本地受管文件名。
		business := fmt.Sprintf("rec-%032x", n)
		state = CoverState{Schema: 1, RecordingID: business, PTS: 1, Size: 1, SHA256: strings.Repeat("0", 64), Attempts: 1, Done: true, ResultSent: true, MediaRef: "test-ref"} // 终态且结果已确认，不应再次申请图片上传。
		state.Result = json.RawMessage(fmt.Sprintf(`{"eventId":"mediaUploadCompleted","messageId":"test","eventType":"info","timestamp":1700000000000,"params":{"recordingId":"%s","mediaType":"thumbnail","status":"success","mediaRef":"test-ref"}}`, business))
		if err := writeCover(dir, id, state); err != nil { // 由正式持久化入口发布状态，重启读取仍需解析验证。
			t.Fatal(err)
		}
		// 仅有占位文件，若轮询误做完整索引解码，测试会立即失败。
		if err := os.WriteFile(filepath.Join(path, id+".idx"), nil, 0600); err != nil {
			t.Fatal(err)
		}
	}
	var q coverQueue
	for i := 0; i < 3; i++ { // 每轮要检查八个，即使这一轮没有返回待办。
		dir.covers = 0
		batch, err := q.poll(t.Context(), dir)
		if err != nil || len(batch) != 0 || dir.covers != 8 {
			t.Fatalf("discovery %d: %d %v", i, dir.covers, err)
		}
	}
	dir.covers, dir.indexes, dir.lists = 0, 0, 0 // 剥离初次识别旧格式封面的成本。
	if _, err := q.poll(t.Context(), dir); err != nil {
		t.Fatal(err)
	}
	if dir.covers+dir.indexes+dir.lists != 0 { // 空闲时无需重列文件名或重读已完成封面。
		t.Fatal("idle poll read completed history")
	}
	// 重投前确认结果优先于索引存在性。发送方最终确认后再次检查会清理孤儿。
	if err := dir.Remove(id + ".idx"); err != nil { // 模拟录像先退出索引，封面可靠结果仍待确认。
		t.Fatal(err)
	}
	state.ResultSent = false
	if err := writeCover(dir, id, state); err != nil {
		t.Fatal(err)
	}
	q.touch(dir.Identity(), id) // 模拟墓碑把之前已经退出轮询的身份重新唤醒。
	batch, err := q.poll(context.Background(), dir)
	if err != nil || len(batch) != 1 || batch[0].Index != nil { // 无媒体的任务只携带结果，不能发起实际图片读取。
		t.Fatal("lost frozen result", err)
	}
	state.ResultSent = true
	if err = writeCover(dir, id, state); err != nil {
		t.Fatal(err)
	}
	if _, err = q.poll(t.Context(), dir); err != nil {
		t.Fatal(err)
	}
	if _, err = readCover(dir, id); !errors.Is(err, os.ErrNotExist) { // 确认后的孤立状态和图片均可回收。
		t.Fatal("orphan not removed", err)
	}
}

// TestQuotaFullAndExternalCleanup 达到字节上限时保留全部已有消息，独立清理后可以重新接单。
// 使用稀疏文件模拟逻辑字节，检查只关乎文件长度，不代表板端 TF 的写放大。
func TestQuotaFullAndExternalCleanup(t *testing.T) {
	dir := newTestDirectory(t, t.TempDir()) // 独占临时目录使满额校验与其他用例相互独立。
	defer dir.Close()
	var last string // 保留最后一项的名字，模拟其他发送者独立确认。
	for n := 0; n < maxReportBytes/maxOutboxEntryBytes; n++ {
		// 每份文件均在自身上限内，合计才触及可靠发件箱的总预算。
		last = fmt.Sprintf("rec-%020d-%016x.event", MinUTCUS, n)
		f, err := dir.Open(last, true) // 使用目录接口创建文件，使后续盘点与生产环境走同一条路径。
		if err != nil {
			t.Fatal(err)
		}
		if err = errors.Join(f.Truncate(maxOutboxEntryBytes), f.Close()); err != nil { // 截断创建逻辑长度，测试无需实际写满 64 MiB。
			t.Fatal(err)
		}
	}
	var quota reportQuota
	if err := quota.restore(t.Context(), dir); err != nil {
		t.Fatal(err)
	} // 满额快照本身允许恢复。
	if err := quota.reserve(dir, 1); err == nil { // 只多一个字节也应保护已积压的报告。
		t.Fatal("accepted extra byte when full")
	}
	if err := dir.Remove(last); err != nil {
		t.Fatal(err)
	} // 独立清理未通过计数器，触发保守重算。
	if err := quota.reserve(dir, maxOutboxEntryBytes); err != nil { // 外部清理归还的整份空间允许恰好填满。
		t.Fatal(err)
	}
	if quota.bytes != maxReportBytes-maxOutboxEntryBytes { // reserve 只检查额度，账本应停在清理后的已提交量。
		t.Fatal("stale quota after external cleanup")
	}
}

// TestPlaybackOpensCommittedPartial 覆盖索引 complete 已经发布、媒体尚未改名的短暂窗口。
// 与生产目录相同的包装 ENOENT 应只让读取器尝试该身份的备用名；权限错误不能降级。
func TestPlaybackOpensCommittedPartial(t *testing.T) {
	path, clip, start := playbackFixture(t)
	if err := os.Rename(filepath.Join(path, clip.ID+".mp4"), filepath.Join(path, clip.ID+".partial")); err != nil { // 只改变媒体文件名，保留已经发布的完整索引。
		t.Fatal(err)
	}
	for _, deny := range []bool{false, true} {
		dir := &wrappedOpenDirectory{directory: newTestDirectory(t, path), denyFinal: deny} // 同一窗口分别模拟找不到终文件和没有读取权限。
		r, err := openPlayback(t.Context(), dir, clip.RecordingID, start, time.Time{})
		if deny {
			if err == nil {
				r.Close() // 意外成功也需释放打开的录像目录。
				t.Fatal("opened partial after permission error")
			}
			continue
		}
		if err != nil {
			t.Fatal(err)
		} // 构造完成已经验证了初始化块和第一个分片。
		if err = r.Close(); err != nil {
			t.Fatal(err)
		}
	}
}
