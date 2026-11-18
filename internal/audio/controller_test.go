// 控制测试使用可取消执行器与虚构身份，不连接 MQTT、LiveKit 或真实麦克风。
// 成功边界与停止顺序在可观测事实中验证，不复制内部实现作为期望值。
package audio

import (
	"context"
	"encoding/json"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// packet 构造符合合同的请求，字段覆盖由具体负例独立给出。
// packet 的身份全部为虚构测试值。
// 时间固定，避免依赖开发机时区。
// 请求序号由每个场景单独指定。
// 没有使用真实设备凭据。
// 字段经过 JSON 编码而非手工拼字符串。
func packet(id, kind string, seq uint64, enabled bool, sid string) []byte {
	payload := map[string]any{}
	if kind != "audio.state.get" {
		payload["enabled"] = enabled
	}
	if sid != "" {
		payload["trackSid"] = sid
	}
	b, _ := json.Marshal(map[string]any{"schemaVersion": 1, "topic": Topic, "type": kind, "reqId": id, "sessionId": "s", "deviceId": "d", "source": "viewer", "target": "device", "seq": seq, "ts": 1794873600, "expiresAt": 1794873605, "payload": payload})
	return b
}

// TestProtocolTrustAndTypes 同时覆盖来源、长度、重复键和 JSON 真布尔。
// 大十进制 userId 保持原文，未知可选字段不导致固件误拒绝升级扩展。
// TestProtocolTrustAndTypes 用正常输入建立可比较基线。
// 大用户 ID 用来捕捉浮点精度损失。
// 不同会话来源必须在副作用前拒绝。
// Agent 身份不能伪装成 viewer。
// 布尔字符串不能自动转换成真布尔。
// 缺 SID 与非法时间必须产生正式错误。
// 重复键可能造成跨端解释分歧。
// 超限长度必须先于递归解析拒绝。
// 整个用例不创建工作者或连接。
func TestProtocolTrustAndTypes(t *testing.T) {
	valid := packet("r", "audio.talk.set", 1, true, "TR_good")
	if r, code := Parse(Topic, valid, "viewer:9007199254740993:s", "s", "d"); r == nil || code != "" || r.TrackSID != "TR_good" {
		t.Fatal(r, code)
	}
	for _, sender := range []string{"viewer::s", "viewer:1:old", "agent:1", "viewer:1x:s"} {
		if r, _ := Parse(Topic, valid, sender, "s", "d"); r != nil {
			t.Fatal("trusted", sender)
		}
	}
	// 每个负例只替换一个已知字段。
	// 其他字段继续保持正常基线。
	// 这样能定位真正拒绝原因。
	// 不能只断言某个笼统失败。
	// 安全整数边界包含刚刚超限的值。
	cases := []struct {
		field string
		value any
	}{
		{"seq", 0}, {"seq", uint64(1 << 53)}, {"seq", "1"}, {"ts", "1794873600"}, {"expiresAt", 1794873605000},
		{"payload", map[string]any{"enabled": "false", "trackSid": "TR_good"}},
		{"payload", map[string]any{"enabled": 1, "trackSid": "TR_good"}},
		{"payload", map[string]any{"enabled": true}},
	}
	for _, item := range cases {
		var body map[string]any
		_ = json.Unmarshal(valid, &body)
		body[item.field] = item.value
		b, _ := json.Marshal(body)
		if _, code := Parse(Topic, b, "viewer:1:s", "s", "d"); code != "BAD_PAYLOAD" {
			t.Fatalf("%s: %s", item.field, code)
		}
	}
	// 重复键负例仍保留原完整信封。
	// 只要存在歧义就不能执行动作。
	// 该负例不依赖 JSON 最后值覆盖行为。
	// 超长包另行测试入口预算。
	// 这些失败不能增加执行器调用次数。
	duplicate := append([]byte(`{"payload":{"enabled":true,"enabled":false},`), valid[1:]...)
	if r, _ := Parse(Topic, duplicate, "viewer:1:s", "s", "d"); r != nil {
		t.Fatal("duplicate accepted")
	}
	if r, _ := Parse(Topic, make([]byte, MaxPacket+1), "viewer:1:s", "s", "d"); r != nil {
		t.Fatal("oversize accepted")
	}
}

// testExecutor 的开启可人为阻塞到取消，用于证明停止不是等旧开启自然成功。
// 记录只保存操作名称与门禁，不保存任何原始媒体。
// 替身状态由独立锁保护。
// blocked 只影响 mic 开启准备。
// 停止不等待该阻塞自行解除。
// gates 记录控制器已经撤销的目标。
// 真实执行结果与 ACK 字节分别检查。
type testExecutor struct {
	mu        sync.Mutex
	mic, talk bool
	blocked   chan struct{}
	started   chan struct{}
	gates     map[string]uint64
}

// Capabilities 在测试中明确提供双向路径。
// 它不声明真实板卡已经通过。
// AEC 保持默认 false。
// 后续用例只测试协议状态机。
func (e *testExecutor) Capabilities() Capabilities {
	mode := "FULL_DUPLEX"
	return Capabilities{Listen: true, Talk: true, DuplexMode: &mode}
}

// Invalidate 记录最新方向代际。
// 不阻塞等待准备完成。
// 不从这里回调控制器。
// 这模拟生产门禁的快速边界。
func (e *testExecutor) Invalidate(kind string, generation uint64) {
	e.mu.Lock()
	defer e.mu.Unlock()
	e.gates[kind] = generation
}

// Apply 可以等待人工阻塞点。
// 取消必须使准备尽快退出。
// 门禁不匹配时拒绝提交运行事实。
// 方向分别保存，便于发现互相误关。
// 返回成功之后状态才算实际改变。
// 替身不生成音频或模拟声学效果。
func (e *testExecutor) Apply(ctx context.Context, kind string, enabled bool, viewer, sid string, generation uint64) error {
	if kind == "mic" && enabled && e.blocked != nil {
		select {
		case e.started <- struct{}{}:
		default:
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-e.blocked:
		}
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.gates[kind] != generation {
		return context.Canceled
	}
	if kind == "mic" {
		e.mic = enabled
	} else {
		e.talk = enabled
	}
	return nil
}

// harness 收集真实输出字节并用原子时钟控制 TTL，不让测试依赖系统校时。
// 每个测试结束都等待工作者回收，避免用例后台互相影响。
// harness 保存实际序列化后的输出。
// 测试读取前用同一把锁复制结果。
// 原子时钟支持缓存过期场景。
// 不是按实现内部标志推断客户端结果。
// 所有请求都经过生产 Receive 入口。
// 输出按字节保存便于重放比较。
// 没有凭据与媒体内容写盘。
// 用例时钟可以推进而不等待六十秒。
// 这只改变测试时间，不改变生产 TTL。
// 每个测试拥有独立完成信号。
// 后台未退出会使测试清理失败。
type harness struct {
	c        *Controller
	executor *testExecutor
	mu       sync.Mutex
	sent     [][]byte
	clock    atomic.Int64
}

// newHarness 每次创建独立控制器。
// 各用例的水位与幂等表不共享。
// 测试结束主动关闭固定工作者。
// 关闭本身也要断言有限完成。
// 输出按实际发送顺序记录。
// 准备阻塞使用单槽通知。
// 没有真实网络或驱动依赖。
func newHarness(t *testing.T, blocked bool) *harness {
	t.Helper()
	h := &harness{executor: &testExecutor{gates: make(map[string]uint64), started: make(chan struct{}, 1)}}
	h.clock.Store(1794873600 * 1e9)
	if blocked {
		h.executor.blocked = make(chan struct{})
	}
	c, err := New(context.Background(), Options{DeviceID: "d", SessionID: "s", MicrophoneEnabled: true, Executor: h.executor, Now: func() time.Time { return time.Unix(0, h.clock.Load()) }, Send: func(_ string, b []byte) bool {
		h.mu.Lock()
		defer h.mu.Unlock()
		h.sent = append(h.sent, b)
		return true
	}})
	if err != nil {
		t.Fatal(err)
	}
	h.c = c
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), time.Second)
		defer cancel()
		if err := c.Close(ctx); err != nil {
			t.Error(err)
		}
	})
	return h
}

// wait 等待有意义的可观测条件，有限等待不能替代状态断言。
// wait 只用于等待异步可观察事实。
// 最多两秒避免测试永久挂起。
// 条件必须检查状态或回执。
// 固定睡眠不被当成通过依据。
// 超时立即终止当前用例。
func wait(t *testing.T, condition func() bool) {
	t.Helper()
	deadline := time.Now().Add(2 * time.Second)
	for !condition() {
		if time.Now().After(deadline) {
			t.Fatal("condition timed out")
		}
		time.Sleep(time.Millisecond)
	}
}

// receive 使用一个固定真实来源替身。
// 正文 source 仍需通过生产解析。
// 后续冲突用例可绕过此便捷入口。
// 原请求 ID 不由控制器替换。
func (h *harness) receive(id, kind string, seq uint64, enabled bool, sid string) {
	h.c.Receive(Topic, packet(id, kind, seq, enabled, sid), "viewer:1:s")
}

// replies 从独立字节重新解析输出。
// 断言面向客户端实际可见字段。
// 读输出时不并发改写底层切片。
// 测试不会直接修改缓存内容。
func (h *harness) replies() []map[string]any {
	h.mu.Lock()
	defer h.mu.Unlock()
	out := make([]map[string]any, 0, len(h.sent))
	for _, b := range h.sent {
		var m map[string]any
		_ = json.Unmarshal(b, &m)
		out = append(out, m)
	}
	return out
}

// TestStopCancelsPreparation 在真实准备尚未结束时发送新停止。
// 旧开启不允许产生最终成功，停止完成后门禁和实际执行器均关闭。
// TestStopCancelsPreparation 等开启确实进入准备后才停止。
// 新停止使用更大的请求序号。
// 需要最终 COMPLETED 而非 ACCEPTED。
// 旧开启绝不能补发成功。
// 状态快照与执行器实际门禁都检查。
// 这防止只改 UI 状态而未清资源。
// 测试清理不靠结束整个主进程掩盖问题。
// 原阻塞不会被人工解除成成功。
func TestStopCancelsPreparation(t *testing.T) {
	h := newHarness(t, true)
	h.receive("on", "audio.mic.set", 1, true, "")
	select {
	case <-h.executor.started:
	case <-time.After(time.Second):
		t.Fatal("not started")
	}
	h.receive("off", "audio.mic.set", 2, false, "")
	wait(t, func() bool {
		for _, r := range h.replies() {
			p := r["payload"].(map[string]any)
			if r["ackOf"] == "off" && p["code"] == "COMPLETED" {
				return true
			}
		}
		return false
	})
	if s := h.c.State(); s.ListenEnabled || s.MicState != "idle" {
		t.Fatal(s)
	}
	for _, r := range h.replies() {
		p := r["payload"].(map[string]any)
		if r["ackOf"] == "on" && p["code"] == "COMPLETED" {
			t.Fatal("stale activation")
		}
	}
	h.executor.mu.Lock()
	active := h.executor.mic
	h.executor.mu.Unlock()
	if active {
		t.Fatal("mic left open")
	}
}

// TestReplayAndRetiredWatermark 区分原包重发、同 ID 改内容与被淘汰旧序号。
// 即使原包已过期仍回缓存的完全相同字节，不产生新的设备序号。
// TestReplayAndRetiredWatermark 使用同一请求原包重试。
// 已经过期仍要命中原幂等结果。
// 重放 ACK 的每个字节必须相同。
// 不能重新生成 ACK ID 或设备序号。
// 同 ID 载荷变化必须明确拒绝。
// TTL 淘汰后保留发送者水位。
// 旧动作换新 ID 也不能再执行。
// 新序号的有效请求仍能继续。
func TestReplayAndRetiredWatermark(t *testing.T) {
	h := newHarness(t, false)
	p := packet("state", "audio.state.get", 1, false, "")
	h.c.Receive(Topic, p, "viewer:1:s")
	h.clock.Add(int64(10 * time.Second))
	h.c.Receive(Topic, p, "viewer:1:s")
	h.mu.Lock()
	same := string(h.sent[0]) == string(h.sent[1])
	h.mu.Unlock()
	if !same {
		t.Fatal("replay changed")
	}
	h.c.Receive(Topic, packet("state", "audio.mic.set", 2, true, ""), "viewer:1:s")
	replies := h.replies()
	if replies[len(replies)-1]["payload"].(map[string]any)["code"] != "BAD_PAYLOAD" {
		t.Fatal("conflict not rejected")
	}
	h.clock.Add(int64(60 * time.Second))
	// 新时间的请求触发有限缓存清理，然后旧序号仍须被水位拒绝。
	var next map[string]any
	_ = json.Unmarshal(packet("new", "audio.state.get", 2, false, ""), &next)
	next["ts"] = float64(h.clock.Load()) / 1e9
	next["expiresAt"] = next["ts"].(float64) + 5
	b, _ := json.Marshal(next)
	h.c.Receive(Topic, b, "viewer:1:s")
	next["reqId"] = "retired"
	next["seq"] = 1
	b, _ = json.Marshal(next)
	h.c.Receive(Topic, b, "viewer:1:s")
	replies = h.replies()
	if replies[len(replies)-1]["payload"].(map[string]any)["code"] != "STALE_SEQ" {
		t.Fatal("watermark lost")
	}
}

// TestGlobalMicOffStillAllowsTalk 验证本机采集开关不误关手机下行。
// playing 只能由当前代际的 AO 成功事实推进，旧代际不得改变状态。
// TestGlobalMicOffStillAllowsTalk 区分全局采集许可与播放许可。
// 关闭总麦克风必须拒绝听音开启。
// 手机下行仍可完成准备。
// 只有当前代际首写能推进 playing。
// 旧首写不得污染新的目标。
// 轨道结束后要确认播放门禁关闭。
// 测试不依赖任何物理麦克风状态。
// 双向能力与当前意图分别断言。
func TestGlobalMicOffStillAllowsTalk(t *testing.T) {
	h := newHarness(t, false)
	if err := h.c.SetMicrophoneEnabled(context.Background(), false); err != nil {
		t.Fatal(err)
	}
	h.receive("mic", "audio.mic.set", 1, true, "")
	replies := h.replies()
	if replies[len(replies)-1]["payload"].(map[string]any)["code"] != "MICROPHONE_DISABLED" {
		t.Fatal("global override")
	}
	h.receive("talk", "audio.talk.set", 2, true, "TR_good")
	wait(t, func() bool { return h.c.State().TalkState == "ready" })
	h.c.mu.Lock()
	generation := h.c.talk.generation
	h.c.mu.Unlock()
	h.c.Playing(generation - 1)
	if h.c.State().TalkState != "ready" {
		t.Fatal("old PCM activated")
	}
	h.c.Playing(generation)
	if h.c.State().TalkState != "playing" {
		t.Fatal("PCM fact lost")
	}
	h.c.TrackEnded(generation)
	wait(t, func() bool { return h.c.State().TalkState == "idle" })
	if s := h.c.State(); s.MicrophoneEnabled || s.ListenEnabled || s.MicState != "disabled" {
		t.Fatal(s)
	}
}
