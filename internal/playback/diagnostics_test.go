// 诊断回归验证请求关联和敏感字段边界，不依赖真实平台或媒体。
// 测试使用独立 slog 捕获器，不修改进程全局 Logger，便于竞态回归。
package playback

import (
	"bytes"
	"context"
	"log/slog"
	"strings"
	"testing"
	"time"
)

// TestControlDiagnosticsCorrelateWithoutPayload 验证收包、回执入队和发送均可关联。
// 额外字段故意携带秘密标记，诊断不能为方便排查而打印原始正文。
// state.get 不读取媒体，测试的 Open 若被调用即说明诊断改动引入了副作用。
// 发送成功与发送失败分别记录，不能把已入队解释成客户端已收到。
// 结果类型和序号来自编码快照，不从发送者并发读取状态机。
// 丢弃日志只输出固定原因和长度，非法 JSON 也不能泄露其内容。
// 所有操作在本用例串行执行，不需要修改已有 harness 的生命周期。
// 日志文字只匹配稳定关键字段，不依赖墙钟时间和字段排列。
// 捕获器为单用例独占，错误日志不会写到其他测试的全局输出。
// 成功消息的阶段与失败消息的阶段分别检查，避免重复一句空日志过关。
// 缺少任一关联字段都会降低现场可排查性，因此逐项断言。
// 秘密标记只进入请求未知字段，正常协议控制元数据仍允许记录。
func TestControlDiagnosticsCorrelateWithoutPayload(t *testing.T) {
	var captured bytes.Buffer
	logger := slog.New(slog.NewTextHandler(&captured, nil))
	source := &sourceFactory{base: time.Now().UTC().Truncate(time.Second)}
	transport := &memoryTransport{packets: make(chan []byte, 16)}
	control, err := New(Options{DeviceID: "fixture", SessionID: "ps-test", ViewerIdentity: "viewer:123:ps-test", StorageID: "sd0", ActiveUntil: time.Now().Add(time.Minute), Open: source.open, Transport: transport, Logger: logger})
	if err != nil {
		t.Fatal(err)
	}
	raw := makeRequest(t, "diagnostic-1", "playback.state.get", 1, map[string]any{"debugToken": "do-not-log-this-secret"})
	control.handle(raw)
	var packet output
	select {
	case packet = <-control.out:
	default:
		t.Fatal("state query produced no ACK")
	}
	control.traceOutput(packet.body, packet.reliable, nil)
	control.traceOutput(packet.body, packet.reliable, context.DeadlineExceeded)
	control.handle([]byte("do-not-log-malformed-secret"))
	log := captured.String()
	for _, want := range []string{"playback control received", "req_id=diagnostic-1", "playback control ACK", "code=COMPLETED", "playback data sent", "playback data send failed", "reason=deadline", "reason=malformed_json"} {
		if !strings.Contains(log, want) {
			t.Fatalf("missing diagnostic %q", want)
		}
	}
	// 未知字段、坏包和媒体访问计数共同验证，不能只比较正常示例的日志。
	if strings.Contains(log, "do-not-log") || source.opens.Load() != 0 {
		t.Fatal("diagnostics leaked payload or opened media")
	}
}

// TestProgressSuccessDoesNotFloodLogs 验证正常进度不刷日志，但发送失败仍可定位。
// 进度包由正式编码器生成，不把任意 JSON 当成设备输出。
// 使用独立日志器，避免与其他并行测试共享字节缓冲。
// 正常进度没有故障信息，跳过它不会影响真实传输。
// 失败时仍包含当前输出类型和固定原因，不隐藏网络问题。
// 成功路径要求完全没有输出，保证长时间播放不会逐秒堆积诊断。
// 失败路径要求仍有固定原因，节流不能隐藏真正的发送中断。
// body 只包含合成时间文本，不使用用户录像或真实房间身份。
// 测试不改变媒体传输，只验证诊断本身的可观察副作用。
func TestProgressSuccessDoesNotFloodLogs(t *testing.T) {
	var captured bytes.Buffer
	control := &Controller{options: Options{SessionID: "diagnostic-progress", Logger: slog.New(slog.NewTextHandler(&captured, nil))}}
	body := control.message("playback.progress", "", map[string]any{"generation": 1, "positionAt": "2026-11-17T19:00:00.000Z"})
	control.traceOutput(body, false, nil)
	if captured.Len() != 0 {
		t.Fatal("normal progress flooded control logs")
	}
	control.traceOutput(body, false, context.Canceled)
	if !strings.Contains(captured.String(), "reason=canceled") {
		t.Fatal("progress send failure was hidden")
	}
}
