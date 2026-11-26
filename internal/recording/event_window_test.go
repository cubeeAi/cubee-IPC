// 经过真实 Engine、TF 文件事务和检测时间轴验证窗口。输入帧使用人工码流。
package recording

import (
	"context"
	"encoding/json"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// TestEventRecordingWindow 从空场进入持续事件，跨物理段后再触发独立事件。
// 同时检查首个 IDR、延录尾界、空场无文件及可选 AAC，不依赖墙上时钟等待。
func TestEventRecordingWindow(t *testing.T) {
	for _, audio := range []bool{false, true} {
		opts := testOptions()
		opts.Mode, opts.Audio = "events", audio
		opts.Event = EventOptions{PreRecordSec: 1, PostRecordSec: 1, RetriggerSec: 60, StopWhenInactive: true}
		path := t.TempDir()
		s := openTestStore(t, path, opts)
		s.detector = newTimeline(DetectionConfig{Enabled: true})
		s.detector.signals = &eventSignals{}
		e := NewEngine(s, nil)
		now := time.Now()
		nextAAC := uint64(1_000_000)
		for n := 0; n <= 80; n++ {
			pts := uint64(1_000_000 + n*100_000)
			// 同一来源连续命中、不同来源重叠、以及冷却期内的另一独立事件。
			switch n {
			case 23, 27, 31, 62:
				s.detector.observe(pts, []detectBox{{target: 1}})
			case 29:
				s.detector.observe(pts, []detectBox{{target: 4}})
			default:
				s.detector.observe(pts, nil)
			}
			if audio {
				for nextAAC <= pts+100_000 {
					if err := e.PushAudio(testAAC(nextAAC)); err != nil {
						t.Fatal(err)
					}
					nextAAC += 64_000
				}
			}
			if err := e.Push(engineFrame(now, pts, uint64(n+1), n%5 == 0)); err != nil {
				t.Fatal(err)
			}
			if n == 20 {
				for _, pattern := range []string{"*.idx", "*.partial", "*.event", "*.mp4"} {
					names, err := filepath.Glob(filepath.Join(path, pattern))
					if err != nil || len(names) != 0 {
						t.Fatal("idle recorder created media", names, err)
					}
				}
			}
		}
		if err := e.Close(); err != nil {
			t.Fatal(err)
		}
		paths, err := filepath.Glob(filepath.Join(path, "*.idx"))
		if err != nil || len(paths) < 3 {
			t.Fatal("expected physical segments for two events", paths, err)
		}
		ids := map[string]bool{}
		var firstID string
		for n, path := range paths {
			idx, err := readIndexFile(path)
			if err != nil || !idx.Complete || idx.Audio != audio || idx.Mode != "events" {
				t.Fatal(idx.ID, err)
			}
			if n == 0 {
				if idx.CaptureStartUS != 2_500_000 {
					t.Fatalf("wrong pre-roll keyframe: %d", idx.CaptureStartUS)
				}
				firstID = idx.RecordingID
			}
			ids[idx.RecordingID] = true
			last := idx.CaptureStartUS + uint64(idx.EndUTCUS-idx.StartUTCUS)
			if idx.RecordingID == firstID && last > 5_100_000 {
				t.Fatalf("first event extended through inactivity: %d", last)
			}
			if idx.RecordingID != firstID && idx.CaptureStartUS < 6_200_000 {
				t.Fatal("second window includes idle gap")
			}
		}
		if len(ids) != 2 {
			t.Fatalf("expected two logical windows: %v", ids)
		}
	}
}

// TestEventZeroPreAndSegmentEnd 在非关键帧上触发，必须等合法恢复点；
// 关闭提前结束时还需到达所在物理段的目标边界。
func TestEventZeroPreAndSegmentEnd(t *testing.T) {
	opts := testOptions()
	opts.Mode = "events"
	opts.SegmentSeconds = 3
	path := t.TempDir()
	s := openTestStore(t, path, opts)
	s.detector = newTimeline(DetectionConfig{Enabled: true})
	s.detector.signals = &eventSignals{}
	keys := 0
	e := NewEngine(s, func() { keys++ })
	now := time.Now()
	for n := 0; n < 65; n++ {
		pts := uint64(1_000_000 + n*100_000)
		if n == 7 {
			s.detector.observe(pts, []detectBox{{target: 4}})
		}
		if err := e.Push(engineFrame(now, pts, uint64(n+1), n%5 == 0)); err != nil {
			t.Fatal(err)
		}
	}
	if err := e.Close(); err != nil {
		t.Fatal(err)
	}
	names, err := filepath.Glob(filepath.Join(path, "*.idx"))
	if err != nil || len(names) != 1 {
		t.Fatal(names, err)
	}
	idx, err := readIndexFile(names[0])
	if err != nil || keys == 0 || idx.CaptureStartUS != 2_000_000 || idx.EndUTCUS-idx.StartUTCUS != 3_000_000 {
		t.Fatalf("unexpected IDR/segment boundary: start=%d duration=%d requests=%d err=%v", idx.CaptureStartUS, idx.EndUTCUS-idx.StartUTCUS, keys, err)
	}
	// 瞬时移动先于 IDR，须保留真实的检测时间与身份；可回放范围单独从 IDR 开始。
	dir := newTestDirectory(t, path)
	defer dir.Close()
	reports := eventFiles(t, path, "*.event")
	if len(reports) != 1 {
		t.Fatal("missing event outbox", reports)
	}
	id := filepath.Base(reports[0])
	frozen, err := readReport(dir, strings.TrimSuffix(id, ".event"))
	requireEventOK(t, err)
	var msg indexEvent
	requireEventOK(t, json.Unmarshal(frozen.Packets[0], &msg))
	p := msg.Params
	hitUTC := utcMillis(now.UnixMicro() + 700000)
	if p.Start != hitUTC || len(p.Detections) != 1 || p.Detections[0].Start != hitUTC || p.Detections[0].Target != "motion" || len(p.Media) != 1 || len(p.Media[0].Ranges) != 1 || p.Media[0].Ranges[0].Start != utcMillis(now.UnixMicro()+1000000) {
		t.Fatal("logical trigger was lost or precedes playable media incorrectly", p)
	}
}

// TestEventPreRollBudget 使用大 GOP 检查整组淘汰，独立核对时间和数量上限。
func TestEventPreRollBudget(t *testing.T) {
	w := eventWindow{policy: EventOptions{PreRecordSec: 60}}
	for n := 1; n <= 5; n++ {
		if err := w.accept(nil, eventGOP{pts: uint64(n) * 1_000_000, bytes: eventPreBytes * 2 / 5}); err != nil {
			t.Fatal(err)
		}
	}
	if len(w.pre) != 2 || w.pre[0].pts != 4_000_000 || w.bytes > eventPreBytes {
		t.Fatal("pre-roll byte budget", w.bytes)
	}
	for n := 0; n < 300; n++ {
		if err := w.accept(nil, eventGOP{pts: 66_000_000 + uint64(n)*1000, bytes: 12}); err != nil {
			t.Fatal(err)
		}
	}
	if len(w.pre) != eventPreGroups || w.pre[0].pts < 66_000_000 {
		t.Fatal("pre-roll duration or group budget")
	}
}

// TestEventMinuteWithPreRoll 用原时间戳验证一分钟事件包含触发前五秒。
// 关闭提前结束后，即使只有一次命中，也要保存完整物理段。
func TestEventMinuteWithPreRoll(t *testing.T) {
	opts := testOptions()
	opts.Mode, opts.SegmentSeconds = "events", 60
	opts.Event = EventOptions{PreRecordSec: 5, PostRecordSec: 8, RetriggerSec: 30}
	path := t.TempDir()
	s := openTestStore(t, path, opts)
	s.detector = newTimeline(DetectionConfig{Enabled: true})
	s.detector.signals = &eventSignals{}
	e := NewEngine(s, nil)
	now := time.Now()
	for n := 0; n <= 610; n++ {
		pts := uint64(1_000_000 + n*100_000)
		if n == 50 {
			s.detector.observe(pts, []detectBox{{target: 4}})
		}
		if err := e.Push(engineFrame(now, pts, uint64(n+1), n%10 == 0)); err != nil {
			t.Fatal(err)
		}
	}
	requireEventOK(t, e.Close())
	files := eventFiles(t, path, "*.idx")
	if len(files) != 1 {
		t.Fatalf("want one event segment, got %d", len(files))
	}
	idx, err := readIndexFile(files[0])
	requireEventOK(t, err)
	if idx.CaptureStartUS != 1_000_000 || idx.EndUTCUS-idx.StartUTCUS != 60_000_000 || idx.Reason != "event_end" {
		t.Fatalf("wrong event boundary: start=%d, duration=%d, end reason=%q", idx.CaptureStartUS, idx.EndUTCUS-idx.StartUTCUS, idx.Reason)
	}
}

// TestEventReconfigureRetainsHistory 用同一排他目录从全时切到事件，再在活动窗口内切回。
// 交接必须提交旧模式、清空预录，并且不会把空场待命保存成全时录像。
func TestEventReconfigureRetainsHistory(t *testing.T) {
	path := t.TempDir()
	opts := testOptions()
	s := openTestStore(t, path, opts)
	now := time.Now()
	e := NewEngine(s, nil)
	if err := e.Push(engineFrame(now, 1_000_000, 1, true)); err != nil {
		t.Fatal(err)
	}
	if err := e.Finish("reconfigure"); err != nil {
		t.Fatal(err)
	}
	original := s.index.ID

	opts.Mode = "events"
	opts.Event = EventOptions{StopWhenInactive: true}
	job, err := NewRunnerWithStore(context.Background(), nil, opts, s)
	if err != nil {
		t.Fatal(err)
	}
	s = job.carriedStore
	s.detector = newTimeline(DetectionConfig{Enabled: true})
	s.detector.signals = &eventSignals{}
	e = NewEngine(s, nil)
	for n := 0; n <= 15; n++ {
		pts := uint64(2_000_000 + n*100_000)
		if n == 10 {
			s.detector.observe(pts, []detectBox{{target: 1}})
		}
		if err = e.Push(engineFrame(now, pts, uint64(n+1), n%5 == 0)); err != nil {
			t.Fatal(err)
		}
	}
	if err = e.Finish("reconfigure"); err != nil {
		t.Fatal(err)
	}
	eventFile := s.index.ID
	if eventFile == original || !s.index.Complete {
		t.Fatal("active event was not committed at handoff")
	}
	// 全时重新启动无需任何检测。先前事件和全时媒体在模式切回后均可独立查询。
	opts.Mode = "continuous"
	job, err = NewRunnerWithStore(context.Background(), nil, opts, s)
	if err != nil {
		t.Fatal(err)
	}
	e = NewEngine(job.carriedStore, nil)
	if err = e.Push(engineFrame(now, 4_000_000, 1, true)); err != nil {
		t.Fatal(err)
	}
	if err = e.Close(); err != nil {
		t.Fatal(err)
	}
	old, err := readIndexFile(filepath.Join(path, original+".idx"))
	if err != nil || !old.Complete || old.Mode != "continuous" {
		t.Fatal(old.ID, err)
	}
	event, err := readIndexFile(filepath.Join(path, eventFile+".idx"))
	if err != nil || !event.Complete || event.Mode != "events" {
		t.Fatal(event.ID, err)
	}
}

// TestEventBeforeFirstKeyFrame 输入只有 P 帧时能保存已确认的移动事实。
// 平台可以显示这次检测，但不能为缺少合法解码起点的媒体生成播放范围。
func TestEventBeforeFirstKeyFrame(t *testing.T) {
	path := t.TempDir()
	s := eventStore(t, path, new(Catalog))
	s.detector = newTimeline(DetectionConfig{Enabled: true})
	s.detector.signals = &eventSignals{}
	e := NewEngine(s, nil)
	now := time.Now()
	for n := 0; n < 6; n++ {
		pts := uint64(1_000_000 + n*100000)
		if n == 2 || n == 4 {
			s.detector.observe(pts, []detectBox{{target: 4}})
		}
		requireEventOK(t, e.Push(engineFrame(now, pts, uint64(n+1), false)))
	}
	requireEventOK(t, e.Close())
	names := eventFiles(t, path, "*.event")
	if len(names) != 1 || len(eventFiles(t, path, "*.mp4")) != 0 {
		t.Fatal("incorrect detection-only output", names)
	}
	dir := newTestDirectory(t, path)
	defer dir.Close()
	frozen, err := readReport(dir, strings.TrimSuffix(filepath.Base(names[0]), ".event"))
	requireEventOK(t, err)
	var msg indexEvent
	requireEventOK(t, json.Unmarshal(frozen.Packets[0], &msg))
	p := msg.Params
	if len(p.Media) != 0 || len(p.Detections) != 1 || p.Detections[0].Start != utcMillis(now.UnixMicro()+200000) || p.Detections[0].End != utcMillis(now.UnixMicro()+400000) {
		t.Fatal("wrong detection-only facts", p)
	}
}
