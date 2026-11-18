package recording

import (
	"context"
	"encoding/binary"
	"encoding/json"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"testing"
	"time"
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

// TestAutomaticConfirmation 将弱闪现、持续目标和同一时刻的其他类别放在同一个采集时钟内。
func TestAutomaticConfirmation(t *testing.T) {
	var w sensitivityWindow
	var pts uint64
	frame := func(mask, strong byte) byte {
		pts += 333333
		var boxes []detectBox
		for i := byte(0); i < 4; i++ {
			if mask&(1<<i) != 0 {
				boxes = append(boxes, detectBox{target: i + 1})
			}
		}
		var result byte
		for _, b := range w.filter(pts, boxes, strong) {
			result |= 1 << (b.target - 1)
		}
		return result
	}
	// 连续在场的人不进入干扰计数；一次强命中立即通过，宠物每次只弱闪一帧。
	for i := 0; i < 90; i++ {
		mask := byte(1)
		if i == 4 || i == 14 || i == 24 {
			mask |= 4
		}
		strong := byte(0)
		if i == 0 {
			strong = 1
		}
		if got := frame(mask, strong); got != 1 {
			t.Fatalf("continuous person or flicker at %d: %d", i, got)
		}
	}
	if !w.classes[2].strict || w.classes[0].strict {
		t.Fatal("interference leaked between classes")
	}
	// 干扰类需连续三帧；人离场又出现后仍按两帧确认。强宠物单帧也可立即确认。
	if frame(4, 0) != 0 || frame(5, 0) != 0 || frame(5, 0) != 5 || frame(0, 0) != 0 || frame(4, 4) != 4 {
		t.Fatal("incorrect confirmation thresholds")
	}
	for i := 0; i < 180; i++ {
		frame(0, 0)
	}
	if w.classes[2].strict {
		t.Fatal("stable scene did not recover")
	}
	// 取消、缺帧和 PTS 间断不能把前后两次弱观察拼成一次连续目标。
	if frame(8, 0) != 0 {
		t.Fatal("first weak motion passed")
	}
	pts += 1000000
	if frame(8, 0) != 0 || frame(8, 0) != 8 {
		t.Fatal("motion crossed clock gap")
	}
}

// motionFixture 实现本地控制接口，只返回合成的移动元数据，不获取板卡或模型。
type motionFixture struct {
	pts   uint64
	stops int
}

// Running 表达本例媒体寿命，最后一次更新主动关闭检测，录像会话仍存活。
func (*motionFixture) Running() bool { return true }

// DeviceControl 以有限节拍产生观察，指定值触发传输错误以检查旧策略恢复。
func (f *motionFixture) DeviceControl(ctx context.Context, op byte, in []byte) ([]byte, error) {
	if op == media.DeviceDetectStop {
		f.stops++
		return nil, nil
	}
	if op != media.DeviceDetect || len(in) != 3 || in[0] != 1 || in[1] != 8 || in[2] == 13 {
		return nil, errors.New("fixture refused detection")
	}
	select {
	case <-ctx.Done():
		return nil, ctx.Err()
	case <-time.After(time.Millisecond):
	}
	f.pts += 333333
	raw := make([]byte, 12)
	raw[0], raw[2], raw[3] = 2, 1, 8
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
	defer func() { cancel(); <-session.done }()
	cfg := DetectionSettings{present: true, enabled: true, types: [4]string{"motion"}, auto: true, sensitivity: 50}
	if err := runner.SetDetection(ctx, cfg); err != nil {
		t.Fatal(err)
	}
	bad := cfg
	bad.sensitivity = 13
	if err := runner.SetDetection(ctx, bad); err == nil || runner.policy != cfg.policy() {
		t.Fatal("failed hardware write replaced policy")
	}
	if err := runner.SetDetection(ctx, DetectionSettings{}); err != nil {
		t.Fatal(err)
	}
	// 当前段原先使用 schema 2；热启用产生的首条事实在同一检查点升级。
	index := Index{SchemaVersion: 2, CaptureStartUS: 1, StartUTCUS: 1, EndUTCUS: 9000000, Fragments: []Fragment{{}}}
	tl.collect(&index, true)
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
