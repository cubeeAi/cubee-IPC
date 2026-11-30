package device

import (
	"context"
	"encoding/json"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/rtc"
)

// TestExportCommandAcknowledgesOnce 检查 ACCEPTED 与实际房间就绪事件的边界。
// 工作根上下文预先取消，测试协议和持久回执，不访问 LiveKit。
func TestExportCommandAcknowledgesOnce(t *testing.T) {
	l, client := testLive(t), &liveCaptureClient{}
	l.exportAvailable, l.enabled = true, false
	root, cancel := context.WithCancel(t.Context())
	cancel()
	l.root = root
	e := liveCommand("export-req", "startRecordingExport", `{"sessionId":"session","storageId":"sd0","volumeId":"01AB32CD","itemCount":2,"manifestHash":"eb590db095528e344af585a30d772b3abdb6a437db26878e1406e89d3f8ad17c"}`)
	conn := recordingExportConnection{SessionCredentials: testMediaConnection("session").SessionCredentials,
		Purpose: "recordingExport", Viewer: "viewer:123456789012345678:session",
		ActiveUntil: time.Now().Add(30 * time.Minute).UTC().Format(rtc.ExportTimeLayout)}
	conn.Room = "ipc/export/session"
	conn.ExpiresAt = time.Now().Add(2 * time.Minute).UTC().Format(rtc.ExportTimeLayout)
	e.MediaConnection, _ = json.Marshal(conn)
	handled, err := l.command(t.Context(), client, e)
	if !handled || err != nil || l.export == nil || len(client.sent) != 1 {
		t.Fatal("launch must admit without reporting room readiness", handled, err)
	}
	first := l.export
	var ack cubee.CommandAck
	if err := json.Unmarshal(client.sent[0].Payload, &ack); err != nil || !ack.OK || ack.Code != "ACCEPTED" {
		t.Fatalf("wrong export admission: %s", client.sent[0].Payload)
	}
	requireLiveCommand(t, l, client, e, "ACCEPTED")
	if l.export != first {
		t.Fatal("admission replay created a worker")
	}
	// 主循环只根据对应原命令的非秘密事件写最终 MQTT 结果。
	if err := l.handle(t.Context(), client, liveEvent{kind: "export-start", request: e.RequestID, code: "DONE"}); err != nil {
		t.Fatal(err)
	}
	requireLiveCommand(t, l, client, e, "DONE")
	<-first.done
	if l.export != first {
		t.Fatal("final replay created a worker")
	}
	other := e
	other.RequestID = "export-other"
	requireLiveCommand(t, l, client, other, "SESSION_ENDED")
	conn.Viewer = "viewer:123:other"
	e.MediaConnection, _ = json.Marshal(conn)
	if _, _, _, code := l.exportAdmission(e); code != "BAD_PAYLOAD" {
		t.Fatal("wrong viewer accepted", code)
	}
}
