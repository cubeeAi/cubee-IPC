package playback

import (
	"context"
	"encoding/json"
	"errors"
	"testing"
	"time"
)

// TestPlaybackStartupReadiness 覆盖冷启动预读、授权房间就绪后的首条状态，以及等待时的资源回收。
func TestPlaybackStartupReadiness(t *testing.T) {
	for _, tc := range []struct {
		name                          string
		initial, cancelEarly, removed bool
	}{
		{name: "prewarm"},
		{name: "preselect", initial: true},
		{name: "missing_recording", initial: true, removed: true},
		{name: "leave_while_joining", initial: true, cancelEarly: true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			base := time.Now().UTC().Truncate(time.Second)
			firstRead := make(chan struct{})
			ready := make(chan struct{})
			f := &sourceFactory{base: base}
			f.removed.Store(tc.removed)
			m := &memoryTransport{packets: make(chan []byte, 16)}
			o := Options{DeviceID: "fixture", SessionID: "ps-test", ViewerIdentity: "viewer:123:ps-test",
				StorageID: "sd0", Ready: ready, ActiveUntil: base.Add(time.Minute), Transport: m,
				Open: func(ctx context.Context, id string, at, end time.Time) (Reader, error) {
					r, err := f.open(ctx, id, at, end)
					if err != nil {
						close(firstRead) // 已执行实际读取校验，但该逻辑录像已被移除。
						return nil, err
					}
					r.(*memoryReader).firstRead = firstRead
					return r, nil
				},
			}
			if tc.initial {
				o.Initial = InitialPlayback{RecordingID: "selected", PositionAt: stamp(base.Add(123 * time.Millisecond))}
			}
			c, err := New(o)
			if err != nil {
				t.Fatal(err)
			}
			ctx, cancel := context.WithCancel(context.Background())
			done := make(chan struct{})
			var runErr error
			go func() {
				defer close(done)
				runErr = c.Run(ctx)
			}()
			t.Cleanup(func() {
				cancel()
				select {
				case <-done:
					if !errors.Is(runErr, context.Canceled) || f.active.Load() != 0 || !m.closed.Load() {
						t.Errorf("session resources were not released: %v", runErr)
					}
				case <-time.After(2 * time.Second):
					t.Error("playback did not stop")
				}
			})
			if tc.initial {
				select {
				case <-firstRead:
				case <-time.After(2 * time.Second):
					t.Fatal("initial recording was not located during join")
				}
			}
			if starts, _ := m.counts(); starts != 0 || len(m.packets) != 0 {
				t.Fatal("media or control was sent before the authorized viewer was ready")
			}
			if tc.cancelEarly {
				return
			}
			close(ready)
			initial := startupState(t, m)
			if !initial.Payload.Capabilities.Video {
				t.Fatal("initial state omitted device capabilities")
			}
			if !tc.initial {
				if initial.Payload.Generation != 0 || initial.Payload.State.Generation != 0 ||
					initial.Payload.State.Phase != "idle" || f.opens.Load() != 0 {
					t.Fatal("prewarm performed an unsolicited read or published an invalid generation")
				}
				// 直接使用主动状态的代次选片，建会后无需补发状态查询。
				raw := makeRequest(t, "open-after-prewarm", "playback.open", 1,
					map[string]any{"expectedGeneration": 0, "recordingId": "selected", "positionAt": stamp(base)})
				c.Request(o.ViewerIdentity, Topic, raw)
				h := &harness{t: t, control: c, transport: m}
				if r := h.ack("open-after-prewarm", "COMPLETED"); r.Payload.State.VideoTrackSID == nil || r.Payload.Generation != 1 {
					t.Fatal("prewarmed room could not open recording")
				}
				return
			}
			if initial.Payload.Generation != 1 || initial.Payload.State.Phase != "preparing" {
				t.Fatal("initial target did not allocate generation 1")
			}
			next := startupState(t, m).Payload.State
			if next.Generation != 1 || next.RequestedAt == nil || *next.RequestedAt != o.Initial.PositionAt {
				t.Fatal("startup result lost the admitted target")
			}
			if tc.removed {
				if next.Phase != "error" || next.ErrorCode != "RECORDING_NOT_FOUND" || next.VideoTrackSID != nil {
					t.Fatal("unavailable startup target did not report a playback error")
				}
			} else if next.Phase != "playing" || next.VideoTrackSID == nil || *next.VideoTrackSID != "TR_test_1" ||
				next.PositionAt == nil || *next.PositionAt != stamp(base) {
				t.Fatal("reported playback before the located IDR was sent with its actual SID")
			}
		})
	}
}

// startupState 要求设备主动发送完整状态，并检测是否错误地生成了没有 data 请求的 ACK。
func startupState(t *testing.T, m *memoryTransport) response {
	t.Helper()
	select {
	case packet := <-m.packets:
		var r response
		if err := json.Unmarshal(packet, &r); err != nil || r.Type != "playback.state" || r.AckOf != "" {
			t.Fatalf("expected unsolicited playback state: %v", err)
		}
		return r
	case <-time.After(2 * time.Second):
		t.Fatal("missing startup state")
		return response{}
	}
}
