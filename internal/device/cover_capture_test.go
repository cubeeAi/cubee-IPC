package device

import (
	"context"
	"errors"
	"testing"

	"github.com/cubeeAi/cubee-IPC/internal/recording"
)

// TestEventCoverCaptureRetriesAndRebinds 模拟 SDK 首次失败以及 JPEG 跨切点返回。
// 同一张图在真实覆盖就绪前保持在内存，保存成功后同一事件的后续通知不再抓图。
func TestEventCoverCaptureRetriesAndRebinds(t *testing.T) {
	var c coverCapture
	ctx := context.Background()
	first := recording.Index{ID: "part1", RecordingID: "event1", Mode: "events"}
	second := recording.Index{ID: "part2", RecordingID: first.RecordingID, Mode: "events"}
	attempts, saved := 0, 0
	snapshot := func(context.Context) (uint64, []byte, error) {
		attempts++
		if attempts == 1 {
			return 0, nil, errors.New("SDK temporary failure")
		}
		return 42, []byte("same JPEG bytes"), nil
	}
	save := func(index recording.Index, pts uint64, data []byte) error {
		if index.RecordingID != first.RecordingID || pts != 42 || string(data) != "same JPEG bytes" {
			t.Fatalf("lost capture identity or payload: %s %d", index.RecordingID, pts)
		}
		if !index.Complete {
			return recording.ErrCoverWaitingCoverage
		}
		if index.ID == first.ID {
			return recording.ErrCoverAfterSegment
		}
		saved++
		return nil
	}
	for _, notice := range []recording.Index{first, {ID: first.ID, Mode: first.Mode, RecordingID: first.RecordingID, Complete: true}, second,
		{ID: second.ID, Mode: second.Mode, RecordingID: second.RecordingID, Complete: true}, {ID: "part3", Mode: second.Mode, RecordingID: second.RecordingID}} {
		if err := c.observe(ctx, notice, snapshot, save); err != nil {
			t.Fatal(err)
		}
	}
	if attempts != 2 || saved != 1 || c.jpeg != nil {
		t.Fatalf("attempts=%d, saves=%d, pending=%t", attempts, saved, c.jpeg != nil)
	}
}

// TestEventCoverCaptureRecoversAfterInputGap 让原图落入实际不可播缺口，再在活动段补抓。
// 下一事件也不能继承上一个已完成事件的封面。
func TestEventCoverCaptureRecoversAfterInputGap(t *testing.T) {
	var c coverCapture
	ctx := context.Background()
	attempts, saved := 0, 0
	snapshot := func(context.Context) (uint64, []byte, error) {
		attempts++
		return uint64(attempts), []byte("fixture"), nil
	}
	save := func(index recording.Index, pts uint64, data []byte) error {
		switch {
		case index.ID == "part1":
			return recording.ErrCoverAfterSegment
		case index.ID == "part2" && pts == 1:
			return recording.ErrCoverOutside
		default:
			saved++
			return nil
		}
	}
	for _, notice := range []recording.Index{{ID: "part1", RecordingID: "event1", Mode: "events"},
		{ID: "part2", RecordingID: "event1", Mode: "events"}, {ID: "part3", RecordingID: "event2", Mode: "events"}} {
		if err := c.observe(ctx, notice, snapshot, save); err != nil {
			t.Fatal(err)
		}
	}
	if attempts != 3 || saved != 2 {
		t.Fatalf("attempts=%d, saves=%d", attempts, saved)
	}
}

// TestEventCoverCaptureAttemptBudget 验证同一物理段的周期提交不会反复触发有问题的 SDK。
// 首段次数用尽以后，后继物理段仍可为同一事件抓到一张有效封面。
func TestEventCoverCaptureAttemptBudget(t *testing.T) {
	var c coverCapture
	ctx := context.Background()
	attempts := 0
	failed := errors.New("fixture SDK failure")
	snapshot := func(context.Context) (uint64, []byte, error) {
		attempts++
		if attempts <= 2 {
			return 0, nil, failed
		}
		return 42, []byte("fixture JPEG"), nil
	}
	first := recording.Index{ID: "old", Mode: "events", RecordingID: "same"}
	saved := ""
	save := func(index recording.Index, _ uint64, _ []byte) error {
		saved = index.ID
		return nil
	}
	if err := c.observe(ctx, first, snapshot, save); !errors.Is(err, failed) {
		t.Fatalf("expected original SDK failure, got %v", err)
	}
	if err := c.observe(ctx, first, snapshot, save); err != nil || attempts != 2 || saved != "" {
		t.Fatalf("unexpected extra attempt: attempts=%d saved=%s err=%v", attempts, saved, err)
	}
	second := recording.Index{ID: "new", Mode: "events", RecordingID: "same"}
	if err := c.observe(ctx, second, snapshot, save); err != nil || attempts != 3 || saved != second.ID {
		t.Fatalf("could not recover on next segment: attempts=%d saved=%s err=%v", attempts, saved, err)
	}
}
