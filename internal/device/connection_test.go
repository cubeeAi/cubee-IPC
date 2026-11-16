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

func TestMQTTProbeDoesNotPublishInventory(t *testing.T) {
	client := &fakeClient{inbox: make(chan mqtt.Message, 4), failures: make(chan error, 1)}
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	cfg, err := probeConfig(ctx, client, "device")
	if err != nil || cfg.TelemetryIntervalSec != 120 {
		t.Fatalf("probe response: %v %v", cfg, err)
	}
	if len(client.sent) != 1 || client.sent[0].Topic != "cubee/device/req" {
		t.Fatal("diagnostic published inventory or unexpected messages")
	}
}

type silentClient struct{ fakeClient }

func (c *silentClient) Publish(_ context.Context, m mqtt.Message) error {
	c.sent = append(c.sent, m)
	return nil
}
func TestMQTTProbeCancellation(t *testing.T) {
	client := &silentClient{fakeClient: fakeClient{inbox: make(chan mqtt.Message), failures: make(chan error)}}
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Millisecond)
	defer cancel()
	_, err := probeConfig(ctx, client, "device")
	if !errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("probe did not stop: %v", err)
	}
	if len(client.sent) != 1 {
		t.Fatal("unexpected diagnostic retry")
	}
}

func TestProbeObservationNoTelemetryAndCancellation(t *testing.T) {
	client := &silentClient{fakeClient: fakeClient{inbox: make(chan mqtt.Message, 4), failures: make(chan error, 1)}}
	c := newController()
	cfg := cubee.Configuration{DeviceID: "device", ProductKey: "RNHLKVOHWCHQ", SchemaVersion: 1, TelemetryIntervalSec: 60}
	observed, err := c.observeProbe(context.Background(), client, cfg, 5*time.Millisecond)
	if err != nil || observed != cfg || len(client.sent) != 0 {
		t.Fatalf("observation changed state or published: %v %v", observed, err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	_, err = c.observeProbe(ctx, client, cfg, time.Minute)
	if !errors.Is(err, context.Canceled) {
		t.Fatalf("observation did not cancel: %v", err)
	}
}

func TestProbeObservationRejectsCommandsAndStopsOnFailure(t *testing.T) {
	client := &fakeClient{inbox: make(chan mqtt.Message, 4), failures: make(chan error, 1)}
	client.inbox <- mqtt.Message{Topic: cubee.DeviceTopics("device").Command, QoS: 1, Payload: []byte(`{"schemaVersion":1,"reqId":"observe-test","type":"startLive","ts":1794800000,"payload":{}}`)}
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	_, err := newController().observeProbe(ctx, client, cubee.Configuration{}, time.Minute)
	if err == nil || len(client.sent) != 1 || client.sent[0].Topic != cubee.DeviceTopics("device").CommandAck {
		t.Fatalf("observation ignored failure or published unexpected messages: %v", err)
	}
	var ack cubee.CommandAck
	if err := json.Unmarshal(client.sent[0].Payload, &ack); err != nil || ack.OK || ack.Code != "UNSUPPORTED" {
		t.Fatalf("observation claimed hardware success: %v", err)
	}
}

func TestProbeHoldBudget(t *testing.T) {
	for _, hold := range []time.Duration{-1, MaxProbeHold + 1} {
		if _, err := ProbeFor(context.Background(), config.Config{}, hold); err == nil {
			t.Fatal("invalid hold accepted")
		}
	}
}
