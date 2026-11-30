// 使用人工构造的元数据验证规则和段末上报。不会连接摄像头或投递 MQTT。
package recording

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"
)

// detectionFixture 从与 C 服务相同的小端字节开始，覆盖原图坐标和采集时钟边界。
func detectionFixture(t *testing.T, pts uint64, target byte, x, y int) (uint64, []detectBox) {
	t.Helper()
	b := make([]byte, 21)                                    // 12 字节头后恰好容纳一枚框，不带图像。
	b[0] = 1                                                 // 对应该结果布局的版本；与产品物模型版本独立。
	b[1] = 1                                                 // 一个目标可同时触发多个规则，框数不等于最终标记数。
	b[12] = target                                           // 首个框从第 12 字节开始，没有 C 结构体对齐填充。
	binary.LittleEndian.PutUint64(b[4:], pts)                // 避免使用 Go 接收时间作为测试真值。
	for i, v := range []int{x - 300, y - 1200, x + 300, y} { // 矩形底边中心固定在指定的 x、y，脚点移动不会改变目标尺度。
		binary.LittleEndian.PutUint16(b[13+2*i:], uint16(v)) // 四个坐标均按无符号小端传输，宿主与 ARM 可共用例子。
	}
	stamp, boxes, err := decodeObservation(b)
	if err != nil {
		t.Fatal(err)
	}
	return stamp, boxes // 交给关联器的是解码后值，测试也能发现坐标布局回归。
}

// TestDetectionSegmentRules 从空场、在场到两个几何过界，检查已完成文件及独立发件箱。
// 一个逻辑出现过程跨过切段，前后两包要沿用身份并各自裁剪到本段。
func TestDetectionSegmentRules(t *testing.T) {
	root := t.TempDir()                        // 每轮使用新目录，跨段身份继承必须来自这次采样。
	s := openTestStore(t, root, testOptions()) // 代用的是目录访问层，文件轮转、快照、冻结逻辑都走产品实现。
	defer s.Close()
	rules := []DetectionRule{{"gate", "lineCrossing", 5000, 3000, 5000, 8000}, {"yard", "regionIntrusion", 5000, 3000, 9000, 8000}} // 让警戒线和禁区左缘重合，一次穿越应保留两项独立命中。
	cfg := DetectionConfig{true, rules}                                                                                             // 具体规则只在本用例有效。
	if err := cfg.validate(); err != nil {
		t.Fatal(err)
	}
	tl := newTimeline(cfg)
	s.detector = tl                     // 测量的时间轴属于同一个录像工作代际。
	const base = uint64(10000000)       // 故意与 Unix 微秒取不同数量级，发现时钟混用。
	const utc = int64(1794880800000000) // 固定墙钟让毫秒舍入有可复核的基准。
	// 矩形外到矩形内的两个确认位置之间穿过有限线段，两种行为都发生在第二次采样时。
	tl.observe(detectionFixture(t, base+200000, 1, 4450, 6000))
	tl.observe(detectionFixture(t, base+533333, 1, 5500, 6000))
	tl.observe(detectionFixture(t, base+866666, 1, 5600, 6000))  // 已经在禁区内，再次命中只能延长在场区间。
	tl.observe(detectionFixture(t, base+1200000, 1, 5700, 6000)) // 先得到跨界观察，旧文件冻结时便可裁剪到真实边界。
	init := testInit(t)
	if err := s.writeAV(init, base, utc, testSamples(30), nil, 0); err != nil {
		t.Fatal(err)
	}
	firstID := s.index.ID          // 后续从独立文件重读，避免以活动结构体作为自证。
	if len(s.index.Reports) != 0 { // 写入媒体分片不构成结束事件。
		t.Fatal("reported open segment")
	}
	if _, err := os.Stat(filepath.Join(root, firstID+".event")); !os.IsNotExist(err) { // 同时检查磁盘发件箱，涵盖提前投递的另一条路径。
		t.Fatal("live report entered outbox")
	}
	// 再写一个 GOP 触发一秒测试片长的真实轮转，第二段随后正常结束。
	if err := s.writeAV(init, base+1000000, utc+1000000, testSamples(30), nil, 0); err != nil {
		t.Fatal(err)
	}
	secondID := s.index.ID // 轮转应产生新录像身份，检测过程身份另行比较。
	if firstID == secondID {
		t.Fatal("rotation missing")
	}
	if err := s.Finish("stop"); err != nil {
		t.Fatal(err)
	}
	read := func(id string) []detectionEvent { // 逐段比较持久快照和独立发件箱对同一业务事实的编码。
		t.Helper()
		report, err := readReport(s.dir, id)
		if err != nil || len(report.Packets) != 1 {
			t.Fatal("outbox", err)
		}
		var packet indexEvent
		if err = json.Unmarshal(report.Packets[0], &packet); err != nil {
			t.Fatal(err)
		}
		f, err := s.dir.Open(id+".idx", false)
		if err != nil {
			t.Fatal(err)
		}
		defer f.Close()
		idx, err := decodeIndex(f, id) // 校验过程会按已保存的采集时间重新构造包。
		if err != nil {
			t.Fatal(err)
		}
		if idx.SchemaVersion != 3 || !idx.Complete || !sameReportPackets(idx.Reports, report.Packets) {
			t.Fatal("disk and outbox facts differ")
		}
		return packet.Params.Detections
	}
	a, b := read(firstID), read(secondID) // 第一包应含两个瞬时行为，第二包应只含持续的目标。
	if len(a) != 3 || len(b) != 1 {
		t.Fatalf("expected three marks then one, got %d/%d", len(a), len(b))
	}
	var presence string        // 从实际报告中取得随机过程 ID，测试不依赖随机种子。
	found := map[string]bool{} // 规则顺序不承担业务语义，按行为和规则身份核对。
	for _, m := range a {
		if m.Target != "person" {
			t.Fatal("incorrect product target")
		}
		if m.Behavior == "" {
			presence = m.ID // 目标在场与瞬时规则命中使用不同的身份。
			if m.Start != utcMillis(utc+200000) || m.End != utcMillis(utc+1000000) {
				t.Fatal("first clip interval")
			}
		} else {
			if m.Start != utcMillis(utc+533333) || m.End != m.Start {
				t.Fatal("behavior timestamp lost")
			}
			found[m.Behavior+"/"+m.Rule] = true // 同一帧允许两个规则产生相同时间戳，按规则身份保留两条。
		}
	}
	if !found["lineCrossing/gate"] || !found["regionIntrusion/yard"] || presence == "" || presence != b[0].ID || b[0].Start != utcMillis(utc+1000000) || b[0].End != utcMillis(utc+1200000) {
		t.Fatal("cross-segment identity, rules or interval")
	}
}

// TestDetectionRuleNegatives 覆盖延长线、线边抖动、目标首次就在区内和未配置现场规则。
func TestDetectionRuleNegatives(t *testing.T) {
	cases := []struct { // 各负例只改变一项几何或配置条件。
		name   string
		rule   []DetectionRule
		points []detectPoint
	}{
		{"extension", []DetectionRule{{"l", "lineCrossing", 5000, 3000, 5000, 8000}}, []detectPoint{{4400, 2000}, {5500, 2000}}},            // 只穿过直线延长部分，有限线段两端都在轨迹同一侧。
		{"jitter", []DetectionRule{{"l", "lineCrossing", 5000, 3000, 5000, 8000}}, []detectPoint{{4900, 6000}, {5060, 6000}, {4940, 6000}}}, // 中心点进入滞回带后又返回，不能算作两次穿越。
		{"initialInside", []DetectionRule{{"z", "regionIntrusion", 5000, 3000, 9000, 8000}}, []detectPoint{{5500, 6000}, {5700, 6000}}},     // 首次观察缺少区外状态，只有目标在场可被确认。
		{"unconfigured", nil, []detectPoint{{4400, 6000}, {5500, 6000}}},                                                                    // 模拟本板实际规则列表，画面运动仍不产生任何几何事件。
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			tl := newTimeline(DetectionConfig{true, tc.rule}) // 各负例不复用其他用例的上次位置。
			for i, p := range tc.points {                     // 按顺序推进模拟的原图脚点。
				tl.observe(detectionFixture(t, 1000000+uint64(i)*333333, 3, p.x, p.y)) // 这里固定使用宠物，确保规则与人员类别无硬编码绑定。
			}
			if len(tl.facts) != 0 || tl.active[3].Target != "pet" {
				t.Fatal("spurious behavior or missing target")
			}
		})
	}
}

// TestDetectionPagination 证明超出单包 32 条时完整分包，重试时字节一致，重复身份被拒绝。
func TestDetectionPagination(t *testing.T) {
	idx := reportCoverageFixture(2, 0, 0) // 连续媒体只需一个覆盖范围，后续包完全由检测条数触发。
	idx.SchemaVersion = 3                 // 旧格式的空数组兼容性由原有覆盖回归单独约束。
	for i := 0; i < 65; i++ {
		idx.Marks = append(idx.Marks, detectionMark{ID: fmt.Sprintf("det-test-%d", i), Target: "vehicle", First: uint64(i) * 1000, Last: uint64(i) * 1000}) // 每个过程不同 ID，一毫秒一个点使序列次序可复核。
	}
	packets, err := buildReports(idx, time.Now().UnixMilli())
	if err != nil || len(packets) != 3 {
		t.Fatal(err)
	}
	idx.Reports = packets // 传给发件箱的是已经冻结的原字节。
	dir := newTestDirectory(t, t.TempDir())
	defer dir.Close()
	// 测试文件名用固定合法物理 ID；业务 identity 由 fixture 单独提供。
	idx.ID = "rec-00001794880800000000-1111111111111111"
	if err := saveReport(dir, idx); err != nil { // 只有媒体索引已冻结后的原字节可以进入可靠发件箱。
		t.Fatal(err)
	}
	restored, err := readReport(dir, idx.ID) // 走与断线重发相同的严格读取校验。
	if err != nil || !sameReportPackets(restored.Packets, packets) {
		t.Fatal("retry changed payload", err)
	}
	var total int // 累计每个分包实际携带的条数，确保尾包的第 65 条被保留。
	for part, raw := range packets {
		var e indexEvent
		if json.Unmarshal(raw, &e) != nil || len(raw) > 16384 || e.Params.Part != part || e.Params.Count != 3 {
			t.Fatal("invalid packet")
		}
		total += len(e.Params.Detections) // 逐包解码后再计数，不能靠原输入长度推断分包无损。
	}
	if total != 65 {
		t.Fatal("markers dropped during paging")
	}
	// 保留稳定 messageId 但篡改第二包内的检测 ID，恢复校验必须拒绝。
	restored.Packets[1] = bytes.Replace(restored.Packets[1], []byte("det-test-32\""), []byte("det-test-0\""), 1)
	data, _ := json.Marshal(restored) // 伪造只发生在测试目录，真实恢复入口必须独立验证。
	if err = os.WriteFile(filepath.Join(dir.path, idx.ID+".event"), data, 0600); err != nil {
		t.Fatal(err)
	}
	if _, err = readReport(dir, idx.ID); err == nil {
		t.Fatal("duplicate detection ID accepted")
	}
}

// TestDetectionB051Generated 使用独立 NPU 验证程序的 CCP1 结果，走实际落盘、冻结和发件箱。
// 环境变量只用于测试二进制；正常媒体服务不能注入测试输出或读取测试文件。
func TestDetectionB051Generated(t *testing.T) {
	path := os.Getenv("CUBEE_SYNTHETIC_DETECTION_WIRE") // 工作站缺少板端结果时明确跳过这项硬件联动断言。
	if path == "" {
		t.Skip("B051 synthetic NPU fixture not supplied")
	}
	info, err := os.Stat(path) // 限制的是元数据输入大小，测试永远不读取实际摄像内容。
	if err != nil || info.Size() > 4096 {
		t.Fatal("fixture size", err)
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	// 序号 0..4 是同一张已生成图片的已知平移，后六帧是独立静态场景。
	// 六帧保留人、车、猫狗与空场的参考类别，静态图不参与轨迹延续。
	expected := []int{6, 6, 6, 6, 6, 6, 8, 6, 0, 8, 0}                                                                                                             // 按类位图断言空场为零、猫狗合并为宠物。
	cfg := DetectionConfig{true, []DetectionRule{{"test-line", "lineCrossing", 2900, 7400, 2900, 9000}, {"test-zone", "regionIntrusion", 2900, 7400, 5500, 9400}}} // 坐标针对生成图脚点，禁止将这两条规则写入板端配置。
	tl := newTimeline(cfg)
	for i, want := range expected { // 先逐张核对 NPU 输出，再用其中连续的五帧验证行为。
		if len(raw) < 12 {
			t.Fatal("missing NPU result", i)
		}
		n := 12 + 9*int(raw[1]) // 一张合成图可以给出零个或多个目标。
		if len(raw) < n {
			t.Fatal("truncated NPU result")
		}
		pts, boxes, err := decodeObservation(raw[:n]) // 只传当前观察的完整切片，验证与实时 socket 同一解码器。
		raw = raw[n:]                                 // 下一张图的块边界来自实际框数。
		if err != nil || pts != 10200000+uint64(i)*333333 {
			t.Fatal("unexpected fixture clock", err)
		}
		mask := 0 // 同类别的多个框不应被误计为新产品类别。
		for _, b := range boxes {
			mask |= 1 << b.target // 位 1、2、3 各对应人、车辆、宠物，忽略排列次序。
		}
		if mask != want {
			t.Fatalf("NPU fixture %d class mask %d != %d", i, mask, want)
		}
		if i < 5 { // 余下六张图来自不同机位，不能跨图连接为一条轨迹。
			tl.observe(pts, boxes)
		}
	}
	if len(raw) != 0 { // 多出的结果通常表示测试程序与样本版本不匹配。
		t.Fatal("trailing fixture bytes")
	}
	const utc = int64(1794880800000000)
	// 私有临时目录实现真正的文件/目录同步。真实 TF 录像树和生产 MQTT 完全独立。
	s := openTestStore(t, t.TempDir(), testOptions())
	defer s.Close()
	s.detector = tl
	init := testInit(t)
	ids := []string{} // 按写入顺序保存物理文件名，只用于本测试目录内查找。
	for i := uint64(0); i < 2; i++ {
		if e := s.writeAV(init, 10000000+i*1000000, utc+int64(i)*1000000, testSamples(40), nil, 0); e != nil {
			t.Fatal(e)
		}
		ids = append(ids, s.index.ID)
	}
	if err := s.Finish("stop"); err != nil {
		t.Fatal(err)
	}
	targetIDs := map[string]string{} // 第二段应分别继承人和车的过程身份。
	behaviors := map[string]bool{}   // 同一时刻可能有多种行为，不能按时间戳独占去重。
	for part, id := range ids {
		out, err := readReport(s.dir, id)
		if err != nil || len(out.Packets) != 1 {
			t.Fatal("expected single frozen report", err)
		}
		var e indexEvent
		if err = json.Unmarshal(out.Packets[0], &e); err != nil {
			t.Fatal(err)
		}
		if len(e.Params.Detections) != 4-2*part { // 第一段两个目标、两个行为，第二段只有两个持续目标。
			t.Fatalf("wrong marker count in segment %d: %d", part, len(e.Params.Detections))
		}
		for _, m := range e.Params.Detections {
			if m.Behavior != "" {
				if part != 0 || m.Target != "person" || m.Start != utcMillis(utc+866666) || m.End != m.Start {
					t.Fatal("unexpected behavior timestamp")
				}
				behaviors[m.Behavior+"/"+m.Rule] = true // 相同毫秒的两项命中分别用类型与规则 ID 检验。
			} else if part == 0 {
				if m.Start != utcMillis(utc+200000) || m.End != utcMillis(utc+1000000) {
					t.Fatal("wrong first segment offset")
				}
				targetIDs[m.Target] = m.ID // 首段的人员与车辆身份分别作为下段延续的依据。
			} else if targetIDs[m.Target] != m.ID || m.Start != utcMillis(utc+1000000) || m.End != utcMillis(utc+1533332) {
				t.Fatal("lost cross-segment identity or wrong offset")
			}
		}
		t.Logf("synthetic_segment=%d frozen_marks=%d", part, len(e.Params.Detections))
	}
	if len(targetIDs) != 2 || !behaviors["lineCrossing/test-line"] || !behaviors["regionIntrusion/test-zone"] {
		t.Fatal("behavior mapping failed")
	}
	t.Log("synthetic person and vehicle first_ms=200 person lineCrossing_ms=866 regionIntrusion_ms=866")
}

// TestDetectionClockAndAmbiguity 验证新旧硬件时钟与两个靠近的同类目标不能拼出假行为。
func TestDetectionClockAndAmbiguity(t *testing.T) {
	rule := DetectionRule{"gate", "lineCrossing", 5000, 2000, 5000, 9000}
	tl := newTimeline(DetectionConfig{true, []DetectionRule{rule}})
	p, a := detectionFixture(t, 10000000, 1, 4500, 6000) // 用完全重叠的同类框构造无法可靠区分的人。
	_, b := detectionFixture(t, 10000000, 1, 4500, 6000) // 故意保持尺寸与脚点完全相同，让距离无法区分两个候选。
	tl.observe(p, append(a, b...))                       // 一对多关系不应由模型候选顺序决定。
	tl.observe(detectionFixture(t, p+333333, 1, 5500, 6000))
	if len(tl.facts) != 0 {
		t.Fatal("ambiguous association triggered crossing")
	}
	id := tl.active[1].ID // 后续比较同一画面类别是否被迟到包错误地重置。
	tl.observe(detectionFixture(t, p, 1, 3000, 6000))
	if tl.late != 1 || tl.active[1].ID != id { // 迟到观察应只影响健康计数，不重建已经确认的在场过程。
		t.Fatal("out-of-order response erased confirmed identity")
	}
	tl.resetClock() // 模拟录像确认设备采集时钟重启，允许从较小的 PTS 重新开始。
	tl.observe(detectionFixture(t, 100, 1, 5500, 6000))
	if tl.active[1].ID == id || len(tl.facts) != 0 {
		t.Fatal("clock reset joined unrelated tracks")
	}
}

// TestDetectionRotationContinuesCapture 用持久提交回调阻塞切段，验证采集不等待目录同步。
// 只冻结本测试的单写者，按真实的 IDR/P 帧入口投递、正常停止后再检查持久结果。
func TestDetectionRotationContinuesCapture(t *testing.T) {
	root := t.TempDir()
	opts := testOptions()
	s := openTestStore(t, root, opts)
	e := NewEngine(s, nil)
	entered, release := make(chan struct{}), make(chan struct{}) // entered 表示已经进入持久化回调，release 决定何时允许它返回。
	var unblock sync.Once                                        // 失败清理和正常收口都可能唤醒写者，只允许关闭一次。
	resume := func() { unblock.Do(func() { close(release) }) }
	// 任意断言失败仍唤醒任务并等待清理，避免把后一个测试锁在同一临时目录。
	defer func() { resume(); _ = e.Close() }()
	var once sync.Once
	s.onCommit = func() {
		if s.index.Complete { // 普通 GOP 检查点沿用实际路径，仅阻塞完成段提交。
			once.Do(func() { close(entered); <-release }) // 只阻塞第一次结束，后面的最终收口必须能够自然返回。
		}
	}
	now := time.Now() // 稳定的时间锚用于合成同一采集代际的测试视频。
	push := func(seq uint64, key bool) error {
		f := engineFrame(now, 1000000+(seq-1)*100000, seq, key) // 递增序号属于同一 H.264 参考链，第一帧和第十一帧用 IDR。
		f.DurationUS = 100000                                   // 每秒十帧使第十一帧精确跨过一秒测试段长。
		// 当前时间只表示输入年龄。PTS 按人为采集节拍，整个测试窗口小于时钟换代阈值。
		f.ObservedAt = time.Now()
		return e.Push(f)
	}
	for seq := uint64(1); seq <= 10; seq++ {
		if err := push(seq, seq == 1); err != nil {
			t.Fatal(err)
		}
	}
	// 用有界等待检查发起轮转的 IDR 能返回。旧同步实现会一直停在 onCommit。
	ready := make(chan error, 1)
	go func() { ready <- push(11, true) }() // 该帧负责启动轮转，也应成为下一段的首个已接受样本。
	select {
	case <-entered: // 此时不能靠磁盘速度碰巧完成轮转来使断言通过。
	case <-time.After(3 * time.Second):
		resume()
		<-ready
		t.Fatal("rotation never entered")
	}
	select {
	case err := <-ready:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(250 * time.Millisecond): // 在真正解除阻塞前要求返回；仅用于检测同步阻塞回归。
		resume()
		<-ready
		t.Fatal("IDR blocked on segment finalization")
	}
	// 文件句柄仍归后台任务，P 帧只追加到新 GOP 的既有压缩缓冲。
	for seq := uint64(12); seq <= 17; seq++ {
		if err := push(seq, false); err != nil {
			t.Fatal(err)
		}
	}
	if len(e.samples) != 7 { // 一个 IDR 加六个引用它的 P 帧，验证缓冲内的完整 GOP。
		t.Fatal("reference chain lost during rotation")
	}
	ended := make(chan error, 1) // 在单独调用者中模拟真实停录，以便验证资源交接顺序。
	go func() { ended <- e.Finish("stop") }()
	// 正常收口不能在写入任务未退出前提交新 GOP 或交接 store。
	select {
	case <-ended:
		t.Fatal("finish did not wait for writer")
	case <-time.After(25 * time.Millisecond): // 写者持锁期间停录应保持进行中，最终完成另有超时检查。
	}
	resume()
	select {
	case err := <-ended:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("writer did not return ownership")
	}
	if !s.index.Complete || len(s.index.Fragments) != 1 || s.index.Fragments[0].Samples != 7 { // 等待写者交接后才读取索引，避免测试自身产生数据竞争。
		t.Fatal("new segment missing queued samples")
	}
}

// TestDetectionObservationBoundary 防止截断、未知版本和错误坐标被解读成空场，从而提前结束在场区间。
func TestDetectionObservationBoundary(t *testing.T) {
	base := make([]byte, 21)                         // 一帧仅有一个人员框，同时作为每个变体的有效对照。
	base[0], base[1], base[12] = 1, 1, 1             // 首个目标类别和响应版本独立，后续变体复用相同的合法坐标。
	binary.LittleEndian.PutUint64(base[4:], 7000000) // 设备单调 PTS，无需与本机 UTC 建立映射。
	binary.LittleEndian.PutUint16(base[17:], 10000)  // 框恰好覆盖右边界；万分比 10000 本身合法。
	binary.LittleEndian.PutUint16(base[19:], 10000)  // 下边界同样闭合，裁剪后仍有面积。
	_, boxes, err := decodeObservation(base)
	if err != nil || len(boxes) != 1 || boxes[0].foot != (detectPoint{5000, 10000}) {
		t.Fatal("full-frame bounds", err)
	}
	// v3 分数 100 合法；越界分数和旧类别强位均不能解释成有效观察。
	scored := append(bytes.Clone(base), 100) // 从同一矩形构造带分数的布局，避免几何差异掩盖协议错误。
	scored[0] = 3
	if _, boxes, err := decodeObservation(scored); err != nil || len(boxes) != 1 || boxes[0].score != 100 {
		t.Fatal("scored observation", err)
	}
	scored[21] = 101 // 最小非法分数比百分制上限多一，不能截断或钳到一百。
	if _, _, err := decodeObservation(scored); err == nil {
		t.Fatal("out of range score accepted")
	}
	scored[21], scored[3] = 65, 1 // 恢复有效分数，仅留下过时的人形整类强标志，检查迁移边界。
	if _, _, err := decodeObservation(scored); err == nil {
		t.Fatal("per-class strong flag accepted in v3")
	}
	for _, tc := range []struct {
		name   string
		change func([]byte) []byte // 每一项都接收一份独立的完整消息。
	}{
		{"shortHeader", func(b []byte) []byte { return b[:11] }},                                     // 保留半个 PTS 时不得读取越界。
		{"shortBox", func(b []byte) []byte { return b[:20] }},                                        // 缺少坐标高字节时不得补零。
		{"extraByte", func(b []byte) []byte { return append(b, 0) }},                                 // 不吞掉本协议未定义的尾随数据。
		{"futureVersion", func(b []byte) []byte { b[0] = 4; return b }},                              // 新布局必须经过明确协商。
		{"reserved", func(b []byte) []byte { b[3] = 1; return b }},                                   // 头部扩展不能被误解释成版本 1。
		{"tooMany", func(b []byte) []byte { b[1] = 33; return append(b, make([]byte, 32*9)...) }},    // 长度匹配仍须满足业务上限。
		{"zeroPTS", func(b []byte) []byte { clear(b[4:12]); return b }},                              // 无采集时钟不能定位到录像段。
		{"highPTS", func(b []byte) []byte { b[11] = 128; return b }},                                 // 拒绝不能参与有符号微秒换算的值。
		{"class", func(b []byte) []byte { b[12] = 4; return b }},                                     // 未发布的类别不能写入物模型。
		{"zeroWidth", func(b []byte) []byte { clear(b[17:19]); return b }},                           // 补边裁剪后退化的矩形无脚点轨迹。
		{"tooLow", func(b []byte) []byte { binary.LittleEndian.PutUint16(b[19:], 10001); return b }}, // 刚好越过原图的下界。
	} {
		t.Run(tc.name, func(t *testing.T) {
			pts, result, err := decodeObservation(tc.change(bytes.Clone(base)))
			if err == nil || pts != 0 || len(result) != 0 {
				t.Fatal("invalid result accepted") // 任一坏框应使整次观察失败。
			}
		})
	}
	// 合法的空场仍应用 PTS 推进规则时钟，绝不能与上述协议错误混为同一种输入。
	empty := bytes.Clone(base[:12])
	empty[1] = 0
	if pts, result, err := decodeObservation(empty); err != nil || pts != 7000000 || len(result) != 0 {
		t.Fatal("empty observation lost clock", err)
	}
}

// TestDetectionPresenceTimeout 核对各类别在场区间在续接窗口两侧的身份和时间。
func TestDetectionPresenceTimeout(t *testing.T) {
	for _, test := range []struct {
		target byte
		gapUS  uint64
	}{{1, 3_000_000}, {2, 750_000}, {3, 750_000}, {4, 750_000}} {
		t.Run(targetNames[test.target], func(t *testing.T) {
			tl := newTimeline(DetectionConfig{Enabled: true})
			const start = 9_000_000
			boxes := []detectBox{{target: test.target}}
			tl.observe(start, boxes)
			first := tl.active[test.target].ID
			tl.observe(start+test.gapUS-1, nil) // 漏检只推进采样水位，活动区间仍停在原命中时刻。
			if tl.active[test.target].Last != start {
				t.Fatal("empty observation extended presence")
			}
			resumed := start + test.gapUS
			tl.observe(resumed, boxes) // 恰好到达边界，保留原始身份并以真实命中更新结束时间。
			active := tl.active[test.target]
			if first == "" || active.ID != first || active.First != start || active.Last != resumed || len(tl.facts) != 0 {
				t.Fatal("short occlusion split presence", active)
			}

			tl.observe(resumed+test.gapUS+1, nil) // 超时以最后一次真实命中为准，而非过程起点。
			tl.observe(resumed+test.gapUS+2, boxes)
			if len(tl.facts) != 1 || tl.active[test.target].ID == first || tl.facts[0].Last != resumed {
				t.Fatal("distinct presence joined across gap")
			}
		})
	}
}

// TestPersonResumesAcrossSealedSegment 验证遮挡跨段时，已冻结包保持字节不变，后续段接回原人形身份。
func TestPersonResumesAcrossSealedSegment(t *testing.T) {
	s := openTestStore(t, t.TempDir(), testOptions())
	defer s.Close()
	tl := newTimeline(DetectionConfig{Enabled: true})
	s.detector = tl
	const base uint64 = 10_000_000
	const utc int64 = 1794880800000000
	init := testInit(t)

	// 第一段冻结时仍处于遮挡中。该段只报告截止当时实际确认的时间。
	tl.observe(detectionFixture(t, base+200_000, 1, 4450, 6000))
	tl.observe(base+900_000, nil)
	if err := s.writeAV(init, base, utc, testSamples(30), nil, 0); err != nil {
		t.Fatal(err)
	}
	firstID := s.index.ID
	if err := s.Finish("rotation"); err != nil {
		t.Fatal(err)
	}
	first, err := readReport(s.dir, firstID)
	if err != nil {
		t.Fatal(err)
	}

	// 第二段的人形在 750 毫秒之后、3 秒之内重新确认，沿用同一检测过程。
	tl.observe(base+1_533_333, nil)
	tl.observe(detectionFixture(t, base+1_866_666, 1, 4450, 6000))
	if err = s.writeAV(init, base+1_000_000, utc+1_000_000, testSamples(30), nil, 0); err != nil {
		t.Fatal(err)
	}
	secondID := s.index.ID
	if err = s.Finish("stop"); err != nil {
		t.Fatal(err)
	}
	second, err := readReport(s.dir, secondID)
	if err != nil {
		t.Fatal(err)
	}
	frozen, err := readReport(s.dir, firstID)
	if err != nil || !sameReportPackets(first.Packets, frozen.Packets) {
		t.Fatal("resume changed the frozen previous report", err)
	}
	var a, b indexEvent
	if err = json.Unmarshal(first.Packets[0], &a); err != nil {
		t.Fatal(err)
	}
	if err = json.Unmarshal(second.Packets[0], &b); err != nil {
		t.Fatal(err)
	}
	if len(a.Params.Detections) != 1 || len(b.Params.Detections) != 1 {
		t.Fatal("expected one person presence mark per segment")
	}
	previous, resumed := a.Params.Detections[0], b.Params.Detections[0]
	if previous.ID != resumed.ID || previous.End != utcMillis(utc+200_000) ||
		resumed.Start != utcMillis(utc+1_000_000) || resumed.End != utcMillis(utc+1_866_666) {
		t.Fatal("incorrect person presence identity or interval", previous, resumed)
	}
}
