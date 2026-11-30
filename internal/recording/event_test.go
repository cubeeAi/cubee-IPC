package recording

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"
)

// requireEventOK 将失败定位到具体的磁盘步骤，保证后面的断言只使用成功返回的事实。
func requireEventOK(t *testing.T, err error) {
	t.Helper() // 故障位置应指向测试对应的提交或打开步骤。
	if err != nil {
		t.Fatal(err)
	}
}

// eventStore 使用测试目录的真实持久化入口，不依赖引擎对检测窗口的选择策略。
func eventStore(t *testing.T, path string, catalog *Catalog) *Store {
	t.Helper()
	o := testOptions()
	o.Mode, o.Catalog = "events", catalog // 共享目录模拟设备的写者和多个观看会话。
	return openTestStore(t, path, o)      // 跳过块设备预检，仍使用真实文件、排他锁和同步调用。
}

// writeEventGOP 写一个可按 AVCC 解包的独立 IDR；一秒片长使下一个 GOP 触发物理轮转。
func writeEventGOP(t *testing.T, s *Store, utc int64, us uint64) {
	t.Helper()
	sample := &fmp4.Sample{Duration: 1000000, Payload: []byte{0, 0, 0, 3, 0x65, 0x88, 0x84}}      // 长度前缀覆盖一个三字节 IDR，可检查时间轴与分片边界。
	requireEventOK(t, s.WriteGOP(testInit(t), 1000000+us, utc+int64(us), []*fmp4.Sample{sample})) // 采集 PTS 从非零起步，与绝对 UTC 使用不同基准。
}

// eventFiles 读取目录事实，用于断言物理索引和逻辑报告的不同发布时机。
func eventFiles(t *testing.T, path, pattern string) []string {
	t.Helper()
	files, err := filepath.Glob(filepath.Join(path, pattern)) // 查询正式后缀，尚未发布的临时文件不算上报。
	requireEventOK(t, err)
	return files
}

// TestEventRotationReportAndPlayback 从真实段索引定位。在同一窗口内同时覆盖连续边界和真实缺口。
// 跨段重复的检测只占一个位置，续包有独立身份，连续帧的时间不会回退。
func TestEventRotationReportAndPlayback(t *testing.T) {
	path := t.TempDir()
	catalog := new(Catalog) // 热目录一直由同一实例维护，后面另用新实例覆盖冷查找。
	s := eventStore(t, path, catalog)
	id, err := s.BeginEvent()
	requireEventOK(t, err)
	if again, err := s.BeginEvent(); err != nil || again != id { // 不需要先创建物理文件才能取得可重复使用的业务身份。
		t.Fatal("repeat trigger changed event", again, err)
	}
	start := time.UnixMicro(MinUTCUS).UTC()            // 采用固定合法 UTC，预期的协议毫秒不依赖本机时区。
	for n, us := range []uint64{0, 1000000, 4000000} { // 前两秒连续，第三个 GOP 前刻意留下两秒空白。
		writeEventGOP(t, s, start.UnixMicro(), us)
		s.index.Marks = append(s.index.Marks, detectionMark{ID: "visitor", Target: "person", First: 1000, Last: 999000}) // 三份相对物理段的时间均属于同一在场过程。
		if n == 0 {
			// 另外 32 个独立标记使完整事件必须分包；顺序和公共字段须可重放。
			for i := 0; i < 32; i++ {
				s.index.Marks = append(s.index.Marks, detectionMark{ID: fmt.Sprintf("pet-%d", i), Target: "pet", First: 2000, Last: 3000}) // 其余检测只在第一段出现，不得随着轮转丢失。
			}
		}
	}
	if files := eventFiles(t, path, "*.event"); len(files) != 0 { // 此时前两份物理索引已经完成。
		t.Fatal("rotation published an incomplete event", files)
	}
	if _, err = openPlayback(t.Context(), newTestDirectory(t, path), id, start, time.Time{}); PlaybackCode(err) != "RECORDING_NOT_FOUND" { // 独立的冷扫描也必须隐藏未收口的事件。
		t.Fatal("opened unfinished event", err)
	}
	requireEventOK(t, s.EndEvent("inactive"))                            // 本次结束同时提交第三段和全部逻辑事实。
	if len(s.history) != 3 || len(eventFiles(t, path, "*.event")) != 1 { // 报告文件计数独立于 MQTT 的协议分包数。
		t.Fatal("expected three physical clips and one outbox")
	}
	for _, clip := range s.history {
		index, err := readIndex(s.dir, clip.id) // 重读 TF 快照，排除仅在内存里改 ID 的实现。
		if err != nil || index.Mode != "events" || index.RecordingID != id || len(index.Reports) != 0 {
			t.Fatalf("segment identity or report: %+v %v", index, err)
		}
	}
	report, err := readReport(s.dir, s.history[2].id) // 小事件以最后一个物理文件名保存独立发件箱。
	if err != nil || len(report.Packets) != 2 {
		t.Fatal("missing logical report parts", err)
	}
	var first, second indexEvent
	requireEventOK(t, errors.Join(json.Unmarshal(report.Packets[0], &first), json.Unmarshal(report.Packets[1], &second))) // 校验测试使用解码后的协议字段，可发现字段名或类型变化。
	got := first.Params
	if got.Mode != "events" || got.RecordingID != id || got.Start != utcMillis(MinUTCUS) || got.End != utcMillis(MinUTCUS+5000000) || // 逻辑总边界包含预期缺口。
		len(got.Detections) != 32 || len(second.Params.Detections) != 1 || second.Params.Detections[0].ID != "visitor" || second.Params.Detections[0].End != utcMillis(MinUTCUS+4999000) ||
		len(got.Media) != 1 || len(got.Media[0].Ranges) != 2 || got.Media[0].Ranges[0].End != utcMillis(MinUTCUS+2000000) || got.Media[0].Ranges[1].Start != utcMillis(MinUTCUS+4000000) { // 范围不会因目标一直在场而覆盖无帧时段。
		t.Fatalf("wrong event facts: %+v", got)
	}
	if first.Message == second.Message || first.Timestamp != second.Timestamp || second.Params.Part != 1 || second.Params.Count != 2 { // 检查可独立确认的消息编号与共同的冻结时间。
		t.Fatal("invalid partition identity")
	}
	// 热目录与重新开卡的冷目录都必须在缺口拒绝起播，并能直接跳至最后一个物理文件。
	for _, c := range []*Catalog{catalog, new(Catalog)} {
		if _, err = c.openPlayback(t.Context(), newTestDirectory(t, path), id, start.Add(3*time.Second), time.Time{}); PlaybackCode(err) != "RANGE_UNAVAILABLE" { // 三秒处属于同一事件的逻辑窗口，但没有实际媒体。
			t.Fatal(err)
		}
		r, err := c.openPlayback(t.Context(), newTestDirectory(t, path), id, start.Add(4400*time.Millisecond), time.Time{}) // 在尾段内部请求，期望回到该段的独立解码点。
		requireEventOK(t, err)
		if !r.Info().Position.Equal(start.Add(4*time.Second)) || r.Info().RecordingID != id {
			t.Fatal(r.Info())
		}
		requireEventOK(t, r.Close()) // 独立回放关闭后录像存储仍可使用目录。
	}
	r, err := catalog.openPlayback(t.Context(), newTestDirectory(t, path), id, start, start.Add(4500*time.Millisecond)) // 从首段开始，结束时间截在尾段的唯一帧中。
	requireEventOK(t, err)
	defer r.Close()
	for n, off := range []time.Duration{0, time.Second, 4 * time.Second} { // 每个物理文件包含一个 IDR，可逐个核对跨段时间戳。
		frame, err := r.Next(t.Context())
		if err != nil || !frame.At.Equal(start.Add(off)) || frame.Frame.TimestampUS != uint64(off.Microseconds())+1 {
			t.Fatal(n, frame.At, err)
		}
		if n < 2 && (!frame.Range.StartAt.Equal(start) || !frame.Range.EndAt.Equal(start.Add(2*time.Second))) { // 同一个连续区间跨两个物理文件。
			t.Fatal(frame.Range)
		}
		if n == 2 && (frame.Frame.DurationUS != 500000 || !frame.Range.StartAt.Equal(start.Add(4*time.Second))) { // 尾帧截到窗口右端；不能截短前面完整播放的帧。
			t.Fatal("bad gap/window", frame)
		}
	}
	if _, err = r.Next(t.Context()); !errors.Is(err, io.EOF) { // 明确区分正常窗口结束和储存介质失效。
		t.Fatal(err)
	}
	requireEventOK(t, s.Close())
}

// TestEventRecoveryBetweenCommits 覆盖两次断电窗口：末段只提交了 partial，或发件箱已发布但标记尚在。
// 重开两次后检查原包字节，以及 PUBACK 进度存在时不会再次生成相同逻辑报告。
func TestEventRecoveryBetweenCommits(t *testing.T) {
	path := t.TempDir()
	s := eventStore(t, path, new(Catalog)) // 第一次开卡的目录状态不会参与后续恢复。
	const originalVolume = "01AB32CD"
	s.dir.(*testDirectory).volumeID = originalVolume
	id, err := s.BeginEvent()
	requireEventOK(t, err)
	writeEventGOP(t, s, MinUTCUS, 0) // 第一个 GOP 将在第二次写入时完成物理轮转。
	writeEventGOP(t, s, MinUTCUS, 1000000)
	requireEventOK(t, s.checkpoint()) // 故障点选在媒体和索引都同步后、最终改名之前。
	last := s.index.ID                // 保存末段受管名称，恢复不能改用新物理身份发报告。
	s.failed = true                   // 跳过正常 Finish，保留已提交的 partial 前缀。
	requireEventOK(t, s.Close())
	s = eventStore(t, path, new(Catalog)) // 新 Catalog 强制根据盘上文件重建映射。
	saved, err := readReport(s.dir, last) // 正式读取器同时验证整个报告信封。
	if err != nil || saved.RecordingID != id || len(saved.Packets) != 1 || len(s.history) != 2 {
		t.Fatal("interrupted event did not recover", err)
	}
	// 新打开的目录没有卷号，跨两个物理文件的补报仍应从原始索引取归属。
	var report indexEvent
	requireEventOK(t, json.Unmarshal(saved.Packets[0], &report))
	if len(report.Params.Media) != 1 || report.Params.Media[0].VolumeID != originalVolume {
		t.Fatal("recovered event lost its original volume")
	}
	requireEventOK(t, s.Close()) // 以下故障镜像都在关闭写锁后构造。
	// 复现报告 rename 完成而活动标记删除前的磁盘镜像。
	marker := filepath.Join(path, activeEventFile)
	requireEventOK(t, os.WriteFile(marker, []byte(id), 0600)) // 单次修改只恢复标记，报告保持第一次生成的原字节。
	s = eventStore(t, path, new(Catalog))
	retried, err := readReport(s.dir, last)
	if err != nil || !sameReportPackets(saved.Packets, retried.Packets) { // 逐字节比较同时覆盖 messageId、时间戳与字段排列。
		t.Fatal("retry changed frozen bytes", err)
	}
	requireEventOK(t, s.Close())
	// 已确认的发件箱可独立清理；即使遗留活动标记也必须识别同一进度。
	requireEventOK(t, os.WriteFile(filepath.Join(path, last+".sent"), []byte("1"), 0600)) // 一包报告的下一未确认位置为一。
	requireEventOK(t, os.Remove(filepath.Join(path, last+".event")))                      // 模拟正常 ACK 后的发件箱清理。
	requireEventOK(t, os.WriteFile(marker, []byte(id), 0600))
	s = eventStore(t, path, new(Catalog))
	if len(eventFiles(t, path, "*.event")) != 0 || s.eventID != "" { // 已确认事件只剩视频索引和持久进度。
		t.Fatal("reissued acknowledged event")
	}
	next, err := s.BeginEvent() // 判断是否真正退出恢复中的事件代际。
	if err != nil || next == id {
		t.Fatal("next event reused identity", err)
	}
	requireEventOK(t, s.Close())                  // 这个新窗口从未写过 GOP。
	if len(eventFiles(t, path, "*.event")) != 0 { // 空窗口不生成可播事件。
		t.Fatal("reported empty event")
	}
}

// TestEventLargeOutbox 在三个物理段注入逆序、重复的稳定 ID。超过 512 个标记会走分页扫描，
// 超过 16 包会产生独立确认进度的磁盘条目；平台收到的编号仍属于同一个总序列。
func TestEventLargeOutbox(t *testing.T) {
	path := t.TempDir()
	s := eventStore(t, path, new(Catalog))
	id, err := s.BeginEvent()
	requireEventOK(t, err)
	const unique = 1100 // 加上跨段重复 ID，应正好有 1101 个唯一检测。
	for n := 0; n < 3; n++ {
		writeEventGOP(t, s, MinUTCUS, uint64(n)*1000000)
		for k := min(unique-1, (n+1)*400-1); k >= n*400; k-- { // 逆序输入，防止分页碰巧依赖写入顺序。
			s.index.Marks = append(s.index.Marks, detectionMark{ID: fmt.Sprintf("d%04d", k), Target: "pet", First: 0, Last: 5000}) // 使用等宽 ID，给字典序分页提供可核对的边界。
		}
		s.index.Marks = append(s.index.Marks, detectionMark{ID: "shared", Target: "person", First: 5000, Last: 10000}) // 每个物理段都有这个过程，以不同的相对时间表达。
	}
	requireEventOK(t, s.EndEvent("inactive"))
	seen := make(map[string]bool) // 此集合横跨磁盘文件，能够发现条目间的重复。
	count := 0
	for _, clip := range s.history { // 三个文件的磁盘确认进度各自独立。
		saved, err := readReport(s.dir, clip.id)
		if err != nil || saved.RecordingID != id {
			t.Fatal(saved.RecordingID, err)
		}
		for _, packet := range saved.Packets { // 检查的是已发布原始报文，内存中的中间结果不算证据。
			var event indexEvent
			requireEventOK(t, json.Unmarshal(packet, &event))
			if event.Params.Part != count || event.Params.Count != 35 || event.Params.RecordingID != id { // 个别磁盘文件最多 16 包，协议包总数须保持 35。
				t.Fatal(event.Params)
			}
			count++ // 累计序号不随下一个发件箱文件清零。
			for _, mark := range event.Params.Detections {
				if seen[mark.ID] { // 重复检测即使分布在不同报文中也算重复。
					t.Fatal("duplicate detection", mark.ID)
				}
				seen[mark.ID] = true
				if mark.ID == "shared" && (mark.Start != utcMillis(MinUTCUS+5000) || mark.End != utcMillis(MinUTCUS+2010000)) { // 横跨三段的一个过程应包含首、末两处出现的时间。
					t.Fatal(mark)
				}
			}
		}
	}
	if count != 35 || len(seen) != unique+1 { // 包数与总条数同时约束尾包，避免测试漏掉末尾标记。
		t.Fatalf("got %d packets and %d detections", count, len(seen))
	}
	requireEventOK(t, s.Close())
}

// TestEventRecycleAndReaderRemoval 在已打开的读取器跨段前淘汰该段。已缓存 GOP 可交付，
// 后续读取按原合同返回 RECORDING_REMOVED。新定位仍可打开同一事件的幸存成员。
func TestEventRecycleAndReaderRemoval(t *testing.T) {
	path := t.TempDir()
	c := new(Catalog) // 回收与打开共用目录映射，以覆盖热态逐成员失效。
	s := eventStore(t, path, c)
	id, err := s.BeginEvent()
	requireEventOK(t, err)
	for n := range 3 {
		writeEventGOP(t, s, MinUTCUS, uint64(n)*1000000)
	}
	requireEventOK(t, s.EndEvent("inactive"))
	last := s.history[2].id // 发件箱不随前两个文件的回收而改变归属。
	start := time.UnixMicro(MinUTCUS).UTC()
	r, err := c.openPlayback(t.Context(), newTestDirectory(t, path), id, start, time.Time{}) // 构造读取器时首 GOP 已经通过摘要验证。
	requireEventOK(t, err)
	defer r.Close()
	// 走 Store 的配额循环，一次回收两个最旧的物理段，保留最后一段的完成事件。
	s.options.MaxSegments = 2 // 降低测试配额以确定性触发循环覆盖。
	requireEventOK(t, s.ensureSpace(1))
	if _, err = r.Next(t.Context()); err != nil { // 已借用的一组帧不依赖被删除的文件描述符。
		t.Fatal(err)
	}
	if _, err = r.Next(t.Context()); PlaybackCode(err) != "RECORDING_REMOVED" { // 第二个物理段的删除需要在下一次打开媒体前报告。
		t.Fatal(err)
	}
	if _, err = c.openPlayback(t.Context(), newTestDirectory(t, path), id, start, time.Time{}); PlaybackCode(err) != "RANGE_UNAVAILABLE" { // 同一逻辑 ID 仍存在，只是原来的起点失效。
		t.Fatal(err)
	}
	tail, err := c.openPlayback(t.Context(), newTestDirectory(t, path), id, start.Add(2*time.Second), time.Time{}) // 以相同 ID 从最后一个可用物理段起播。
	requireEventOK(t, err)
	if !tail.Info().Range.StartAt.Equal(start.Add(2 * time.Second)) { // 已回收的前缀不能进入重新打开的播放范围。
		t.Fatal("recycled coverage still visible", tail.Info())
	}
	requireEventOK(t, tail.Close())
	requireEventOK(t, s.Close())
	s = eventStore(t, path, new(Catalog)) // 第二次开卡的历史中只剩尾段。
	defer s.Close()
	report, err := readReport(s.dir, last) // 历史范围已变化，已冻结的业务报告保持原件。
	if err != nil || report.RecordingID != id || len(s.history) != 1 {
		t.Fatal("lost outbox after recycle", err)
	}
}

// TestEventInterruptedBetweenPhysicalFiles 模拟只有若干完成文件但尚未开启尾文件的窗口。
// 旧媒体以及仅有初始化的尾文件必须能在同一身份下恢复，一次收口只发一份业务报告。
func TestEventInterruptedBetweenPhysicalFiles(t *testing.T) {
	for _, emptyTail := range []bool{false, true} { // 两种快照都没有可用于正常 EndEvent 的活写者。
		t.Run(fmt.Sprint(emptyTail), func(t *testing.T) {
			path := t.TempDir()
			s := eventStore(t, path, new(Catalog))
			id, err := s.BeginEvent()
			requireEventOK(t, err)
			writeEventGOP(t, s, MinUTCUS, 0)
			requireEventOK(t, s.Finish("split")) // 独立结束物理段后，活动标记依然有效。
			if emptyTail {
				requireEventOK(t, s.BeginGOP(testInit(t), 2000000, MinUTCUS+1000000)) // 只有初始化的尾文件不能创建额外可播区间。
			}
			s.failed = true // 释放锁时刻意跳过高层正常收口。
			requireEventOK(t, s.Close())
			s = eventStore(t, path, new(Catalog))
			defer s.Close()
			if len(s.history) != 1 { // 恢复后的成员数量应只包含真正落盘的 GOP。
				t.Fatal(s.history)
			}
			report, err := readReport(s.dir, s.history[0].id) // 所有故障窗口都经相同的正式发件箱读取器复核。
			if err != nil || report.RecordingID != id || len(report.Packets) != 1 {
				t.Fatal("recovery lost event", err)
			}
		})
	}
}

// splitEventFixture 复用标准编码器生成的真实 GOP，一秒一个文件重新写入事件窗口。
// 传给解码器的数据随后从 PlaybackReader 取出，原输入不能代替跨段回读验证。
func splitEventFixture(t *testing.T, path string, source Index) (string, string) {
	t.Helper()
	file, err := os.Open(filepath.Join(path, source.ID+".mp4")) // 使用已完成的测试 MP4，避免直接复用编码输入断言结果。
	requireEventOK(t, err)
	defer file.Close()
	init := make([]byte, source.InitBytes) // 初始化块由原文件描述的真实轨道数据组成。
	if _, err = file.ReadAt(init, 0); err != nil {
		t.Fatal(err)
	}
	out := t.TempDir() // 第二个临时目录与输入完全独立。
	s := eventStore(t, out, new(Catalog))
	id, err := s.BeginEvent()
	requireEventOK(t, err)
	for _, fragment := range source.Fragments { // 拆段时沿用原始视频样本和采集时间。
		data := make([]byte, fragment.Length)
		if _, err = file.ReadAt(data, int64(fragment.Offset)); err != nil {
			t.Fatal(err)
		}
		var gop fmp4.Parts // 标准 fMP4 解析恢复每个样本的同步标志与时长。
		requireEventOK(t, gop.Unmarshal(data))
		requireEventOK(t, s.WriteGOP(init, source.CaptureStartUS+fragment.StartUS, source.StartUTCUS+int64(fragment.StartUS), gop[0].Tracks[0].Samples)) // 让受测写入器重新封装，生成各自的序号、偏移和摘要。
	}
	requireEventOK(t, s.Close())
	if len(s.history) != 4 { // 强制验证后续回放确实需要跨过物理边界。
		t.Fatalf("expected four event media files, got %d", len(s.history))
	}
	return out, id
}

// TestEventStopAfterCaptureCanceled 确认采集代际的取消只中断录像输入，正常停录仍冻结报告。
// Close 的成功返回包含尾段、发件箱和完成标记的目录同步，不依赖下一次上电补交。
func TestEventStopAfterCaptureCanceled(t *testing.T) {
	path := t.TempDir()
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	options := testOptions()
	options.Mode, options.recoveryContext = "events", ctx // 将控制层的代际上下文原样传给开卡入口。
	s := openTestStore(t, path, options)
	if _, err := s.BeginEvent(); err != nil {
		t.Fatal(err)
	}
	writeEventGOP(t, s, MinUTCUS, 0)
	cancel() // 真实停录顺序是先取消采集，再回收工作者并提交尾段。
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	if len(eventFiles(t, path, "*.event")) != 1 { // 无需第二次开卡就能发现应发送的报告。
		t.Fatal("missing event after normal stop")
	}
}

// TestColdEventFindsMembersAcrossAnotherClockMapping 从已收口的中间事件冷开。
// 同代的前后事件界定边界，交错的另一时钟映射不能截断本事件。
// 欠缺媒体的远处坏索引用来证明没有退回全卡扫描。
func TestColdEventFindsMembersAcrossAnotherClockMapping(t *testing.T) {
	path := t.TempDir()
	s := eventStore(t, path, new(Catalog))
	utc := int64(MinUTCUS + 2*MaxIndexDurationUS)
	_, err := s.BeginEvent()
	requireEventOK(t, err)
	writeEventGOP(t, s, utc, 0)
	requireEventOK(t, s.EndEvent("previous"))
	id, err := s.BeginEvent()
	requireEventOK(t, err)
	for _, us := range []uint64{1_000_000, 2_000_000, 5_000_000} {
		writeEventGOP(t, s, utc, us)
	}
	requireEventOK(t, s.EndEvent("selected"))
	_, err = s.BeginEvent()
	requireEventOK(t, err)
	writeEventGOP(t, s, utc, 6_000_000)
	requireEventOK(t, s.EndEvent("next"))
	earlier, err := readIndex(s.dir, s.history[0].id)
	requireEventOK(t, err)
	requireEventOK(t, s.Close())

	// 模拟校时后存入的文件在 UTC 排序中夹在同一事件的前两个段之间。
	// 选段只查看此索引的时钟映射，无需打开该条与请求无关的媒体。
	earlier.StartUTCUS += 1_250_000
	earlier.EndUTCUS += 1_250_000
	earlier.ID = fmt.Sprintf("rec-%020d-0000000000000001", earlier.StartUTCUS)
	raw, err := json.Marshal(earlier)
	requireEventOK(t, err)
	requireEventOK(t, os.WriteFile(filepath.Join(path, earlier.ID+".idx"), raw, 0600))
	old := fmt.Sprintf("rec-%020d-0000000000000002.idx", MinUTCUS)
	requireEventOK(t, os.WriteFile(filepath.Join(path, old), []byte("unrelated bad index"), 0600))

	ctx := t.Context()
	catalog := new(Catalog)
	cold := &playbackIndexCounter{directory: newTestDirectory(t, path), opened: make(map[string]int)}
	at := time.UnixMicro(utc + 1_100_000).UTC()
	r, err := catalog.openPlayback(ctx, cold, id, at, time.Time{})
	requireEventOK(t, err)
	if cold.opened[old] != 0 || catalog.paths != nil || len(r.members) != 3 {
		t.Fatalf("cold event missed its verified member range: members=%d opened=%v", len(r.members), cold.opened)
	}
	for _, us := range []int64{1_000_000, 2_000_000, 5_000_000} {
		f, err := r.Next(ctx)
		requireEventOK(t, err)
		if f.At.UnixMicro() != utc+us {
			t.Fatalf("wrong event timeline after crossing: %s", f.At)
		}
		if us < 5_000_000 && f.Range.EndAt.UnixMicro() != utc+3_000_000 {
			t.Fatalf("wrong continuous range across physical boundary: %+v", f.Range)
		}
	}
	requireEventOK(t, r.Close())

	// 两次拖动使用已校验的定位，仍分别打开对应的正式索引。
	for _, us := range []int64{5_000_000, 1_000_000} {
		at := time.UnixMicro(utc + us + 100_000).UTC()
		r, err := catalog.openPlayback(ctx, noPlaybackEnumeration{newTestDirectory(t, path)}, id, at, time.Time{})
		requireEventOK(t, err)
		f, err := r.Next(ctx)
		requireEventOK(t, err)
		if f.At.UnixMicro() != utc+us {
			t.Fatalf("seek did not return to requested segment IDR: %s", f.At)
		}
		requireEventOK(t, r.Close())
	}
}

// TestColdEventFallsBackForUncertainClockOffset 证明邻段归属不确定时保留原完整扫描。
// 已存在的历史索引即使不符合当前采集时钟不变量，仍按同一逻辑身份定位。
func TestColdEventFallsBackForUncertainClockOffset(t *testing.T) {
	path := t.TempDir()
	s := eventStore(t, path, new(Catalog))
	id, err := s.BeginEvent()
	requireEventOK(t, err)
	writeEventGOP(t, s, MinUTCUS, 0)
	writeEventGOP(t, s, MinUTCUS, 1_000_000)
	requireEventOK(t, s.EndEvent("stop"))
	changed, err := readIndex(s.dir, s.history[1].id)
	requireEventOK(t, err)
	requireEventOK(t, s.Close())
	changed.CaptureStartUS++
	raw, err := json.Marshal(changed)
	requireEventOK(t, err)
	requireEventOK(t, os.WriteFile(filepath.Join(path, changed.ID+".idx"), raw, 0600))

	c := new(Catalog)
	r, err := c.openPlayback(t.Context(), newTestDirectory(t, path), id, time.UnixMicro(MinUTCUS), time.Time{})
	requireEventOK(t, err)
	defer r.Close()
	if c.paths == nil || len(r.members) != 2 || r.Info().EndAt.UnixMicro() != MinUTCUS+2_000_000 {
		t.Fatal("fallback lost a historical member")
	}
}
