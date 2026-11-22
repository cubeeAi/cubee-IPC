package recording

import (
	"bytes"
	"context"
	"errors"
	"image"
	"image/jpeg"
	"os"
	"path/filepath"
	"testing"
)

// TestEventCoverFollowsCommittedSegment 复现截图在切点右侧、而封面通知来自上一段。
// 正常切段和输入中断分别验证，共用逻辑身份，但必须选中覆盖图片 PTS 的物理文件。
func TestEventCoverFollowsCommittedSegment(t *testing.T) {
	for _, split := range []struct {
		reason string
		start  uint64
	}{
		{"split", 2_000_000},
		{"input_gap", 2_400_000},
	} {
		t.Run(split.reason, func(t *testing.T) {
			path := t.TempDir()
			catalog := new(Catalog)
			s := eventStore(t, path, catalog)
			defer s.Close()
			_, err := s.BeginEvent()
			requireEventOK(t, err)
			requireEventOK(t, s.BeginGOP(testInit(t), 1_000_000, MinUTCUS))
			first := s.index
			var jpegData bytes.Buffer
			requireEventOK(t, jpeg.Encode(&jpegData, image.NewGray(image.Rect(0, 0, 8, 8)), nil))
			pts := split.start // 精确落在第二段首帧，第一段右边界不得包括它。
			if err := catalog.saveCover(s.dir, first, pts, jpegData.Bytes()); !errors.Is(err, ErrCoverWaitingCoverage) {
				t.Fatalf("new recording returned %v", err)
			}
			writeEventGOP(t, s, MinUTCUS, 0)
			requireEventOK(t, s.Finish(split.reason))
			if err := catalog.saveCover(s.dir, first, pts, jpegData.Bytes()); !errors.Is(err, ErrCoverAfterSegment) {
				t.Fatalf("finished recording returned %v", err)
			}
			offset := split.start - 1_000_000
			requireEventOK(t, s.BeginGOP(testInit(t), split.start, MinUTCUS+int64(offset)))
			second := s.index
			if first.RecordingID != second.RecordingID || first.ID == second.ID {
				t.Fatal("expected two physical files in the same event")
			}
			if split.reason == "input_gap" {
				// 间断前后的真实时间不能填满中间缺口。
				if err := catalog.saveCover(s.dir, second, pts-1, jpegData.Bytes()); !errors.Is(err, ErrCoverOutside) {
					t.Fatalf("gap frame returned %v", err)
				}
			}
			if err := catalog.saveCover(s.dir, second, pts, jpegData.Bytes()); !errors.Is(err, ErrCoverWaitingCoverage) {
				t.Fatalf("empty next segment returned %v", err)
			}
			writeEventGOP(t, s, MinUTCUS, offset)
			requireEventOK(t, s.EndEvent("event_end"))
			requireEventOK(t, catalog.saveCover(s.dir, second, pts, jpegData.Bytes()))
			if _, err := os.Stat(filepath.Join(path, first.ID+".jpg")); !errors.Is(err, os.ErrNotExist) {
				t.Fatalf("wrong member has a picture: %v", err)
			}
			batch, err := catalog.covers.poll(context.Background(), s.dir)
			requireEventOK(t, err)
			if len(batch) != 1 || batch[0].FileID != second.ID || batch[0].State.RecordingID != second.RecordingID || batch[0].State.PTS != pts {
				t.Fatalf("wrong upload candidate: %+v", batch)
			}
		})
	}
}

// TestEventCoverNoticeKeepsLaterMembers 防止首段通知直接耗尽整条事件的抓图机会。
func TestEventCoverNoticeKeepsLaterMembers(t *testing.T) {
	older := Index{ID: "older", Mode: "events", InitBytes: 100, StartUTCUS: MinUTCUS}
	const clip = 2
	now := MinUTCUS + 3_000_000
	if wantsCoverNotice(older, "", clip, now) {
		t.Fatal("expired pre-record member requested new capture")
	}
	old := Index{ID: "first", Mode: "events", InitBytes: 100, StartUTCUS: now}
	next := Index{ID: "next", Mode: "events", InitBytes: 100, StartUTCUS: now + 2_000_000}
	old.Complete = true
	if !wantsCoverNotice(old, old.ID, clip, next.StartUTCUS) || !wantsCoverNotice(next, old.ID, clip, next.StartUTCUS) {
		t.Fatal("lost commit or replacement segment notice")
	}
	next.Mode = "continuous"
	if !wantsCoverNotice(next, old.ID, clip, now) || wantsCoverNotice(next, next.ID, clip, now) {
		t.Fatal("continuous recording must keep one notice per file")
	}
}
