// 本文件使用本机测试输入验证协议与生命周期边界。
// 测试替身不代表真实硬件或平台已经通过验收。
package device

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
)

// fakeClient 是可注入响应、命令和发布故障的内存传输。
// sent 保存独立副本，便于检查重试字节与确认顺序。
type fakeClient struct {
	inbox    chan mqtt.Message
	failures chan error
	sent     []mqtt.Message
	fail     error
}

// Connect 为内存替身提供空连接实现。
// 不建立真实 MQTT 连接。
func (f *fakeClient) Connect(context.Context) error { return nil }

// Close 为内存替身提供幂等空关闭。
// 没有外部资源需要释放。
func (f *fakeClient) Close() error { return nil }

// Messages 返回可由测试预装消息的收件箱。
// 调用者仍通过上下文结束等待。
func (f *fakeClient) Messages() <-chan mqtt.Message { return f.inbox }

// Errors 返回测试控制的故障通道。
// 用于确定性结束主循环。
func (f *fakeClient) Errors() <-chan error { return f.failures }

// Publish 复制并记录每次发送。
// 可注入发布错误，模拟断网。
// getConfig 请求自动产生匹配响应与测试命令。
// 命令确认完成后发出测试结束信号。
func (f *fakeClient) Publish(_ context.Context, m mqtt.Message) error {
	f.sent = append(f.sent, mqtt.Message{Topic: m.Topic, Payload: append([]byte(nil), m.Payload...), QoS: m.QoS})
	// 错误注入先于自动回应。
	// 断网测试不会误收到成功配置。
	if f.fail != nil {
		return f.fail
	}
	// 响应沿用线上报文中的 reqId。
	// 测试实际关联，不写死客户端随机身份。
	if m.Topic == cubee.DeviceTopics("device").Request {
		var request map[string]json.RawMessage
		json.Unmarshal(m.Payload, &request)
		var id string
		json.Unmarshal(request["reqId"], &id)
		response := map[string]any{"schemaVersion": 1, "reqId": id, "type": "getConfig", "ok": true, "code": "DONE", "ts": "1794614400",
			"payload": map[string]any{"schemaVersion": 1, "deviceId": "device", "productKey": "RNHLKVOHWCHQ", "model": "fixture", "telemetryIntervalSec": 120}}
		data, _ := json.Marshal(response)
		f.inbox <- mqtt.Message{Topic: cubee.DeviceTopics("device").Response, Payload: data, QoS: 1}
		command := []byte(`{"schemaVersion":1,"reqId":"unsupported-command","type":"formatStorage","ts":1794614400,"payload":{"storageId":"fictional"}}`)
		f.inbox <- mqtt.Message{Topic: cubee.DeviceTopics("device").Command, Payload: command, QoS: 1}
	} else if m.Topic == cubee.DeviceTopics("device").CommandAck {
		f.failures <- errors.New("fixture complete")
	}
	return nil
}

// newController 创建无硬件的独立控制器。
// 设备身份、默认周期与确认缓存固定。
// 不加载外部配置或真实设备状态。
func newController() *controller {
	return &controller{id: "device", topics: cubee.DeviceTopics("device"), interval: 60 * time.Second, ackCache: make(map[string][]byte)}
}

// TestGetConfigSessionAndUnsupportedCommand 验证主循环分派。
// 有效 getConfig 将周期更新为 120 秒。
// formatStorage 必须明确拒绝。
// 替身故障只用于退出测试，不代表期望业务失败。
// 全程不执行真实格式化。
func TestGetConfigSessionAndUnsupportedCommand(t *testing.T) {
	c := newController()
	f := &fakeClient{inbox: make(chan mqtt.Message, 4), failures: make(chan error, 1)}
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	if err := c.session(ctx, f); err == nil {
		t.Fatal("expected fixture termination")
	}
	// 周期应用和请求结束必须一起发生。
	// 否则迟到响应可能再次影响控制状态。
	if c.interval != 120*time.Second || c.request != nil {
		t.Fatal("getConfig not applied")
	}
	// 解析实际业务确认。
	// 传输层发送成功不等于命令执行成功。
	var result cubee.CommandAck
	for _, m := range f.sent {
		if m.Topic == c.topics.CommandAck {
			if err := json.Unmarshal(m.Payload, &result); err != nil {
				t.Fatal(err)
			}
		}
	}
	// 不支持的格式化不能返回成功。
	// 确认仍须关联原命令，避免平台错误结单。
	if result.OK || result.Code != "UNSUPPORTED" || result.RequestID != "unsupported-command" {
		t.Fatal("formatStorage was not explicitly rejected")
	}
}

// TestRequestRetryKeepsBytes 验证重试身份。
// 先构造一次请求，再模拟三次失败发送。
// 每次 payload 必须逐字相同。
// 发送次数照实增长。
func TestRequestRetryKeepsBytes(t *testing.T) {
	c := newController()
	if err := c.newConfigRequest(); err != nil {
		t.Fatal(err)
	}
	f := &fakeClient{fail: errors.New("fixture disconnected")}
	// 在失败传输中重复发送同一请求。
	// 不依赖真实网络超时制造重试。
	for i := 0; i < 3; i++ {
		c.sendConfig(context.Background(), f)
	}
	// 逐字比较包含 reqId 与时间的整个载荷。
	// 字段级相等不能发现多余变化。
	if c.request.attempts != 3 || string(f.sent[0].Payload) != string(f.sent[1].Payload) || string(f.sent[0].Payload) != string(f.sent[2].Payload) {
		t.Fatal("retry changed business identity or content")
	}
}

// TestAckDedupAndReliableQueueBound 验证离线可靠性预算。
// 重复请求复用同一确认字节。
// 达到条数上限后不得继续追加。
// 字节和保存时间也必须受限。
// 过期报告不发送、不覆盖，控制明确失败。
func TestAckDedupAndReliableQueueBound(t *testing.T) {
	c := newController()
	f := &fakeClient{fail: errors.New("fixture disconnected")}
	e, err := cubee.DecodeEnvelope([]byte(`{"schemaVersion":1,"reqId":"duplicate","type":"startLive","ts":1794614400,"payload":{"sessionId":"fictional"}}`))
	if err != nil {
		t.Fatal(err)
	}
	// 连续失败把有界队列填满。
	// 每次都使用同一个请求身份。
	for i := 0; i < maxReports; i++ {
		c.unsupported(context.Background(), f, e)
	}
	if len(c.pending) != maxReports || string(c.pending[0].Payload) != string(c.pending[1].Payload) {
		t.Fatal("ack bytes or pending bound incorrect")
	}
	// 再发送一条必须拒绝追加。
	// 旧确认不得被挤出。
	if err := c.unsupported(context.Background(), f, e); err == nil || len(c.pending) != maxReports {
		t.Fatal("reliable queue overflow accepted")
	}
	if c.pendingBytes > maxReportBytes {
		t.Fatal("byte budget exceeded")
	}
	// 直接调整最老入队时间触发过期。
	// 无需实际等待一天。
	c.pending[0].queuedAt = time.Now().Add(-maxReportAge - time.Second)
	sent := len(f.sent)
	// 过期在任何补发之前检测。
	// 队列和已发送数量都应保持原样。
	if err := c.session(context.Background(), f); !errors.Is(err, errReportExpired) || len(f.sent) != sent || len(c.pending) != maxReports {
		t.Fatal("expired reliable reports were sent or overwritten")
	}
}

// TestScheduleRanges 验证重连与上报时间窗口。
// 指数退避最高为 120 秒。
// 随机值只检查允许范围，不假定固定结果。
// 遥测抖动保持默认周期的 80% 到 120%。
func TestScheduleRanges(t *testing.T) {
	expected := []time.Duration{2, 4, 8, 16, 32, 64, 120, 120}
	// 确定性检查指数增长和上限。
	// 随机抖动另行检查区间。
	for i, seconds := range expected {
		window := backoff(i)
		if window != seconds*time.Second {
			t.Fatal("wrong reconnect window")
		}
		delay, err := randomDelay(window/2, window)
		if err != nil || delay < window/2 || delay > window {
			t.Fatal("reconnect outside jitter window")
		}
	}
	// 重复采样只检验范围。
	// 不因随机序列恰好重复而失败。
	for i := 0; i < 20; i++ {
		delay, err := randomDelay(48*time.Second, 72*time.Second)
		if err != nil || delay < 48*time.Second || delay > 72*time.Second {
			t.Fatal("telemetry jitter out of range")
		}
	}
}

// TestInventoryAndActualReport 验证真实版本报告边界。
// 只从临时安装文件构造清单。
// 报告只包含已有元数据与启动证据。
// 缺失清单、空硬件和非法版本必须失败。
// 不能补造电量、信号或摄像头状态。
func TestInventoryAndActualReport(t *testing.T) {
	path := filepath.Join(t.TempDir(), "inventory.json")
	data := []byte(`{"hardware":{"model":"fixture-hardware"},"modules":[{"moduleCode":"MAIN","artifactType":"FIRMWARE","version":"1.2.3"}]}`)
	if err := os.WriteFile(path, data, 0600); err != nil {
		t.Fatal(err)
	}
	inv, err := loadInventory(path)
	if err != nil {
		t.Fatal(err)
	}
	// 传入明确启动证据与报告时间。
	// 不读取主机真实硬件来填充测试。
	report, err := inv.telemetry(BootInformation{ID: "11111111-1111-4111-8111-111111111111", Reason: BootReasonUnknown}, time.Unix(1794614400, 0))
	if err != nil {
		t.Fatal(err)
	}
	var m map[string]json.RawMessage
	if err := json.Unmarshal(report, &m); err != nil {
		t.Fatal(err)
	}
	// 精确检查外层字段集合。
	// 未知硬件属性出现即代表伪报。
	if len(m) != 3 || m["cameraEnabled"] != nil || m["battery"] != nil || m["rssi"] != nil {
		t.Fatal("fabricated properties")
	}
	// 缺失安装事实必须阻止正式报告。
	// 不能套用仓库样例作为实际状态。
	if _, err := loadInventory(""); err == nil {
		t.Fatal("missing installation facts accepted")
	}
	if err := os.WriteFile(path, []byte(`{"hardware":{"model":""},"modules":[]}`), 0600); err != nil {
		t.Fatal(err)
	}
	if _, err := loadInventory(path); err == nil {
		t.Fatal("blank example accepted")
	}
	// 分别覆盖前缀、段数、前导零和非法后缀。
	// 版本验证不能只按点号数判断。
	for _, v := range []string{"v1.0.0", "1.0", "01.0.0", "1.0.0-01", "1.0.0+"} {
		if semver(v) {
			t.Fatalf("accepted invalid installed version: %s", v)
		}
	}
}
