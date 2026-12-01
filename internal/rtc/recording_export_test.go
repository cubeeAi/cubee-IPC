package rtc

import (
	"bytes"
	"context"
	"encoding/json"
	"io"
	"testing"
	"testing/synctest"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/livekit/protocol/livekit"
)

// exportFixture 提供可核对大小的测试文件，不需要卡、LiveKit 或真实媒体。
type exportFixture struct {
	io.Reader
	size uint64
}

// Size 返回测试文件冻结的流头长度。
func (s exportFixture) Size() uint64 { return s.size }
func (s exportFixture) Check() error { return nil }
func (s exportFixture) Close() error { return nil }

// TestRecordingExportProducesWindowedByteStream 沿发送入口读取超过两窗口的数据，验证顺序、范围和正常流尾。
func TestRecordingExportProducesWindowedByteStream(t *testing.T) {
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	f := &exportTransfer{item: 2, id: "session:2", cancel: cancel, changed: make(chan struct{}, 1)}
	settings := RecordingExportSettings{Credentials: cubee.SessionCredentials{SessionID: "session"}, Device: "ipc"}
	data := bytes.Repeat([]byte("mp4"), 110000)
	source := exportFixture{Reader: bytes.NewReader(data), size: uint64(len(data))}
	var recv bytes.Buffer
	var header, trailer bool
	var seq, credited uint64
	code := sendExportFile(ctx, f, settings, RecordingExportItem{ID: "rec-test"}, source.Size(), exportMaxWindow,
		func(context.Context, RecordingExportItem, uint64) (RecordingExportSource, string) { return source, "" },
		func(_ context.Context, p *livekit.DataPacket) error {
			switch {
			case p.GetStreamHeader() != nil:
				h := p.GetStreamHeader()
				if h.GetTopic() != exportFileTopic || h.GetTotalLength() != source.Size() || h.GetMimeType() != "video/mp4" ||
					h.GetByteHeader().GetName() != "rec-test.mp4" || h.GetStreamId() != f.id ||
					h.GetAttributes()["item"] != "2" || h.GetAttributes()["deviceId"] != "ipc" {
					t.Fatal("invalid file header")
				}
				header = true
			case p.GetStreamChunk() != nil:
				c := p.GetStreamChunk()
				if !header || trailer || c.GetChunkIndex() != seq ||
					uint64(recv.Len()+len(c.GetContent())) > credited+exportMaxWindow {
					t.Fatal("chunk exceeded ordering or receiver allowance")
				}
				seq++
				_, _ = recv.Write(c.GetContent())
				if uint64(recv.Len()) == credited+exportMaxWindow {
					if _, allowed := f.credit(uint64(recv.Len()) + 1); allowed {
						t.Fatal("accepted credit for unsent bytes")
					}
					credited = uint64(recv.Len())
					if changed, allowed := f.credit(credited); !changed || !allowed {
						t.Fatal("ignored genuine credit")
					}
				}
			case p.GetStreamTrailer() != nil:
				trailer = true
			default:
				return io.ErrUnexpectedEOF
			}
			return nil
		})
	if code != "" || !trailer || !bytes.Equal(recv.Bytes(), data) {
		t.Fatal("export did not deliver the planned stream", code)
	}
}

// exportZeroReader 按需生成测试字节，验证大流时无需为整条录像分配内存。
type exportZeroReader struct{}

// Read 填满请求的分块，实际长度由外层的 LimitReader 冻结。
func (exportZeroReader) Read(data []byte) (int, error) {
	clear(data)
	return len(data), nil
}

// TestRecordingExportStreamsBeyondOldFileLimit 检查原上限以上一字节完整经过发送窗口。
// 测试使用合成媒体，只验证标准流头的精确长度、每块写入额度和完整 Trailer。
func TestRecordingExportStreamsBeyondOldFileLimit(t *testing.T) {
	const size = 128<<20 + 1
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	flow := &exportTransfer{item: 1, id: "session:1", cancel: cancel, changed: make(chan struct{}, 1)}
	settings := RecordingExportSettings{Credentials: cubee.SessionCredentials{SessionID: "session"}, Device: "ipc"}
	source := exportFixture{Reader: io.LimitReader(exportZeroReader{}, size), size: size}

	var sent, credited uint64
	var declared uint64
	var finished bool
	code := sendExportFile(ctx, flow, settings, RecordingExportItem{ID: "rec-large"}, cubee.RecordingExportMaxBytes, exportMaxWindow,
		func(context.Context, RecordingExportItem, uint64) (RecordingExportSource, string) { return source, "" },
		func(_ context.Context, packet *livekit.DataPacket) error {
			switch {
			case packet.GetStreamHeader() != nil:
				declared = packet.GetStreamHeader().GetTotalLength()
			case packet.GetStreamChunk() != nil:
				sent += uint64(len(packet.GetStreamChunk().GetContent()))
				if declared != size || sent > declared || sent > credited+exportMaxWindow || finished {
					t.Fatal("large file exceeded its declared size or flow-control window")
				}
				if sent-credited >= exportMaxWindow/2 || sent == size {
					credited = sent
					if changed, allowed := flow.credit(credited); !changed || !allowed {
						t.Fatal("valid large-file credit was rejected")
					}
				}
			case packet.GetStreamTrailer() != nil:
				finished = true
			}
			return nil
		})
	if code != "" || !finished || sent != size || declared != size {
		t.Fatalf("large stream did not finish at its exact length: code=%q sent=%d declared=%d", code, sent, declared)
	}
}

// exportTestRequest 生成真实协议请求，序号与有效期和生产入口相同。
func exportTestRequest(kind, id string, seq uint64, payload any) []byte {
	now := float64(time.Now().UnixNano()) / 1e9
	body, _ := json.Marshal(map[string]any{"schemaVersion": 1, "topic": exportControlTopic, "type": kind,
		"reqId": id, "sessionId": "session", "deviceId": "ipc", "source": "viewer", "target": "device",
		"ts": now, "expiresAt": now + 5, "seq": seq, "payload": payload})
	return body
}

// exportTestReply 读取两端可见的报文及其原始字节，支持比较重投回执。
type exportTestReply struct {
	audio.ControlResponse
	Body []byte
}

// readExportTestReply 在有限时间内等待测试工作者的真实响应。
func readExportTestReply(t *testing.T, replies <-chan []byte) exportTestReply {
	t.Helper()
	select {
	case body := <-replies:
		var result audio.ControlResponse
		if err := json.Unmarshal(body, &result); err != nil {
			t.Fatal(err)
		}
		return exportTestReply{result, body}
	case <-time.After(time.Second):
		t.Fatal("export control response timed out")
		return exportTestReply{}
	}
}

// TestRecordingExportSession 核对恢复跳过、摘要认证、保存门禁、ACK 重投和最终 100% 顺序。
// 生产房间状态机使用内存传输，读盘回调返回真实可读字节。
func TestRecordingExportSession(t *testing.T) {
	synctest.Test(t, runRecordingExportSessionTest)
}

// runRecordingExportSessionTest 使用虚拟时钟验证旧 18 秒期限过去后仍能确认保存。
func runRecordingExportSessionTest(t *testing.T) {
	const alreadySaved = 128<<20 + 1
	itemA := map[string]any{"recordingId": "rec-a", "startAt": "2026-11-30T02:00:00.000Z",
		"endAt": "2026-11-30T02:01:00.000Z", "availabilityRevision": 0, "savedBytes": alreadySaved}
	itemB := map[string]any{"recordingId": "rec-b", "startAt": "2026-11-30T02:01:00.000Z",
		"endAt": "2026-11-30T02:02:00.000Z", "availabilityRevision": 0}
	settings := RecordingExportSettings{Credentials: cubee.SessionCredentials{SessionID: "session"}, Device: "ipc",
		Storage: "sd0", Volume: "1122ABCD", ItemCount: 2,
		ManifestHash: "eb590db095528e344af585a30d772b3abdb6a437db26878e1406e89d3f8ad17c"}
	input, replies := make(chan []byte, 8), make(chan []byte, 8)
	type openedFile struct {
		id    string
		limit uint64
	}
	opened := make(chan openedFile, 1)
	trailer := make(chan struct{}, 1)
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	s := exportSession{
		settings: settings, replies: make(map[string]exportReply),
		open: func(_ context.Context, item RecordingExportItem, limit uint64) (RecordingExportSource, string) {
			opened <- openedFile{id: item.ID, limit: limit}
			return exportFixture{Reader: bytes.NewReader([]byte("mp4")), size: 3}, ""
		},
		send: func(_ context.Context, body []byte) error { replies <- body; return nil },
		publish: func(_ context.Context, packet *livekit.DataPacket) error {
			if packet.GetStreamTrailer() != nil {
				trailer <- struct{}{}
			}
			return nil
		},
	}
	done := make(chan error, 1)
	go func() { done <- s.run(ctx, input, nil) }()
	// 分页必须连续，原包结果必须逐字节重放。
	first := exportTestRequest(exportPrepare, "prepare1", 1, map[string]any{"firstItem": 1, "items": []any{itemA}})
	input <- first
	reply := readExportTestReply(t, replies)
	if reply.AckOf != "prepare1" || reply.Payload.(map[string]any)["nextItem"] != float64(2) {
		t.Fatal(reply.Payload)
	}
	input <- first
	if replay := readExportTestReply(t, replies); !bytes.Equal(replay.Body, reply.Body) {
		t.Fatal("identical request did not replay exact ACK")
	}
	input <- exportTestRequest(exportPrepare, "prepare2", 2, map[string]any{"firstItem": 2, "items": []any{itemB}})
	readExportTestReply(t, replies)
	input <- exportTestRequest(exportStart, "start", 3, map[string]any{"windowBytes": exportMaxWindow})
	if ack := readExportTestReply(t, replies); ack.AckOf != "start" || ack.Payload.(map[string]any)["savedCount"] != float64(1) {
		t.Fatal("start did not confirm the recovered selection", ack)
	}
	if progress := readExportTestReply(t, replies); progress.Type != exportProgress || progress.Payload.(map[string]any)["progressPercent"] != float64(50) {
		t.Fatal("wrong recovered progress", progress)
	}
	select {
	case opened := <-opened:
		if opened.id != "rec-b" || opened.limit != cubee.RecordingExportMaxBytes-alreadySaved {
			t.Fatal("incorrect resumed item or remaining byte budget", opened)
		}
	case <-time.After(time.Second):
		t.Fatal("first unsaved item not opened")
	}
	select {
	case <-trailer:
	case <-time.After(time.Second):
		t.Fatal("stream not completed")
	}
	// 普通下载可能在文件流结束之后才完成落盘及手动确认。
	time.Sleep(30 * time.Second)
	select {
	case unexpected := <-replies:
		t.Fatalf("sent a terminal result before save: %s", unexpected)
	default:
	}
	saved := exportTestRequest(exportSaved, "saved", 4, map[string]any{"item": 2, "streamId": "session:2", "bytes": 3})
	input <- saved
	ack := readExportTestReply(t, replies)
	if ack.AckOf != "saved" || ack.Payload.(map[string]any)["ok"] != true {
		t.Fatal("missing save confirmation", ack)
	}
	if progress := readExportTestReply(t, replies); progress.Type != exportProgress || progress.Payload.(map[string]any)["progressPercent"] != float64(100) {
		t.Fatal("missing final progress after save ACK", progress)
	}
	input <- saved
	if replay := readExportTestReply(t, replies); !bytes.Equal(replay.Body, ack.Body) {
		t.Fatal("duplicate save changed its confirmation")
	}
	cancel()
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(time.Second):
		t.Fatal("room worker not released")
	}
}

// TestRecordingExportRejectsTamperedSelection 确保可信摘要不匹配时，未保存项没有机会触发读盘。
func TestRecordingExportRejectsTamperedSelection(t *testing.T) {
	out := make(chan []byte, 2)
	s := exportSession{settings: RecordingExportSettings{
		Credentials: cubee.SessionCredentials{SessionID: "session"}, Device: "ipc",
		Storage: "sd0", Volume: "1122ABCD", ItemCount: 1, ManifestHash: "eb590db095528e344af585a30d772b3abdb6a437db26878e1406e89d3f8ad17c"},
		replies: make(map[string]exportReply),
		send:    func(_ context.Context, body []byte) error { out <- body; return nil },
	}
	item := map[string]any{"recordingId": "rec-modified", "startAt": "2026-11-30T02:00:00.000Z",
		"endAt": "2026-11-30T02:01:00.000Z", "availabilityRevision": 0}
	if err := s.receive(t.Context(), exportTestRequest(exportPrepare, "prep", 1,
		map[string]any{"firstItem": 1, "items": []any{item}})); err != nil {
		t.Fatal(err)
	}
	readExportTestReply(t, out)
	if err := s.receive(t.Context(), exportTestRequest(exportStart, "start", 2,
		map[string]any{"windowBytes": exportMaxWindow})); err != nil {
		t.Fatal(err)
	}
	result := readExportTestReply(t, out)
	if result.AckOf != "start" || result.Payload.(map[string]any)["code"] != "BAD_PAYLOAD" || s.file != nil {
		t.Fatal("tampered selection escaped authorization", result)
	}
}

// TestRecordingExportCancelWaitsForLocalRelease 确认取消完成回执晚于存储读取者归还。
// 测试在文件准备期取消，防止 SDK 或 UI 把取消意图提前当作执行完成。
func TestRecordingExportCancelWaitsForLocalRelease(t *testing.T) {
	opened, released := make(chan struct{}), make(chan struct{})
	replies := make(chan []byte, 8)
	ctx, cancel := context.WithCancel(t.Context())
	defer cancel()
	s := exportSession{settings: RecordingExportSettings{Credentials: cubee.SessionCredentials{SessionID: "session"},
		Device: "ipc", Storage: "sd0", Volume: "1122ABCD", ItemCount: 1},
		replies: make(map[string]exportReply),
		open: func(ctx context.Context, _ RecordingExportItem, _ uint64) (RecordingExportSource, string) {
			close(opened)
			<-ctx.Done()
			close(released)
			return nil, "MEDIA_ERROR"
		},
		send: func(_ context.Context, body []byte) error { replies <- body; return nil },
	}
	item, ok := (exportPageItem{ID: "rec-a", Start: "2026-11-30T02:00:00.000Z",
		End: "2026-11-30T02:01:00.000Z", Revision: new(uint64)}).checked()
	if !ok {
		t.Fatal("fixture selection rejected")
	}
	// 清单已准备，工作者进入真实打开路径后才提交取消。
	s.items = []exportSelectionItem{item}
	s.settings.ManifestHash = exportManifestDigest(s.settings.Storage, s.settings.Volume, s.items)
	input, done := make(chan []byte, 2), make(chan error, 1)
	go func() { done <- s.run(ctx, input, nil) }()
	input <- exportTestRequest(exportStart, "start", 1, map[string]any{"windowBytes": exportMaxWindow})
	readExportTestReply(t, replies)
	select {
	case <-opened:
	case <-time.After(time.Second):
		t.Fatal("file worker not started")
	}
	input <- exportTestRequest(exportCancel, "cancel", 2, map[string]any{"reason": "user_cancel"})
	result := readExportTestReply(t, replies)
	if result.AckOf != "cancel" || result.Payload.(map[string]any)["code"] != "COMPLETED" {
		t.Fatal("cancel must end with a completion ACK", result)
	}
	select {
	case <-released:
	default:
		t.Fatal("cancel confirmed before storage release")
	}
	cancel()
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(time.Second):
		t.Fatal("room worker not released")
	}
}

// TestRecordingExportSavedBytesOverBudgetRejectsPage 验证各项已保存尺寸相加超过 1 GiB 时整页失败。
// 大于原 128 MiB 上限的单条保存记录仍可计入同一预算。
func TestRecordingExportSavedBytesOverBudgetRejectsPage(t *testing.T) {
	out := make(chan []byte, 1)
	s := exportSession{
		settings: RecordingExportSettings{
			Credentials: cubee.SessionCredentials{SessionID: "session"}, Device: "ipc", ItemCount: 2,
		},
		replies: make(map[string]exportReply),
		send:    func(_ context.Context, body []byte) error { out <- body; return nil },
	}
	items := []map[string]any{
		{"recordingId": "rec-a", "startAt": "2026-11-30T02:00:00.000Z", "endAt": "2026-11-30T02:01:00.000Z",
			"availabilityRevision": 0, "savedBytes": cubee.RecordingExportMaxBytes},
		{"recordingId": "rec-b", "startAt": "2026-11-30T02:01:00.000Z", "endAt": "2026-11-30T02:02:00.000Z",
			"availabilityRevision": 0, "savedBytes": 1},
	}
	req := exportTestRequest(exportPrepare, "prep-big", 1, map[string]any{"firstItem": 1, "items": items})
	if err := s.receive(t.Context(), req); err != nil {
		t.Fatal(err)
	}
	ack := readExportTestReply(t, out)
	if code := ack.Payload.(map[string]any)["code"]; code != "TOO_LARGE" || len(s.items) != 0 || s.savedBytes != 0 {
		t.Fatal("over-budget prepare must reject the entire page", ack)
	}
}
