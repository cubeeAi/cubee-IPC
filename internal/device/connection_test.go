// 本文件使用本机测试输入验证协议与生命周期边界。
// 测试替身不代表真实硬件或平台已经通过验收。
package device

import (
	"context"
	"encoding/json"
	"errors"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
)

// TestMQTTProbeDoesNotPublishInventory 验证诊断只请求配置。
// 使用内存客户端返回有效平台响应。
// 必须正确读取周期且只发布 req。
// 不把诊断当作版本或硬件上报。
func TestMQTTProbeDoesNotPublishInventory(t *testing.T) {
	client := &fakeClient{inbox: make(chan mqtt.Message, 4), failures: make(chan error, 1)}
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	cfg, err := probeConfig(ctx, client, "device")
	if err != nil || cfg.TelemetryIntervalSec != 120 {
		t.Fatalf("probe response: %v %v", cfg, err)
	}
	// 校验实际出站列表，而非只检查返回值。
	// 防止诊断误触发版本上报。
	if len(client.sent) != 1 || client.sent[0].Topic != "cubee/device/req" {
		t.Fatal("diagnostic published inventory or unexpected messages")
	}
}

// silentClient 覆盖发送行为，保持平台沉默。
// 用于诊断超时与观察窗口测试。
type silentClient struct{ fakeClient }

// Publish 只记录输出，不自动生成响应。
// 用于模拟静默平台及有界取消。
// 继承其余测试接口，但覆盖发送行为。
func (c *silentClient) Publish(_ context.Context, m mqtt.Message) error {
	c.sent = append(c.sent, m)
	return nil
}

// TestMQTTProbeCancellation 验证静默平台可取消。
// 超时远早于第一次重试窗口。
// 必须返回 DeadlineExceeded。
// 等待期间只允许一次发送。
func TestMQTTProbeCancellation(t *testing.T) {
	client := &silentClient{fakeClient: fakeClient{inbox: make(chan mqtt.Message), failures: make(chan error)}}
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Millisecond)
	defer cancel()
	_, err := probeConfig(ctx, client, "device")
	// 静默平台不应导致永久等待。
	// 断言具体取消原因，而非任意失败。
	if !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("probe did not stop: %v", err)
	}
	// 极短超时不足以进入五秒重试窗口。
	// 不能在取消后继续重发。
	if len(client.sent) != 1 {
		t.Fatal("unexpected diagnostic retry")
	}
}

// TestProbeObservationNoTelemetryAndCancellation 验证观察窗口。
// 短窗口结束返回原配置。
// 窗口中不主动发布遥测。
// 已取消上下文必须立即结束。
func TestProbeObservationNoTelemetryAndCancellation(t *testing.T) {
	client := &silentClient{fakeClient: fakeClient{inbox: make(chan mqtt.Message, 4), failures: make(chan error, 1)}}
	c := newController()
	cfg := cubee.Configuration{DeviceID: "device", ProductKey: "RNHLKVOHWCHQ", SchemaVersion: 1, TelemetryIntervalSec: 60}
	observed, err := c.observeProbe(context.Background(), client, cfg, 5*time.Millisecond)
	if err != nil || observed != cfg || len(client.sent) != 0 {
		t.Fatalf("observation changed state or published: %v %v", observed, err)
	}
	// 短窗口成功之后单独验证已取消路径。
	// 取消不能等到一分钟观察结束。
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	_, err = c.observeProbe(ctx, client, cfg, time.Minute)
	if !errors.Is(err, context.Canceled) {
		t.Fatalf("observation did not cancel: %v", err)
	}
}

// TestProbeObservationRejectsCommandsAndStopsOnFailure 验证观察期命令。
// 输入直播命令也不能启动媒体。
// 只允许一条 UNSUPPORTED 业务确认。
// 替身随后发出的连接错误须向上返回。
func TestProbeObservationRejectsCommandsAndStopsOnFailure(t *testing.T) {
	client := &fakeClient{inbox: make(chan mqtt.Message, 4), failures: make(chan error, 1)}
	client.inbox <- mqtt.Message{Topic: cubee.DeviceTopics("device").Command, QoS: 1, Payload: []byte(`{"schemaVersion":1,"reqId":"observe-test","type":"startLive","ts":1794800000,"payload":{}}`)}
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	_, err := newController().observeProbe(ctx, client, cubee.Configuration{}, time.Minute)
	if err == nil || len(client.sent) != 1 || client.sent[0].Topic != cubee.DeviceTopics("device").CommandAck {
		t.Fatalf("observation ignored failure or published unexpected messages: %v", err)
	}
	// 检查拒绝确认的业务内容。
	// 不能只凭产生一条消息就声称拒绝正确。
	var ack cubee.CommandAck
	if err := json.Unmarshal(client.sent[0].Payload, &ack); err != nil || ack.OK || ack.Code != "UNSUPPORTED" {
		t.Fatalf("observation claimed hardware success: %v", err)
	}
}

// TestProbeHoldBudget 验证观察时长入口限制。
// 负数和超过十分钟均在连接前拒绝。
// 空配置不能掩盖时长参数非法。
func TestProbeHoldBudget(t *testing.T) {
	// 负时长与超长时长分别覆盖。
	// 无效时长必须在读取凭据之前拒绝。
	for _, hold := range []time.Duration{-1, MaxProbeHold + 1} {
		if _, err := ProbeFor(context.Background(), config.Config{}, hold); err == nil {
			t.Fatal("invalid hold accepted")
		}
	}
}
