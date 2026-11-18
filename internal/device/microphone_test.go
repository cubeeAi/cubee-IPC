// 全局麦克风许可测试只操作临时日志，不启用任何真实采集设备。
package device

import (
	"context"
	"testing"
	"time"
)

// TestMicrophonePropertyJournal 验证属性确认、重启恢复和摄像头许可互不混淆。
// 候选状态版本三必须保留原控制日志中的幂等结果。
// 新观看意图不应该被写成持久属性。
// 测试使用真实原子文件写入，不能只检查内存变量。
func TestMicrophonePropertyJournal(t *testing.T) {
	live := testLive(t)
	live.microphone.Store(true)
	client := &liveCaptureClient{}
	command := liveCommand("mic-off", "writeProperty", `{"identifier":"microphoneEnabled","value":false}`)
	// 接单沿用生产属性分派，而非直接调用保存函数。
	// ACCEPTED 必须先保存，后台才开始执行全局许可操作。
	if err := live.property(context.Background(), client, command); err != nil {
		t.Fatal(err)
	}
	// 后台只提交事件，持久状态由主循环统一修改。
	// 使用同一事件处理入口检验最终 ACK 的生成。
	select {
	case event := <-live.events:
		if event.kind != "microphone" {
			t.Fatal(event)
		}
		if err := live.handle(context.Background(), client, event); err != nil {
			t.Fatal(err)
		}
	case <-time.After(time.Second):
		t.Fatal("microphone property did not finish")
	}
	// 关闭麦克风不能顺带关闭摄像头。
	// 本例没有观看或硬件实例，许可收口应幂等完成。
	if live.microphone.Load() || !live.enabled {
		t.Fatal("global permissions were mixed")
	}
	recovered, err := loadLiveJournal(live.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	// 再次读取磁盘，排除仅内存更新造成的假通过。
	// 明确的 false 不能被缺字段默认值覆盖。
	if recovered.SchemaVersion != 3 || recovered.MicrophoneAllowed == nil || *recovered.MicrophoneAllowed {
		t.Fatal("global microphone permission not persisted")
	}
	// 最终记录必须已经结束等待，不能永久停留在 ACCEPTED。
	// 该结果也应在后续同 ID 请求中被重放。
	if len(recovered.Commands) != 1 || recovered.Commands[0].Pending {
		t.Fatal("final command result missing")
	}
}
