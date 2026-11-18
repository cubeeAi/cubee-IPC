// 这些回归针对协议中的异步竞态和安全停止，不依赖真实声学环境。
package audio

import (
	"context"
	"fmt"
	"testing"
	"time"
)

// ackCode 按原请求 ID 获取最终业务阶段，不能把任何 ACK 当成当前操作成功。
// ackCode 以原请求身份查找最近阶段。
// 不能混用其他请求的成功结果。
// 遍历的是实际发送的 JSON。
// 不直接读取私有缓存内容。
func (h *harness) ackCode(id string) string {
	code := ""
	for _, r := range h.replies() {
		if r["ackOf"] == id {
			code = r["payload"].(map[string]any)["code"].(string)
		}
	}
	return code
}

// TestCacheFullStopStillClosesPath 先真实开启替身，再填满回执表。
// 新停止即使只能回 BUSY，也必须撤销门禁并完成资源清理。
// TestCacheFullStopStillClosesPath 先观察到 ready。
// 填表使用独立有效的新请求。
// 请求时间保持不变，避免 TTL 提前回收。
// 停止使用比全部记录更大的序号。
// BUSY 不能成为继续播放的理由。
// 最终检查执行器本身已经关闭。
// 查询和停止仍不能退出主控服务。
// 没有把缓存容量改大掩盖问题。
func TestCacheFullStopStillClosesPath(t *testing.T) {
	h := newHarness(t, false)
	h.receive("on", "audio.talk.set", 1, true, "TR_first")
	wait(t, func() bool { return h.c.State().TalkEnabled })
	for i := 2; i <= 32; i++ {
		h.receive(fmt.Sprint(i), "audio.state.get", uint64(i), false, "")
	}
	h.receive("off", "audio.talk.set", 33, false, "")
	wait(t, func() bool { return !h.c.State().TalkEnabled })
	if h.ackCode("off") != "BUSY" {
		t.Fatal(h.ackCode("off"))
	}
	h.executor.mu.Lock()
	active := h.executor.talk
	h.executor.mu.Unlock()
	if active {
		t.Fatal("full cache kept speaker active")
	}
}

// TestRetiredSIDAndForeignOwner 隔离同 SID 重复开启与错误真实发送方。
// 已停止 SID 不得被较新序号重新接管，客户端必须重新发布新轨道。
// TestRetiredSIDAndForeignOwner 的两个来源都符合身份格式。
// 错误来源失败说明检查超出了字符串格式。
// 原来源重复开启应为无操作成功。
// 完成停止后不再接受旧 SID。
// 新轨道 SID 仍可以正常开启。
// 测试跨越完整的开启停止周期。
// 不能用清空整次观看状态绕过退休保护。
// 第二来源不能抢占第一个人的路径。
func TestRetiredSIDAndForeignOwner(t *testing.T) {
	h := newHarness(t, false)
	h.receive("on", "audio.talk.set", 1, true, "TR_one")
	wait(t, func() bool { return h.c.State().TalkEnabled })
	h.c.Receive(Topic, packet("foreign", "audio.talk.set", 1, true, "TR_one"), "viewer:2:s")
	if h.ackCode("foreign") != "TRACK_MISMATCH" {
		t.Fatal(h.ackCode("foreign"))
	}
	h.receive("same", "audio.talk.set", 2, true, "TR_one")
	if h.ackCode("same") != "COMPLETED" {
		t.Fatal(h.ackCode("same"))
	}
	h.receive("off", "audio.talk.set", 3, false, "")
	wait(t, func() bool { return h.ackCode("off") == "COMPLETED" })
	h.receive("retired", "audio.talk.set", 4, true, "TR_one")
	if h.ackCode("retired") != "TRACK_MISMATCH" {
		t.Fatal(h.ackCode("retired"))
	}
	h.receive("new", "audio.talk.set", 5, true, "TR_two")
	wait(t, func() bool { return h.ackCode("new") == "COMPLETED" })
}

// earlyExecutor 在 Apply 返回前注入真实首写通知，模拟媒体与控制跨通道乱序。
// 底层使用同一可观察执行器，只有回调时序发生变化。
// earlyExecutor 只改变首写事件时序。
// 底层完成条件仍来自原执行器。
// 它不让失败的准备产生首写。
// notify 在控制器锁外调用。
// 这是跨通道乱序的可控重现。
type earlyExecutor struct {
	testExecutor
	notify func(uint64)
}

// Apply 先完成真实替身动作。
// 成功开启 talk 才发送首写事实。
// 停止不产生 playing。
// mic 不使用这条回调。
// 错误沿原路径直接返回。
func (e *earlyExecutor) Apply(ctx context.Context, kind string, on bool, sender, sid string, generation uint64) error {
	err := e.testExecutor.Apply(ctx, kind, on, sender, sid, generation)
	if err == nil && kind == "talk" && on && e.notify != nil {
		e.notify(generation)
	}
	return err
}

// TestEarlyPlayingAndMonotonicOutput 保证最终开启 ACK 仍为 ready，随后事实为 playing。
// 设备 ACK 与状态共用递增序号；仅原请求重放允许复用原序号。
// TestEarlyPlayingAndMonotonicOutput 等待真实输出终态。
// 最终开启 ACK 先确认 ready。
// 之后才允许独立 playing 事实。
// ACK 与状态必须共用递增序号。
// 本用例没有原包重试，所以不允许重复序号。
// 不能因事件先到而永久漏掉 playing。
// 也不能把 ACCEPTED 提前写成播放成功。
func TestEarlyPlayingAndMonotonicOutput(t *testing.T) {
	h := newHarness(t, false)
	e := &earlyExecutor{testExecutor: testExecutor{gates: make(map[string]uint64)}}
	// 替换仅在尚未提交任何工作时进行，避免测试制造执行器引用竞态。
	h.c.options.Executor = e
	e.notify = h.c.Playing
	h.receive("on", "audio.talk.set", 1, true, "TR_early")
	wait(t, func() bool { return h.c.State().TalkState == "playing" })
	var sequence uint64
	seenFinal := false
	for _, r := range h.replies() {
		current := uint64(r["seq"].(float64))
		if current <= sequence {
			t.Fatal("device sequence did not advance")
		}
		sequence = current
		payload := r["payload"].(map[string]any)
		if r["ackOf"] == "on" && payload["code"] == "COMPLETED" {
			if payload["state"].(map[string]any)["talkState"] != "ready" {
				t.Fatal("completion fabricated playing")
			}
			seenFinal = true
		}
	}
	if !seenFinal {
		t.Fatal("missing final ACK")
	}
}

// TestGlobalOffCancelsPendingCapture 验证全局关闭打断准备，再打开也不恢复旧意图。
// Talk 路径独立，本用例不借助关闭整个观看掩盖采集取消问题。
// TestGlobalOffCancelsPendingCapture 先等真实准备进入阻塞。
// 全局关闭不得等待旧开启自然成功。
// 关闭后许可与采集意图都必须为 false。
// 再次全局开启只恢复 idle。
// 旧请求不能得到迟到 COMPLETED。
// 独立上下文约束关闭等待。
// 整个观看没有被提前结束。
func TestGlobalOffCancelsPendingCapture(t *testing.T) {
	h := newHarness(t, true)
	h.receive("on", "audio.mic.set", 1, true, "")
	select {
	case <-h.executor.started:
	case <-time.After(time.Second):
		t.Fatal("preparation missing")
	}
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	if err := h.c.SetMicrophoneEnabled(ctx, false); err != nil {
		t.Fatal(err)
	}
	if s := h.c.State(); s.MicrophoneEnabled || s.ListenEnabled || s.MicState != "disabled" {
		t.Fatal(s)
	}
	if err := h.c.SetMicrophoneEnabled(ctx, true); err != nil {
		t.Fatal(err)
	}
	if s := h.c.State(); !s.MicrophoneEnabled || s.ListenEnabled || s.MicState != "idle" {
		t.Fatal(s)
	}
	if h.ackCode("on") == "COMPLETED" {
		t.Fatal("canceled capture resumed")
	}
}
