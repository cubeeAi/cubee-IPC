package recording

import (
	"bytes"
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// hevcRecordingFrame 提供带标准 Main SPS 的人工 AU，以验证容器和协议。
// SPS 来自已固定的 mediacommon fMP4 初始化测试，VPS、PPS 和切片仅用于结构测试。
// 测试核对实际 hvcC 和分片字节，不据此判断画面能否解码。
func hevcRecordingFrame(now time.Time, pts, sequence uint64, key bool) media.Frame {
	frame := engineFrame(now, pts, sequence, key)
	frame.Kind, frame.Width, frame.Height = media.H265, 1920, 1080
	frame.Payload = []byte{0, 0, 1, 0x02, 1, 0x80}
	if key {
		frame.Payload = []byte{
			0, 0, 0, 1, 0x40, 1, 0x80,
			0, 0, 0, 1, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03,
			0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78,
			0xa0, 0x03, 0xc0, 0x80, 0x10, 0xe5, 0x96, 0x66, 0x69, 0x24,
			0xca, 0xe0, 0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00,
			0x03, 0x01, 0xe0, 0x80,
			0, 0, 0, 1, 0x44, 1, 0x80,
			0, 0, 0, 1, 0x26, 1, 0x80,
		}
	}
	return frame
}

// TestHEVCRecordingAndPlayback 通过生产写盘、索引和读取路径定位实际 H.265 样本。
// 同时检查新上报、完成录像重开以及真实帧尺寸、时长和 IDR 参数集顺序。
func TestHEVCRecordingAndPlayback(t *testing.T) {
	path, start := t.TempDir(), time.Now().UTC().Truncate(time.Millisecond)
	opts := testOptions()
	opts.SegmentSeconds = 60
	engine := NewEngine(openTestStore(t, path, opts), nil)
	for n := range 9 {
		f := hevcRecordingFrame(start, 1_000_000+uint64(n)*100_000, uint64(n+1), n%4 == 0)
		requireEventOK(t, engine.Push(f))
	}
	requireEventOK(t, engine.Close())

	names := eventFiles(t, path, "*.idx")
	if len(names) != 1 {
		t.Fatal("expected one HEVC recording", names)
	}
	index, err := readIndexFile(names[0])
	requireEventOK(t, err)
	if index.VideoCodec != media.CodecH265 || len(index.Reports) != 1 {
		t.Fatalf("unexpected video index: codec=%s reports=%d", index.VideoCodec, len(index.Reports))
	}
	var report indexEvent
	requireEventOK(t, json.Unmarshal(index.Reports[0], &report))
	if len(report.Params.Media) != 1 || report.Params.Media[0].VideoCodec != media.CodecH265 {
		t.Fatal("index report does not describe the HEVC source")
	}

	reader, err := openPlayback(context.Background(), newTestDirectory(t, path), index.RecordingID,
		start.Add(520*time.Millisecond), time.Time{})
	requireEventOK(t, err)
	defer reader.Close()
	first, err := reader.Next(context.Background())
	requireEventOK(t, err)
	if !first.At.Equal(start.Add(400*time.Millisecond)) || first.Frame.DurationUS != 100000 ||
		first.Frame.Kind != media.H265 || first.Frame.Flags != media.FlagKeyframe ||
		first.Frame.Width != 1920 || first.Frame.Height != 1080 {
		t.Fatalf("unexpected HEVC first frame metadata: at=%s kind=%d size=%dx%d duration=%d",
			first.At, first.Frame.Kind, first.Frame.Width, first.Frame.Height, first.Frame.DurationUS)
	}
	want := hevcRecordingFrame(start, 1_400_000, 5, true)
	if !bytes.Equal(first.Frame.Payload, want.Payload) {
		t.Fatal("playback did not reconstruct the HEVC recovery AU")
	}
	after, err := reader.Next(context.Background())
	requireEventOK(t, err)
	if after.Frame.Kind != media.H265 || after.Frame.Flags != 0 || !after.At.Equal(start.Add(500*time.Millisecond)) {
		t.Fatal("HEVC P frame was not delivered in original timeline order")
	}
}

// TestCodecSwitchClosesLogicalEvent 以增量帧先到的方式切换编码。
// 新事件由新检测触发，只有下一个 IDR 可以成为另一个身份的首个可播样本。
func TestCodecSwitchClosesLogicalEvent(t *testing.T) {
	path := t.TempDir()
	opts := testOptions()
	opts.Mode, opts.SegmentSeconds = "events", 60
	opts.Event = EventOptions{PreRecordSec: 1, PostRecordSec: 2, RetriggerSec: 60, StopWhenInactive: true}
	store := openTestStore(t, path, opts)
	store.detector = newTimeline(DetectionConfig{Enabled: true})
	store.detector.signals = &eventSignals{}
	e := NewEngine(store, nil)
	start := time.Now().UTC().Truncate(time.Millisecond)
	for n := range 16 {
		pts := 1_000_000 + uint64(n)*100_000
		if n == 1 || n == 8 {
			store.detector.observe(pts, []detectBox{{target: 4}})
		}
		frame := engineFrame(start, pts, uint64(n+1), n%5 == 0)
		if n >= 6 {
			frame = hevcRecordingFrame(start, pts, uint64(n+1), n%5 == 0)
		}
		requireEventOK(t, e.Push(frame))
	}
	requireEventOK(t, e.Close())
	names := eventFiles(t, path, "*.idx")
	if len(names) != 2 {
		t.Fatal("expected one physical segment per event", names)
	}
	older, err := readIndexFile(names[0])
	requireEventOK(t, err)
	newer, err := readIndexFile(names[1])
	requireEventOK(t, err)
	if older.VideoCodec != media.CodecH264 || newer.VideoCodec != media.CodecH265 ||
		older.RecordingID == newer.RecordingID || newer.CaptureStartUS != 2_000_000 ||
		older.EndUTCUS > newer.StartUTCUS {
		t.Fatalf("incorrect codec event boundary: %s/%s, capture=%d, sameID=%t",
			older.VideoCodec, newer.VideoCodec, newer.CaptureStartUS, older.RecordingID == newer.RecordingID)
	}
	dir := newTestDirectory(t, path)
	defer dir.Close()
	for _, index := range []Index{older, newer} {
		frozen, err := readReport(dir, index.ID)
		requireEventOK(t, err)
		var report indexEvent
		requireEventOK(t, json.Unmarshal(frozen.Packets[0], &report))
		if report.Params.RecordingID != index.RecordingID || len(report.Params.Media) != 1 ||
			report.Params.Media[0].VideoCodec != index.VideoCodec {
			t.Fatal("event report mixed codec or source")
		}
	}
}

// TestHistoricalH264ReportWithoutCodec 使用无字段的真实索引与冻结包恢复历史 H.264。
// 在盘上重开 Store 后只允许原包字节留在发件箱，播放仍取该文件的 SPS。
func TestHistoricalH264ReportWithoutCodec(t *testing.T) {
	path, index, start := playbackFixture(t)
	index.VideoCodec = ""
	var err error
	index.Reports, err = buildReports(index, index.ReportedAt)
	requireEventOK(t, err)
	if bytes.Contains(index.Reports[0], []byte("videoCodec")) {
		t.Fatal("historical report unexpectedly gained a codec field")
	}
	snapshot, err := json.Marshal(index)
	requireEventOK(t, err)
	requireEventOK(t, os.WriteFile(filepath.Join(path, index.ID+".idx"), snapshot, 0600))
	frozen, err := json.Marshal(reportFile{RecordingID: index.RecordingID, Packets: index.Reports})
	requireEventOK(t, err)
	eventPath := filepath.Join(path, index.ID+".event")
	requireEventOK(t, os.WriteFile(eventPath, frozen, 0600))
	store := openTestStore(t, path, testOptions())
	requireEventOK(t, store.Close())
	got, err := os.ReadFile(eventPath)
	requireEventOK(t, err)
	if !bytes.Equal(got, frozen) {
		t.Fatal("recovering a historical recording rewrote its frozen event")
	}
	reader, err := openPlayback(context.Background(), newTestDirectory(t, path), index.RecordingID, start, time.Time{})
	requireEventOK(t, err)
	defer reader.Close()
	frame, err := reader.Next(context.Background())
	requireEventOK(t, err)
	if frame.Frame.Kind != media.H264 || frame.Frame.Flags != media.FlagKeyframe || !strings.Contains(string(frozen), index.RecordingID+":p0") {
		t.Fatal("historical H264 lost its codec or message identity")
	}
}
