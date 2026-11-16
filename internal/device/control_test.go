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

type fakeClient struct {
	inbox    chan mqtt.Message
	failures chan error
	sent     []mqtt.Message
	fail     error
}

func (f *fakeClient) Connect(context.Context) error { return nil }
func (f *fakeClient) Close() error                  { return nil }
func (f *fakeClient) Messages() <-chan mqtt.Message { return f.inbox }
func (f *fakeClient) Errors() <-chan error          { return f.failures }
func (f *fakeClient) Publish(_ context.Context, m mqtt.Message) error {
	f.sent = append(f.sent, mqtt.Message{Topic: m.Topic, Payload: append([]byte(nil), m.Payload...), QoS: m.QoS})
	if f.fail != nil {
		return f.fail
	}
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
func newController() *controller {
	return &controller{id: "device", topics: cubee.DeviceTopics("device"), interval: 60 * time.Second, ackCache: make(map[string][]byte)}
}
func TestGetConfigSessionAndUnsupportedCommand(t *testing.T) {
	c := newController()
	f := &fakeClient{inbox: make(chan mqtt.Message, 4), failures: make(chan error, 1)}
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	if err := c.session(ctx, f); err == nil {
		t.Fatal("expected fixture termination")
	}
	if c.interval != 120*time.Second || c.request != nil {
		t.Fatal("getConfig not applied")
	}
	var result cubee.CommandAck
	for _, m := range f.sent {
		if m.Topic == c.topics.CommandAck {
			if err := json.Unmarshal(m.Payload, &result); err != nil {
				t.Fatal(err)
			}
		}
	}
	if result.OK || result.Code != "UNSUPPORTED" || result.RequestID != "unsupported-command" {
		t.Fatal("formatStorage was not explicitly rejected")
	}
}
func TestRequestRetryKeepsBytes(t *testing.T) {
	c := newController()
	if err := c.newConfigRequest(); err != nil {
		t.Fatal(err)
	}
	f := &fakeClient{fail: errors.New("fixture disconnected")}
	for i := 0; i < 3; i++ {
		c.sendConfig(context.Background(), f)
	}
	if c.request.attempts != 3 || string(f.sent[0].Payload) != string(f.sent[1].Payload) || string(f.sent[0].Payload) != string(f.sent[2].Payload) {
		t.Fatal("retry changed business identity or content")
	}
}
func TestAckDedupAndReliableQueueBound(t *testing.T) {
	c := newController()
	f := &fakeClient{fail: errors.New("fixture disconnected")}
	e, err := cubee.DecodeEnvelope([]byte(`{"schemaVersion":1,"reqId":"duplicate","type":"startLive","ts":1794614400,"payload":{"sessionId":"fictional"}}`))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < maxReports; i++ {
		c.unsupported(context.Background(), f, e)
	}
	if len(c.pending) != maxReports || string(c.pending[0].Payload) != string(c.pending[1].Payload) {
		t.Fatal("ack bytes or pending bound incorrect")
	}
	if err := c.unsupported(context.Background(), f, e); err == nil || len(c.pending) != maxReports {
		t.Fatal("reliable queue overflow accepted")
	}
	if c.pendingBytes > maxReportBytes {
		t.Fatal("byte budget exceeded")
	}
	c.pending[0].queuedAt = time.Now().Add(-maxReportAge - time.Second)
	sent := len(f.sent)
	if err := c.session(context.Background(), f); !errors.Is(err, errReportExpired) || len(f.sent) != sent || len(c.pending) != maxReports {
		t.Fatal("expired reliable reports were sent or overwritten")
	}
}
func TestScheduleRanges(t *testing.T) {
	expected := []time.Duration{2, 4, 8, 16, 32, 64, 120, 120}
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
	for i := 0; i < 20; i++ {
		delay, err := randomDelay(48*time.Second, 72*time.Second)
		if err != nil || delay < 48*time.Second || delay > 72*time.Second {
			t.Fatal("telemetry jitter out of range")
		}
	}
}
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
	report, err := inv.telemetry(BootInformation{ID: "11111111-1111-4111-8111-111111111111", Reason: BootReasonUnknown}, time.Unix(1794614400, 0))
	if err != nil {
		t.Fatal(err)
	}
	var m map[string]json.RawMessage
	if err := json.Unmarshal(report, &m); err != nil {
		t.Fatal(err)
	}
	if len(m) != 3 || m["cameraEnabled"] != nil || m["battery"] != nil || m["rssi"] != nil {
		t.Fatal("fabricated properties")
	}
	if _, err := loadInventory(""); err == nil {
		t.Fatal("missing installation facts accepted")
	}
	if err := os.WriteFile(path, []byte(`{"hardware":{"model":""},"modules":[]}`), 0600); err != nil {
		t.Fatal(err)
	}
	if _, err := loadInventory(path); err == nil {
		t.Fatal("blank example accepted")
	}
	for _, v := range []string{"v1.0.0", "1.0", "01.0.0", "1.0.0-01", "1.0.0+"} {
		if semver(v) {
			t.Fatalf("accepted invalid installed version: %s", v)
		}
	}
}
