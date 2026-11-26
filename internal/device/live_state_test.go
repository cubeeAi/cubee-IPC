// 本文件使用本机测试输入验证协议与生命周期边界。
// 测试替身不代表真实硬件或平台已经通过验收。
package device

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
)

// liveCaptureClient 只按调用顺序捕获出站消息。
// 没有真实 socket、自动响应或硬件副作用。
type liveCaptureClient struct{ sent []mqtt.Message }

// Connect 是确认捕获器的空实现。
// 不与平台建立连接。
func (f *liveCaptureClient) Connect(context.Context) error { return nil }

// Close 不拥有外部资源，可重复调用。
func (f *liveCaptureClient) Close() error { return nil }

// Messages 返回 nil，禁用入站分支。
func (f *liveCaptureClient) Messages() <-chan mqtt.Message { return nil }

// Errors 返回 nil，不主动注入故障。
func (f *liveCaptureClient) Errors() <-chan error { return nil }

// Publish 顺序记录业务消息。
// 测试直接检查实际编码确认。
func (f *liveCaptureClient) Publish(_ context.Context, m mqtt.Message) error {
	f.sent = append(f.sent, m)
	return nil
}

// liveCommand 构造版本 1 的本机测试命令。
// reqId、类型与原始载荷由用例指定。
// 时间使用当前 Unix 秒，不包含真实授权。
func liveCommand(id, kind, payload string) cubee.Envelope {
	// 时间使用协议 Seconds 类型。
	// 测试输入经过与真实报文相同的业务结构。
	stamp := cubee.Seconds(time.Now().Unix())
	return cubee.Envelope{Timestamp: &stamp, SchemaVersion: 1, RequestID: id, Type: kind, Payload: json.RawMessage(payload)}
}

// viewingCommand 构造具备顶层凭据的测试命令，使用固定虚构 Token 并绑定本地测试设备。
func viewingCommand(id, kind, payload string) cubee.Envelope {
	e := liveCommand(id, kind, payload)
	var scope struct {
		SessionID string `json:"sessionId"`
		Source    string `json:"source"`
		StorageID string `json:"storageId"`
		Channel   *int   `json:"channel"`
	}
	_ = json.Unmarshal(e.Payload, &scope)
	conn := testMediaConnection(scope.SessionID)
	if kind == "startPlayback" {
		audioAllowed := false
		conn.Purpose, conn.ViewerIdentity = "playback", "viewer:123:"+scope.SessionID
		conn.ActiveUntil = time.Now().Add(30 * time.Minute).UTC().Format(mediaUTCMillis)
		conn.Source, conn.StorageID, conn.Channel, conn.AudioAllowed = scope.Source, scope.StorageID, scope.Channel, &audioAllowed
	}
	e.MediaConnection, _ = json.Marshal(conn)
	return e
}

// testMediaConnection 返回只能用于字段校验的虚构凭据，测试不会用它连接 LiveKit。
func testMediaConnection(session string) mediaConnection {
	return mediaConnection{SessionCredentials: cubee.SessionCredentials{
		SessionID: session, Room: "ipc/fixture/" + session, LiveKitURL: "wss://example.invalid",
		Token: "header.payload.signature", Identity: "device:fixture",
		ExpiresAt: time.Now().Add(2 * time.Minute).UTC().Format(mediaUTCMillis),
	}}
}

// testLive 创建临时日志和无硬件协调器。
// enabled 只用于控制状态机测试。
// 不会启动真实摄像头或 LiveKit。
// 临时目录由 testing 自动清理。
func testLive(t *testing.T) *liveCoordinator {
	t.Helper()
	journal, err := loadLiveJournal(filepath.Join(t.TempDir(), "control.json"))
	if err != nil {
		t.Fatal(err)
	}
	// 只测试协调状态机，不提供 camera 句柄。
	// 用例只走无需真实媒体的路径。
	return &liveCoordinator{root: context.Background(), id: "fixture", topics: cubee.DeviceTopics("fixture"), journal: journal, enabled: true, events: make(chan liveEvent, 8), requests: make(map[string]*liveRequest)}
}

// TestLiveJournalRestartKeepsAcceptedThenFinal 验证重启收口。
// 先保存 ACCEPTED，再从磁盘恢复。
// 恢复后必须保留原确认并追加失败终态。
// 旧观看记入关闭集合。
// 状态文件权限保持 0600。
func TestLiveJournalRestartKeepsAcceptedThenFinal(t *testing.T) {
	l := testLive(t)
	e := liveCommand("request", "startLive", `{"sessionId":"session"}`)
	if err := l.journal.record(e, "session", true, "ACCEPTED"); err != nil {
		t.Fatal(err)
	}
	// 保存接单原始字节作为恢复比较基线。
	// 确认时间也不应在恢复时改写。
	accepted := append([]byte(nil), l.journal.Outbox[0]...)
	restarted, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	if err = restarted.recoverPending(); err != nil {
		t.Fatal(err)
	}
	if len(restarted.Outbox) != 2 || !bytes.Equal(restarted.Outbox[0], accepted) || !restarted.isClosed("session") {
		t.Fatal("restart lost phase ACK or ended-session guard")
	}
	// 最终结果必须是失败的 SESSION_ENDED。
	// 重启不能把未完成启动变成 DONE。
	var final cubee.CommandAck
	if err = json.Unmarshal(restarted.Outbox[1], &final); err != nil || final.OK || final.Code != "SESSION_ENDED" {
		t.Fatal("pending viewing resumed or incorrectly completed")
	}
	// 磁盘持久性与权限都在真实临时文件上检查。
	// 内存对象正确不足以证明文件安全。
	info, err := os.Stat(restarted.path)
	if err != nil || info.Mode().Perm() != 0600 {
		t.Fatal("journal not private")
	}
}

// TestLiveBusyReplayAndMatchingStop 验证单观看容量。
// 准备中的观看也占用容量。
// 另一观看重复请求必须重放相同 BUSY。
// 不同 session 的停止不能取消当前观看。
// 匹配停止才触发其上下文取消。
func TestLiveBusyReplayAndMatchingStop(t *testing.T) {
	l := testLive(t)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	l.watch = &liveWatch{session: "one", codec: media.CodecH264, ctx: ctx, cancel: cancel, done: make(chan struct{})}
	f := &liveCaptureClient{}
	e := viewingCommand("second", "startLive", `{"sessionId":"two","supportedVideoCodecs":["h264"]}`)
	// 重复提交另一观看的同一命令。
	// 两次 BUSY 必须拥有同一确认字节。
	for i := 0; i < 2; i++ {
		if handled, err := l.command(context.Background(), f, e); !handled || err != nil {
			t.Fatal(err)
		}
	}
	if len(f.sent) != 2 || !bytes.Equal(f.sent[0].Payload, f.sent[1].Payload) {
		t.Fatal("duplicate BUSY changed result")
	}
	var ack cubee.CommandAck
	json.Unmarshal(f.sent[0].Payload, &ack)
	if ack.OK || ack.Code != "BUSY" {
		t.Fatal("preparing viewing not counted")
	}
	// 停止不存在的观看应幂等完成。
	// 当前观看的取消状态必须保持不变。
	if _, err := l.command(context.Background(), f, liveCommand("unmatched", "stopLive", `{"sessionId":"two"}`)); err != nil {
		t.Fatal(err)
	}
	if ctx.Err() != nil {
		t.Fatal("unmatched stop ended active viewing")
	}
	// 匹配 session 后才可以触发取消。
	// 取消表示请求清理，不提前假定清理完成。
	if _, err := l.command(context.Background(), f, liveCommand("matched", "stopLive", `{"sessionId":"one"}`)); err != nil {
		t.Fatal(err)
	}
	if ctx.Err() == nil {
		t.Fatal("matching stop did not cancel")
	}
}

// TestLiveJournalCapacityFailsBeforeMutation 验证接纳前检查。
// 人为占满发件箱后提交新启动。
// 容量错误不得增加命令记录。
// 不调用真实媒体资源。
func TestLiveJournalCapacityFailsBeforeMutation(t *testing.T) {
	l := testLive(t)
	// 人为占满结果发件箱。
	// 接纳检查应先于新增任何命令记录。
	for i := 0; i < maxLiveOutbox; i++ {
		l.journal.Outbox = append(l.journal.Outbox, []byte("{}"))
	}
	if err := l.journal.record(liveCommand("new", "startLive", `{}`), "x", true, "ACCEPTED"); !errors.Is(err, errControlCapacity) || len(l.journal.Commands) != 0 {
		t.Fatal("capacity failure mutated admission")
	}
}

// TestLiveResponseRequiresBothCorrelationFields 验证响应分派。
// 错误 reqId 或错误类型均不入等待通道。
// 两者都匹配时只投递一次。
// 避免配置响应被当成封面上传授权。
func TestLiveResponseRequiresBothCorrelationFields(t *testing.T) {
	l := testLive(t)
	request := &liveRequest{kind: "getMediaUploadUrl", response: make(chan cubee.Envelope, 1)}
	l.requests["expected"] = request
	// 依次注入旧身份和错误类型。
	// 任何一个字段不匹配都不能进入授权等待。
	l.resolve(cubee.Envelope{RequestID: "old", Type: "getMediaUploadUrl"})
	l.resolve(cubee.Envelope{RequestID: "expected", Type: "getConfig"})
	if len(request.response) != 0 {
		t.Fatal("unrelated response accepted")
	}
	l.resolve(cubee.Envelope{RequestID: "expected", Type: "getMediaUploadUrl"})
	// 正确关联仍须可靠投递。
	// 过滤不能把所有响应都丢弃。
	if len(request.response) != 1 {
		t.Fatal("matching response lost")
	}
}

// TestLiveRestartNeverResumesCompletedViewing 验证 DONE 与观看结束的区别。
// 启动成功记录从磁盘重新恢复。
// 重启必须关闭旧 session，禁止续播。
// 已完成的 DONE 仍保持原业务历史。
func TestLiveRestartNeverResumesCompletedViewing(t *testing.T) {
	l := testLive(t)
	e := liveCommand("request", "startLive", `{"sessionId":"finished"}`)
	if err := l.journal.record(e, "finished", true, "ACCEPTED"); err != nil {
		t.Fatal(err)
	}
	if err := l.journal.finish(e.RequestID, true, "DONE"); err != nil {
		t.Fatal(err)
	}
	// 从真实文件重新载入，模拟应用重启。
	// 不只对原内存对象调用恢复。
	restarted, err := loadLiveJournal(l.journal.path)
	if err != nil {
		t.Fatal(err)
	}
	if err = restarted.recoverPending(); err != nil || !restarted.isClosed("finished") {
		t.Fatal("restart permitted reuse of old authorized viewing")
	}
	// 旧观看已被关闭，但历史结果不变。
	// 启动曾成功与现在禁止续播可以同时成立。
	var ack cubee.CommandAck
	json.Unmarshal(restarted.find(e.RequestID).Ack, &ack)
	if !ack.OK || ack.Code != "DONE" {
		t.Fatal("restart rewrote completed command history")
	}
}

// TestLiveCodecSelectionAndSameSessionReplay 核对新建会能力及持久回执的边界。
// 现有会话已经选择 H.265，同 session 的其它 reqId 只共享准备结果。
func TestLiveCodecSelectionAndSameSessionReplay(t *testing.T) {
	for _, test := range []struct {
		payload string
		codec   media.VideoCodec
	}{
		{"", media.CodecH264},
		{"[]", media.CodecH264},
		{`["h264"]`, media.CodecH264},
		{`["h264","h265"]`, media.CodecH265},
		{`["h265","h264"]`, media.CodecH265},
		{`["h265"]`, media.CodecH265},
		{`["h265","av1"]`, ""},
		{`["h265",null]`, ""},
		{`["h265","h264","h264"]`, ""},
		{`"h265"`, ""},
		{"null", ""},
	} {
		codec, ok := preferredVideoCodec(json.RawMessage(test.payload))
		if codec != test.codec || ok != (test.codec != "") {
			t.Fatalf("codec selection for %q: %q %t", test.payload, codec, ok)
		}
	}

	l := testLive(t)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	l.watch = &liveWatch{session: "one", codec: media.CodecH265, ctx: ctx, cancel: cancel}
	f := &liveCaptureClient{}
	first := viewingCommand("same", "startLive", `{"sessionId":"one","supportedVideoCodecs":["h264"]}`)
	// 接单后原包重复只重发原 ACK。换载荷的新意图不能占用已有 reqId。
	requireLiveCommand(t, l, f, first, "ACCEPTED")
	original := f.sent[len(f.sent)-1].Payload
	requireLiveCommand(t, l, f, first, "ACCEPTED")
	if !bytes.Equal(original, f.sent[len(f.sent)-1].Payload) ||
		l.watch.codec != media.CodecH265 || len(l.watch.starts) != 1 {
		t.Fatal("retry changed the active codec or acquired another start")
	}
	requireLiveCommand(t, l, f, liveCommand("same", "startLive", `{"sessionId":"one","supportedVideoCodecs":["h265"]}`), "BAD_PAYLOAD")
	requireLiveCommand(t, l, f, liveCommand("old", "startLive", `{"sessionId":"one","streamType":"sub"}`), "BAD_PAYLOAD")
	requireLiveCommand(t, l, f, liveCommand("stop", "stopLive", `{"sessionId":"one","supportedVideoCodecs":[]}`), "BAD_PAYLOAD")
}
