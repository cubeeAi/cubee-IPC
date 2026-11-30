// 验收用例通过与设备相同的 MQTT 编码路径观察回执及事件。
// 本地文件模拟卡外持久状态，真实目录删除由 recording 包用例覆盖。
// 假客户端故意在反馈 PUBACK 前断开，验证原包保留。
// 后台工作者和网络发送者使用不同上下文，可单独退出并模拟重连。
// 批量目标与测试卡卷号全是固定虚构值，不接触在线设备。
package device

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"iter"
	"path/filepath"
	"strconv"
	"sync/atomic"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
)

// deleteWire 注入网络确认和断开，不连接实际平台或触碰摄像头。
type deleteWire struct {
	liveCaptureClient                          // 保留默认的非联网实现，测试只覆盖主动发布。
	publish           func(mqtt.Message) error // 回调决定每个包的传输结果。
}

// Publish 将真实编码 MQTT 报文交给用例，回调返回值模拟实际 PUBACK 或掉线。
// 嵌入的基础假客户端提供其余接口，不建立连接或自动生成额外回执。
func (c *deleteWire) Publish(_ context.Context, m mqtt.Message) error {
	return c.publish(m)
}

// deletionCommand 为测试生成并编码固定卷的清单，保持命令契约与生产入口一致。
// 数量由用例指定，用真实 JSON 序列化防止测试绕开命令结构。
// 创建的触发时间遵循业务日志正常接单的秒级要求。
func deletionCommand(t *testing.T, req string, count int) cubee.Envelope {
	t.Helper()
	p := recordingDeletionPayload{StorageID: "sd0", VolumeID: "01AB32CD"} // 使用有效卷号和真实槽名进入业务分派。
	for i := range count {                                                // 生成互异 ID 覆盖清单上限。
		p.RecordingIDs = append(p.RecordingIDs, "rec-"+strconv.Itoa(i+1)) // 使用固定顺序便于核对重启后的进度范围。
	}
	data, err := json.Marshal(p) // 以线上 payload 形态构造输入。
	if err != nil {
		t.Fatal(err)
	}
	return liveCommand(req, "deleteRecording", string(data)) // 复用已有受支持命令测试入口。
}

// TestRecordingDeletionMQTTReplay 验证批量早 DONE、逐项部分失败与重启保留原包。
// 第一次连接在收到首个进度时断开，再通过卡外日志恢复剩余发送。
func TestRecordingDeletionMQTTReplay(t *testing.T) {
	path := filepath.Join(t.TempDir(), "control.deletions") // 重启前后指向同一个可独立读取的持久文件。
	d, err := loadDeletionService(path)
	if err != nil {
		t.Fatal(err)
	}
	// 计数器分别跟踪物理处理和网络阶段，跨 goroutine 读取使用原子操作。
	// 检测目标执行过早时直接报告测试失败，避免把调度时序当作平台 ACK。
	var executions atomic.Int32
	var ackStage atomic.Int32                       // 0 代表未回执，2 代表两阶段都收到。
	d.preflight = func(string) string { return "" } // 要求卷检查成功才进入早 DONE。
	// 使用真实迭代消费边界，可在收到 false 后立即停止模拟 I/O。
	// 只注入第二个 ID 失败，其它任意目标仍照原清单继续。
	d.execute = func(_ context.Context, _ string, ids []string) iter.Seq[string] {
		return func(yield func(string) bool) {
			if ackStage.Load() != 2 { // 批量实际 I/O 必须晚于两个 ACK 成功。
				t.Error("batch touched media before DONE PUBACK")
			}
			for _, id := range ids {
				executions.Add(1) // 实际迭代一次才允许统计已执行目标。
				code := ""
				if id == "rec-2" { // 已知失败不会被第一个成功的同包结果覆盖。
					code = "IO_ERROR"
				}
				if !yield(code) { // 退出时保留之前已经发送的前缀。
					return
				}
			}
		}
	}
	root, stopRoot := context.WithCancel(t.Context())
	defer stopRoot() // 测试失败时也释放后台工作者。
	// 后台生命周期对应设备进程。MQTT 连接稍后由 sendPending 单独启动。
	go d.run(root)
	command := deletionCommand(t, "delete-batch", 128)              // 使用平台允许的最大清单。
	topics := cubee.DeviceTopics("unit")                            // 测试围绕正式 Topic 格式工作。
	if code, err := d.register(command); code != "" || err != nil { // 首次接单应由日志异步发布成功 ACK。
		t.Fatal(code, err)
	}
	// 保留首次尝试的实际完整字节，恢复后同时比较消息身份、时间与内容。
	// 人为制造的错误被直接传回发送循环，调用返回表示该连接已经离开。
	var firstProgress []byte
	disconnected := errors.New("connection lost before PUBACK") // 传输失败证据独立于实际文件结果。
	network, stopNetwork := context.WithTimeout(t.Context(), 3*time.Second)
	defer stopNetwork()
	// 回执和进度使用相同 client 接口，测试按真实 Topic 分类。
	// 数据库接单时间和服务端结算行为不由模拟客户端推断。
	wire := &deleteWire{publish: func(m mqtt.Message) error {
		if m.QoS != 1 { // 真实进度和命令确认都要求 MQTT 可靠等级。
			t.Fatal("deletion used unreliable QoS")
		}
		if m.Topic == topics.Event { // 首个进度到达时模拟突然离线。
			firstProgress = bytes.Clone(m.Payload) // 为字节级重放保存独立快照。
			return disconnected
		}
		var ack cubee.CommandAck
		if err := json.Unmarshal(m.Payload, &ack); err != nil || ack.RequestID != command.RequestID || !ack.OK { // 顺序校验实际发出的业务信封。
			t.Fatalf("wrong acknowledgement: %s", m.Payload)
		}
		want := []string{"ACCEPTED", "DONE"}[ackStage.Load()]
		if ack.Code != want {
			t.Fatalf("acknowledgement = %s, want %s", ack.Code, want)
		}
		ackStage.Add(1) // 回调随后成功返回，模拟这条 ACK 的 PUBACK。
		return nil
	}}
	if err := d.sendPending(network, wire, topics); !errors.Is(err, disconnected) { // 让发送循环走日常的连接关闭路径。
		t.Fatal("simulated disconnect did not occur", err)
	}
	// 等待离线执行持久到终态后模拟进程重启，磁盘日志应保留所有未确认包。
	// 只等待有界时间，避免日志提交故障将测试挂死。
	// 每次受锁读进度，后台文件同步与测试判断不会形成数据竞争。
	deadline := time.Now().Add(3 * time.Second)
	for {
		d.mu.Lock()                                                         // 只在读取状态游标时持锁。
		done := d.journal.find(command.RequestID).Deletion.Processed == 128 // 离线完成证据来自持久结果一侧。
		d.mu.Unlock()
		if done {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("offline batch did not reach durable terminal state")
		}
		time.Sleep(time.Millisecond)
	}
	// 在重建日志与任务对象前等待原工作者退出，保证测试读取的是稳定磁盘状态。
	stopRoot()
	<-d.done                           // 两个后台任务均退出才读取磁盘。
	d, err = loadDeletionService(path) // 不复用首次进程中缓存的 RawMessage。
	if err != nil {
		t.Fatal("reload deletion journal", err)
	}
	network, stopReplay := context.WithTimeout(t.Context(), 3*time.Second)
	defer stopReplay()
	// 三套计数分别校验目标总量、部分错误与分包上限。
	// 只依赖报文实际内容，不使用日志内存状态代替接收结果。
	processed, failures, packets := 0, 0, 0
	wire.publish = func(m mqtt.Message) error { // 重连后的接收顺序独立记录。
		if packets == 0 && !bytes.Equal(firstProgress, m.Payload) { // 验证丢失 PUBACK 的第一个包完整重放。
			t.Fatal("reconnect changed original message bytes")
		}
		var progress deletionEvent
		if err := json.Unmarshal(m.Payload, &progress); err != nil || m.Topic != topics.Event {
			t.Fatalf("unexpected replay: %s", m.Payload)
		}
		p := progress.Params // 用正式参数结构核对平台收到的字节。
		packets++
		processed += len(p.Deleted) + len(p.Failures) // 累计计数包含两个数组，不只计成功。
		failures += len(p.Failures)                   // 错误必须落到本次失败数组。
		if p.RequestID != command.RequestID || p.Processed != processed || p.Total != 128 || p.Deleted == nil || p.Failures == nil {
			t.Fatalf("invalid progress: %+v", p)
		}
		if p.Stage == "finished" { // 只有收到终态才结束连接。
			stopReplay()
		}
		return nil
	}
	if err := d.sendPending(network, wire, topics); !errors.Is(err, context.Canceled) {
		t.Fatal(err)
	}
	if processed != 128 || failures != 1 || executions.Load() != 128 || packets != 8 { // 所有目标仅执行一遍，重连只重放网络结果。
		t.Fatalf("processed=%d failures=%d executed=%d packets=%d", processed, failures, executions.Load(), packets)
	}
	if code, err := d.register(command); code != "" || err != nil {
		t.Fatal(code, err)
	}
	// 终态重投只排队原业务回执，清单已经从活动状态释放。
	cached := d.journal.find(command.RequestID)
	var ack cubee.CommandAck
	if err := json.Unmarshal(cached.Ack, &ack); err != nil || cached.Deletion != nil || ack.Code != "DONE" || !bytes.Equal(d.journal.Outbox[0], cached.Ack) {
		t.Fatal("repeat did not reuse the completed admission")
	}
}

// TestSingleRecordingDeletionAcknowledgesActualResult 用单段尾包验证执行后才回 DONE 且无事件。
func TestSingleRecordingDeletionAcknowledgesActualResult(t *testing.T) {
	d, err := loadDeletionService(filepath.Join(t.TempDir(), "control.deletions"))
	if err != nil {
		t.Fatal(err)
	}
	// 执行是否开始由唯一磁盘替身写入，网络发送者只读这一事实。
	// 单段没有进度发件箱，测试使用断言把误发的事件作为协议错误。
	var started atomic.Bool
	d.execute = func(_ context.Context, _ string, ids []string) iter.Seq[string] {
		return func(yield func(string) bool) {
			started.Store(true) // 只有进入真实执行替身才翻转标记。
			if len(ids) != 1 {  // 单段尾包必须保持自己的独立清单。
				t.Error("single deletion lost its scope")
			}
			yield("") // 模拟已实际删除或确认同卷已不存在。
		}
	}
	root, cancelRoot := context.WithCancel(t.Context())
	defer cancelRoot()
	go d.run(root)
	command := deletionCommand(t, "delete-tail", 1) // 分批场景的余一目标走单段语义。
	if code, err := d.register(command); code != "" || err != nil {
		t.Fatal(code, err)
	}
	network, stopNetwork := context.WithTimeout(t.Context(), 3*time.Second)
	defer stopNetwork()
	topics := cubee.DeviceTopics("unit")
	// phase 的顺序按测试客户端真实看到的调用积累。
	// 网络取消在最后一次成功 Publish 后发生，发送者仍需提交确认。
	var phases []string
	wire := &deleteWire{publish: func(m mqtt.Message) error {
		var ack cubee.CommandAck
		if err := json.Unmarshal(m.Payload, &ack); err != nil || m.Topic != topics.CommandAck || !ack.OK {
			return fmt.Errorf("unexpected single deletion message")
		}
		phases = append(phases, ack.Code)
		switch ack.Code {
		case "ACCEPTED": // 接单阶段还没有实际 I/O。
			if started.Load() {
				t.Fatal("single deletion ran before acceptance")
			}
		case "DONE": // 最终成功要以单段执行结果为准。
			if !started.Load() {
				t.Fatal("single deletion completed before running")
			}
			stopNetwork() // 结束此轮发送且允许 DONE 出队。
		}
		return nil
	}}
	if err := d.sendPending(network, wire, topics); !errors.Is(err, context.Canceled) || fmt.Sprint(phases) != "[ACCEPTED DONE]" {
		t.Fatalf("single deletion phases = %v: %v", phases, err)
	}
	cancelRoot()
	<-d.done
}
