package playback

import (
	"context"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"testing"
	"time"
)

// testEncoder 仅模拟 1024/320 采样边界；真实编码另用 ARM 产物和录音验证。
type testEncoder struct{ carry int }

func (e *testEncoder) Decode(_ []byte) ([][]byte, error) {
	e.carry += 1024
	n := e.carry / 320
	e.carry %= 320
	out := make([][]byte, n)
	for i := range out {
		out[i] = []byte{1}
	}
	return out, nil
}
func (e *testEncoder) Close() {}

// TestPlaybackAudioLifecycle 核对开关、文件事实、代次及双轨 SID，旧客户端默认静音。
func TestPlaybackAudioLifecycle(t *testing.T) {
	h := newHarness(t, &sourceFactory{base: time.Now().UTC().Truncate(time.Second), audioAllowed: true})
	p := h.openPayload(0, "recording", time.Second, true)
	p["audioEnabled"] = true
	id, _ := h.send("playback.open", p)
	first := h.ack(id, "COMPLETED").Payload.State
	if !first.AudioEnabled || first.AudioTrackSID == nil || first.HasAudio == nil || !*first.HasAudio {
		t.Fatal("missing audio facts", first)
	}
	id, _ = h.send("playback.pause", map[string]any{"expectedGeneration": 1})
	paused := h.ack(id, "COMPLETED").Payload.State
	if paused.AudioTrackSID != nil || paused.VideoTrackSID != nil || !paused.AudioEnabled {
		t.Fatal("pause retained tracks or lost selection", paused)
	}
	id, _ = h.send("playback.seek", map[string]any{"expectedGeneration": 2, "positionAt": stamp(h.source.base.Add(3 * time.Second)), "play": true})
	next := h.ack(id, "COMPLETED").Payload.State
	if next.AudioTrackSID == nil || next.VideoTrackSID == nil || *next.AudioTrackSID == *first.AudioTrackSID || *next.VideoTrackSID == *first.VideoTrackSID {
		t.Fatal("seek reused a track", next)
	}
	id, _ = h.send("playback.open", h.openPayload(3, "recording", time.Second, true))
	silent := h.ack(id, "COMPLETED").Payload.State
	if silent.AudioEnabled || silent.AudioTrackSID != nil {
		t.Fatal("open inherited historical audio", silent)
	}
}

// TestPlaybackAudioRequiresFileTrack 确认有授权而文件无音轨时，设备返回文件事实和明确错误。
func TestPlaybackAudioRequiresFileTrack(t *testing.T) {
	h := newHarness(t, &sourceFactory{base: time.Now().UTC().Truncate(time.Second), audioAllowed: true, withoutAudio: true})
	p := h.openPayload(0, "recording", 0, true)
	p["audioEnabled"] = true
	id, _ := h.send("playback.open", p)
	state := h.ack(id, "NO_AUDIO_TRACK").Payload.State
	if state.HasAudio == nil || *state.HasAudio || state.AudioTrackSID != nil || state.VideoTrackSID != nil {
		t.Fatal("unexpected no-audio result", state)
	}
}

// TestPlaybackAudioClock 保留首个 AAC 的真实延迟；跨五次 64 ms 应答仍严格等距输出。
func TestPlaybackAudioClock(t *testing.T) {
	start := time.Unix(10, 0).Add(27 * time.Millisecond)
	a := audioOutput{open: func(context.Context) (AudioEncoder, error) { return &testEncoder{}, nil }}
	defer a.reset()
	for i := 0; i < 5; i++ {
		err := a.add(context.Background(), []recording.PlaybackAAC{{At: start.Add(time.Duration(i) * 64 * time.Millisecond), Payload: []byte{1}}})
		if err != nil {
			t.Fatal(err)
		}
	}
	if len(a.pending) != 16 {
		t.Fatal("lost Opus samples", len(a.pending))
	}
	for i, p := range a.pending {
		if !p.at.Equal(start.Add(time.Duration(i) * 20 * time.Millisecond)) {
			t.Fatal("Opus timestamp drift", i, p.at)
		}
	}
}
