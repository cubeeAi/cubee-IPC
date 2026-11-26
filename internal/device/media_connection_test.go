package device

import (
	"bytes"
	"encoding/json"
	"os"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
)

// TestStartLiveUsesTopLevelCredentials 验证启动只消费信封顶层授权，重投既不启动第二个工作者也不保存 Token。
func TestStartLiveUsesTopLevelCredentials(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	for _, tc := range []struct {
		name, code string
		change     func(*mediaConnection)
	}{
		{"wrong-session", "BAD_PAYLOAD", func(c *mediaConnection) { c.SessionID = "ls-other" }},
		{"wrong-device", "BAD_PAYLOAD", func(c *mediaConnection) { c.Identity = "device:other" }},
		{"wrong-room", "BAD_PAYLOAD", func(c *mediaConnection) { c.Room = "ipc/other/ls-one" }},
		{"expired", "TIMEOUT", func(c *mediaConnection) { c.ExpiresAt = time.Now().Add(-time.Minute).Format(time.RFC3339) }},
		{"insecure-url", "BAD_PAYLOAD", func(c *mediaConnection) { c.LiveKitURL = "ws://example.invalid" }},
	} {
		e := liveCommand(tc.name, "startLive", `{"sessionId":"ls-one"}`)
		conn := testMediaConnection("ls-one")
		tc.change(&conn)
		e.MediaConnection, _ = json.Marshal(conn)
		requireLiveCommand(t, l, f, e, tc.code)
	}
	requireLiveCommand(t, l, f, liveCommand("missing", "startLive", `{"sessionId":"ls-one"}`), "BAD_PAYLOAD")
	if l.watch != nil {
		t.Fatal("invalid authorization occupied the watch slot")
	}

	// 占用同一会话的准备槽即可走完整 MQTT 接单及重投路径，无需调用摄像头。
	w := playbackWatch(l, "ls-one")
	defer w.cancel()
	w.playback = nil
	start := viewingCommand("valid", "startLive", `{"sessionId":"ls-one"}`)
	wire, _ := json.Marshal(start)
	e, err := cubee.DecodeEnvelope(wire)
	if err != nil {
		t.Fatal(err)
	}
	first := requireLiveCommand(t, l, f, e, "ACCEPTED")
	if replay := requireLiveCommand(t, l, f, e, "ACCEPTED"); !bytes.Equal(first, replay) {
		t.Fatal("replay changed acknowledgment")
	}
	changed := testMediaConnection("ls-one")
	changed.Token = "other.payload.signature"
	e.MediaConnection, _ = json.Marshal(changed)
	requireLiveCommand(t, l, f, e, "BAD_PAYLOAD")
	if len(w.starts) != 1 || w.started {
		t.Fatal("duplicate start acquired resources")
	}
	state, err := os.ReadFile(l.journal.path)
	if err != nil || bytes.Contains(state, []byte("payload.signature")) {
		t.Fatal("authorization material appeared in persisted state")
	}
}

// TestStartPlaybackInitialPayload 验证 UTC 毫秒和绑定目标，缺失起播字段表示预热。
func TestStartPlaybackInitialPayload(t *testing.T) {
	l, f := testLive(t), &liveCaptureClient{}
	w := playbackWatch(l, "ps-one")
	defer w.cancel()
	w.playback.Initial.RecordingID = "recording-1"
	w.playback.Initial.PositionAt = "2026-11-26T00:00:00.123Z"
	for _, tc := range []struct{ id, initial, code string }{
		{"valid", `{"recordingId":"recording-1","positionAt":"2026-11-26T00:00:00.123Z"}`, "ACCEPTED"},
		{"null", `null`, "BAD_PAYLOAD"},
		{"seconds", `{"recordingId":"recording-1","positionAt":"2026-11-26T00:00:00Z"}`, "BAD_PAYLOAD"},
		{"changed-target", `{"recordingId":"recording-2","positionAt":"2026-11-26T00:00:00.123Z"}`, "BAD_PAYLOAD"},
	} {
		e := viewingCommand(tc.id, "startPlayback", `{"sessionId":"ps-one","source":"local","storageId":"sd0","channel":0,"initialPlayback":`+tc.initial+`}`)
		requireLiveCommand(t, l, f, e, tc.code)
	}
	if len(w.starts) != 1 {
		t.Fatal("invalid initial target changed pending starts")
	}
}
