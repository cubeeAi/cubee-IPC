package recording

import (
	"encoding/json"
	"fmt"
	"testing"
)

// TestActiveEventRecyclesOldestMedia 覆盖活动事件超过整卡录像配额的正常收口与重启恢复。
// 首三秒的视频被淘汰，五次独立检测仍在同一报告；查询只能定位剩下的两秒。
func TestActiveEventRecyclesOldestMedia(t *testing.T) {
	for _, crash := range []bool{false, true} {
		t.Run(fmt.Sprintf("restart=%t", crash), func(t *testing.T) {
			path := t.TempDir()
			opts := testOptions()
			opts.Mode, opts.MaxSegments = "events", 2
			s := openTestStore(t, path, opts)
			id, err := s.BeginEvent()
			requireEventOK(t, err)
			for n := 0; n < 5; n++ {
				writeEventGOP(t, s, MinUTCUS, uint64(n)*1_000_000)
				s.index.Marks = []detectionMark{{ID: fmt.Sprintf("hit-%d", n), Target: "motion", Last: 100000}}
			}
			// 索引即将因回收退出可播目录，事实文件独立于保留的媒体数量。
			if len(eventFiles(t, path, "*"+eventFactsSuffix)) != 3 {
				t.Fatal("old members were pinned or facts lost")
			}
			requireEventOK(t, s.Finish("split"))
			if crash {
				s.failed = true // 只关闭句柄，模拟标记和退休索引持久化后发生掉电。
				requireEventOK(t, s.Close())
				s = openTestStore(t, path, opts)
			} else {
				requireEventOK(t, s.EndEvent("inactive"))
			}
			if len(s.history) != 2 || len(s.retired) != 0 || len(eventFiles(t, path, "*"+eventFactsSuffix)) != 0 {
				t.Fatal("incorrect retained recording set")
			}
			out, err := readReport(s.dir, s.history[1].id)
			requireEventOK(t, err)
			var msg indexEvent
			requireEventOK(t, json.Unmarshal(out.Packets[0], &msg))
			p := msg.Params
			if p.RecordingID != id || p.Start != utcMillis(MinUTCUS) || p.End != utcMillis(MinUTCUS+5_000_000) || len(p.Detections) != 5 || len(p.Media) != 1 || len(p.Media[0].Ranges) != 1 || p.Media[0].Ranges[0].Start != utcMillis(MinUTCUS+3_000_000) {
				t.Fatal("lost detection or advertised deleted video", p)
			}
			requireEventOK(t, s.Close())
		})
	}
}
