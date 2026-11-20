package recording

import (
	"context"
	"encoding/binary"
	"encoding/json"
	"errors"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// TestDetectionSettingsOwnership 固定整体替换边界。非法数组中的前一行也不能局部生效。
func TestDetectionSettingsOwnership(t *testing.T) {
	s := DefaultDetectionSettings(true)
	for _, raw := range []string{`null`, `[{}]`, `[{"channel":0,"enabled":false,"types":null}]`, `[{"channel":0,"enabled":true,"types":[1]}]`, `[{"channel":0,"enabled":false,"types":["crying"]}]`, `[{"channel":0,"enabled":true,"types":[],"sensitivity":101}]`, `[{"channel":0,"enabled":true,"types":[],"autoSensitivity":null}]`, `[{"channel":0,"enabled":true,"types":[],"extra":false}]`, `[{"channel":0,"enabled":true,"types":[]},{"channel":0,"enabled":false,"types":[]}]`} {
		if err := s.UnmarshalJSON([]byte(raw)); err == nil || s != DefaultDetectionSettings(true) {
			t.Fatalf("accepted or partially applied %s", raw)
		}
	}
	// 合同内但设备上不存在的通道与语法错误使用不同错误码。
	if err := s.UnmarshalJSON([]byte(`[{"channel":1,"enabled":true,"types":[]}]`)); !errors.Is(err, ErrDetectionChannel) {
		t.Fatal(err)
	}
	for _, raw := range []string{`[]`, `[{"channel":0,"enabled":false,"types":[],"sensitivity":0,"autoSensitivity":false}]`, `[{"channel":0,"enabled":true,"types":["motion","pet","vehicle","person"],"sensitivity":100,"autoSensitivity":true}]`} {
		if err := json.Unmarshal([]byte(raw), &s); err != nil {
			t.Fatal(err)
		}
		got, err := json.Marshal(s)
		if err != nil || string(got) != raw {
			t.Fatalf("round trip %s: %s %v", raw, got, err)
		}
	}
	// 可选项未提供时恢复手动基准；显式 0 与 100 已由完整往返覆盖。
	if err := s.UnmarshalJSON([]byte(`[{"channel":0,"enabled":true,"types":["motion"]}]`)); err != nil || s.policy() != (detectionPolicy{8, 50, false}) {
		t.Fatal(s, err)
	}
}

// TestDetectionTiers 覆盖三档边界。同档保存原始值，传给分析线程的策略相同。
func TestDetectionTiers(t *testing.T) {
	for _, tc := range []struct {
		value, level int     // 输入是平台原值，期望档位是传给媒体端的执行值。
		scores       [4]byte // 零号槽是保留位，后三项按人、车、宠物排列。
	}{
		{0, 0, [4]byte{0, 80, 80, 60}}, {33, 0, [4]byte{0, 80, 80, 60}}, // 同测最低值和减少误报档的右端点。
		{34, 50, [4]byte{0, 65, 70, 50}}, {50, 50, [4]byte{0, 65, 70, 50}}, {66, 50, [4]byte{0, 65, 70, 50}}, // 旧设备最常用的 50 和均衡档的两个边界应执行同一策略。
		{67, 100, [4]byte{0, 60, 60, 40}}, {100, 100, [4]byte{0, 60, 60, 40}}, // 优先检出从 67 开始，平台的最大合法值仍可回读。
	} {
		s := DefaultDetectionSettings(true)
		s.sensitivity = tc.value
		if p := s.policy(); p.sensitivity != tc.level || p.entryScores() != tc.scores || s.sensitivity != tc.value {
			t.Fatalf("level for %d: %+v", tc.value, p)
		}
	}
}

// TestObjectConfirmation 验证手动和自动共用的新事件门槛，低分仅可接续同一空间目标。
func TestObjectConfirmation(t *testing.T) {
	for _, auto := range []bool{false, true} {
		var w sensitivityWindow // 两种模式各自从没有候选历史的状态启动。
		var pts uint64
		p := detectionPolicy{7, 50, auto}
		frame := func(boxes ...detectBox) []detectBox { pts += 333333; return w.filter(pts, boxes, 0, p) } // 使用硬件采样间隔推进虚拟时钟，测试无需实际等待。
		a := detectBox{target: 1, foot: detectPoint{2000, 4000}, width: 800, height: 1400, score: 65}      // 人形恰好达到均衡档新建门槛，边界分数应参与投票。
		b := a
		b.foot.x = 8000
		b.score = 100 // 第二处即使是满分，也必须在自己的位置取得第二次观测。
		weak := a
		weak.score = 64 // 此分数落在接续区间，只能跟随已建立的轨迹。
		// 两个地点各闪现一次不能互为第二票；低分也不能成为第一票。
		if len(frame(weak)) != 0 || len(frame(a)) != 0 || len(frame(b)) != 0 {
			t.Fatal("isolated candidate confirmed")
		}
		if hit := frame(a); len(hit) != 1 || hit[0].foot != a.foot || hit[0].score != a.score { // 只核对 A 的位置，防止第二处高分框抢先建立在场。
			t.Fatal("missing middle observation broke confirmation")
		}
		weak.score = 55 // 在接续门槛的闭区间端点复验已确认的人。
		if len(frame(weak)) != 1 {
			t.Fatal("continuation at the floor lost")
		}
		// 不同地点的弱目标不能借用本类另一位置的已确认身份。
		other := weak
		other.foot.x = 8000 // 让弱框重访之前出现过但一直没有确认的位置。
		if hit := frame(weak, other); len(hit) != 1 || hit[0] != weak {
			t.Fatal("unrelated weak target prolonged")
		}
		pts += 1000000 // 模拟分析暂停，恢复后必须重新积累真实帧。
		if len(frame(weak)) != 0 || len(frame(a)) != 0 || len(frame(a)) != 1 {
			t.Fatal("clock gap retained evidence")
		}
	}
}

// TestCrossingDuringConfirmation 验证确认窗口本身的越线和入区在确认帧结算一次。
func TestCrossingDuringConfirmation(t *testing.T) {
	for _, strict := range []bool{false, true} {
		tl := newTimeline(DetectionConfig{Enabled: true, Rules: []DetectionRule{
			{"gate", "lineCrossing", 5000, 3000, 5000, 8000}, // 警戒线与下方区域左边界重合，同一次穿越应保留两个规则身份。
			{"yard", "regionIntrusion", 5000, 3000, 9000, 8000},
		}})
		var w sensitivityWindow
		w.classes[1].strict = strict // 直接设置已完成窗口的状态，聚焦严格确认期间的几何行为。
		var pts uint64
		step := func(x int) {
			pts += 333333
			b := detectBox{target: 1, score: 80, width: 800, height: 1200, foot: detectPoint{x, 6000}} // 三次观测保持宽高，位移在一个框尺度内。
			tl.observe(pts, w.filter(pts, []detectBox{b}, 0, detectionPolicy{1, 50, strict}))          // 和正式分析线程一样，先确认再交由录像时间轴结算。
		}
		step(4700) // 第一个脚点位于警戒线左侧和区域外部。
		if len(tl.facts) != 0 || tl.active[1].ID != "" {
			t.Fatal("unconfirmed observation created a mark")
		}
		step(5300) // 第二个脚点同时到达线另一侧和区域内部。
		if strict {
			if len(tl.facts) != 0 || tl.active[1].ID != "" {
				t.Fatal("strict crossing published before confirmation")
			}
			step(5400) // 目标已经在区内，首两票组成的穿越仍须识别。
		}
		if len(tl.facts) != 2 || tl.facts[0].Rule != "gate" || tl.facts[1].Rule != "yard" ||
			tl.facts[0].First != pts || tl.facts[1].First != pts || tl.active[1].First != pts { // 行为和在场的起始均取首次确认时刻，禁止回写首票时间。
			t.Fatalf("crossing lost at confirmation: %+v", tl.facts)
		}
		step(5500) // 继续在区内移动，不能因为第一票回看而再次触发。
		if len(tl.facts) != 2 {
			t.Fatal("confirmation replayed an old crossing")
		}
	}
}

// TestAutomaticConfirmation 只给发生孤立闪现的类别加严；三帧连续、无干扰恢复分别验证。
func TestAutomaticConfirmation(t *testing.T) {
	var w sensitivityWindow
	var pts uint64
	p := detectionPolicy{15, 50, true}
	frame := func(boxes ...detectBox) int { pts += 333333; return len(w.filter(pts, boxes, 0, p)) }
	pet := detectBox{target: 3, foot: detectPoint{1500, 4000}, width: 600, height: 500, score: 70}
	person := pet // 两类目标使用相同几何，以排除位置差异导致的确认时间差。
	person.target = 1
	for i := 0; i < 90; i++ {
		if i == 4 || i == 14 || i == 24 { // 三次猫狗命中各自隔开足够的空场，恰好触发收紧条件。
			if frame(pet) != 0 {
				t.Fatal("single pet confirmed")
			}
		} else {
			frame() // 空观察稳步推进窗口，也让之前的单帧候选自然过期。
		}
	}
	if !w.classes[3].strict || w.classes[1].strict {
		t.Fatal("interference leaked between classes")
	}
	if frame(pet, person) != 0 || frame(pet, person) != 1 || frame(pet, person) != 2 { // 同帧两类同时出现时，第二拍仅人形获准，第三拍才轮到宠物。
		t.Fatal("wrong class admission")
	}
	// 严格期间的 101 不能当作连续三票；离场后重新出现也需要重新确认。
	frame()
	frame() // 第二次空场结束已确认轨迹，再出现时应按严格档起算。
	if frame(pet) != 0 || frame() != 0 || frame(pet) != 0 || frame(pet) != 0 || frame(pet) != 1 {
		t.Fatal("strict streak")
	}
	for i := 0; i < 180; i++ { // 覆盖两个完整的无干扰结算边界，而非只等待固定墙钟时长。
		frame()
	}
	if w.classes[3].strict || frame(pet) != 0 || frame(pet) != 1 {
		t.Fatal("normal confirmation did not recover")
	}
	// 移动没有空间框。弱移动要求连续采样；强变化仍可在首帧通过。
	motion := detectBox{target: 4}
	if frame(motion) != 0 || frame(motion) != 1 {
		t.Fatal("motion weak confirmation")
	}
	pts += 1000000 // 先打断上一次弱运动，再检验强移动首帧即时生效。
	if got := w.filter(pts, []detectBox{motion}, 8, p); len(got) != 1 {
		t.Fatal("strong motion delayed")
	}
}

// motionFixture 实现本地控制接口，只返回合成的移动元数据，不获取板卡或模型。
type motionFixture struct {
	pts   uint64 // 逻辑采集时间，用于稳定复现 3 fps 的节拍。
	stops int    // 记录媒体释放请求以核对停用路径。
}

// Running 表达本例媒体寿命，最后一次更新主动关闭检测，录像会话仍存活。
func (*motionFixture) Running() bool { return true }

// DeviceControl 以有限节拍产生观察，指定值触发传输错误以检查旧策略恢复。
func (f *motionFixture) DeviceControl(ctx context.Context, op byte, in []byte) ([]byte, error) {
	if op == media.DeviceDetectStop {
		f.stops++
		return nil, nil
	}
	if op != media.DeviceDetect || len(in) != 6 || in[0] != 2 || in[1] != 8 || in[2] != 50 || in[3] != 55 || in[4] != 60 || in[5] != 40 { // 校验实际请求布局和三个接续下限，拒绝意外的旧格式。
		return nil, errors.New("fixture refused detection")
	}
	select {
	case <-ctx.Done():
		return nil, ctx.Err()
	case <-time.After(time.Millisecond): // 短时让出分析线程，让热更新和释放命令有机会进入队列。
	}
	f.pts += 333333
	raw := make([]byte, 12)          // 纯移动响应允许零个 NPU 框，仍然必须带完整采集头。
	raw[0], raw[2], raw[3] = 3, 1, 8 // 第三版仅在移动位上提供强证据。
	binary.LittleEndian.PutUint64(raw[4:], f.pts)
	return raw, nil
}

// TestDetectionHotUpdate 通过正式配置入口等待首个观察，验证停用后旧标记仍可写入当前录像。
func TestDetectionHotUpdate(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	tl := newTimeline(DetectionConfig{})
	session := &detectionSession{changes: make(chan detectionChange), done: make(chan struct{})}
	runner := Runner{analysis: session}
	fake := &motionFixture{}
	go func() { defer close(session.done); tl.run(ctx, fake, session, detectionPolicy{}) }()
	defer func() { cancel(); <-session.done }() // 失败断言也要等分析工作者退出，避免与下一用例争用资源。
	cfg := DetectionSettings{present: true, enabled: true, types: [4]string{"motion"}, auto: true, sensitivity: 50}
	if err := runner.SetDetection(ctx, cfg); err != nil {
		t.Fatal(err)
	}
	bad := cfg
	bad.sensitivity = 13 // 跨入减少误报档使伪设备拒绝请求，检验策略生效的事务边界。
	if err := runner.SetDetection(ctx, bad); err == nil || runner.policy != cfg.policy() {
		t.Fatal("failed hardware write replaced policy")
	}
	if err := runner.SetDetection(ctx, DetectionSettings{}); err != nil {
		t.Fatal(err)
	}
	// 当前段原先使用 schema 2；热启用产生的首条事实在同一检查点升级。
	index := Index{SchemaVersion: 2, CaptureStartUS: 1, StartUTCUS: 1, EndUTCUS: 9000000, Fragments: []Fragment{{}}}
	tl.collect(&index, true) // 使用正式索引裁剪路径，确保关闭后的最后一次实测仍可交付。
	if fake.stops == 0 || tl.enabled.Load() || index.SchemaVersion != 3 || len(index.Marks) != 1 || index.Marks[0].Target != "motion" {
		t.Fatalf("hot update lost marker or failed to stop: %+v", index.Marks)
	}
}

// TestDetectionPolicyKeepsSelectedPresence 验证取消移动时正在场的人保持身份，取消类按最后实测 PTS 收口。
func TestDetectionPolicyKeepsSelectedPresence(t *testing.T) {
	tl := newTimeline(DetectionConfig{Enabled: true})
	tl.observe(1000000, []detectBox{{target: 1}, {target: 4}})
	id := tl.active[1].ID
	tl.reconfigurePresence(1)
	tl.observe(1333333, []detectBox{{target: 1}})
	if id == "" || tl.active[1].ID != id || tl.active[1].Last != 1333333 || tl.active[4].ID != "" {
		t.Fatal("changing another type broke the continuing person interval")
	}
	if len(tl.facts) != 1 || tl.facts[0].Target != "motion" || tl.facts[0].Last != 1000000 {
		t.Fatal("removed motion interval was lost or extended")
	}
	// 强移动只有在同帧移动位也存在时有效，丢失预留位约束将污染自动模式的证据。
	raw := make([]byte, 12)
	raw[0], raw[3] = 2, 8
	binary.LittleEndian.PutUint64(raw[4:], 1666666)
	if _, _, err := decodeObservation(raw); err == nil {
		t.Fatal("accepted strong motion without observed motion")
	}
	raw[2] = 1
	if _, boxes, err := decodeObservation(raw); err != nil || len(boxes) != 1 || boxes[0].target != 4 {
		t.Fatal("valid motion observation refused", err)
	}
}
