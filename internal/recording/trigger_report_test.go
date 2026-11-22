package recording

import (
	"encoding/json"
	"errors"
	"os"
	"testing"
	"time"
)

// TestTriggerPrecedesMedia 验证在第一个可写 IDR 前已结束的规则与跨 IDR 过程。
// 通过真实 index、发件箱和独立回放读取器分别观察触发时间、媒体范围和起播结果。
func TestTriggerPrecedesMedia(t *testing.T) {
	path := t.TempDir()
	s := eventStore(t, path, new(Catalog))
	const pts = uint64(1000000) // 采集时钟与下面的 UTC 基准使用不同数量级。
	timeline := new(detectionTimeline)
	s.detector = timeline
	timeline.active[1] = detectionMark{ID: "visitor", Target: "person", First: pts, Last: pts} // 初次观察只有一个点，尚无媒体分片。
	id, err := s.BeginEventAt(pts, MinUTCUS)                                                   // 输入为发生时刻，不能使用首个 IDR 的到达时间。
	requireEventOK(t, err)
	// 首次触发和瞬时越线使用检测端的原 ID，下一次观察延长同一个在场过程。
	const delta = 300000
	timeline.active[1].Last = pts + delta // 三百毫秒后同一个目标仍处于活动状态。
	timeline.facts = []detectionMark{{ID: "cross", Target: "person", Behavior: "lineCrossing", Rule: "door", First: pts + delta, Last: pts + delta}}
	again, err := s.BeginEventAt(pts+delta, MinUTCUS+delta) // 第二次调用应将规则与原目标合并进同一标记。
	if err != nil || again != id {
		t.Fatal("trigger changed event identity", again, err)
	}
	// 拿走内存历史，确保报告依赖已经持久化的触发和媒体事实。
	s.detector = nil
	writeEventGOP(t, s, MinUTCUS, 1000000)                                                   // 首个可恢复 GOP 特意比触发晚一秒。
	s.index.Marks = []detectionMark{{ID: "visitor", Target: "person", First: 0, Last: 4000}} // 模拟同一目标在物理段内留下的裁剪事实。
	requireEventOK(t, s.checkpoint())                                                        // 故障后只能从这个检查点恢复尾段。
	last := s.index.ID
	s.failed = true // 模拟 IDR 已提交和事件收口之间进程消失。
	requireEventOK(t, s.Close())
	s = eventStore(t, path, new(Catalog)) // 重新创建 Catalog，排除内存缓存参与断言。
	defer s.Close()
	report, err := readReport(s.dir, last) // 正式解码器会核对信封、包数和时间区间。
	if err != nil || report.RecordingID != id || len(report.Packets) != 1 {
		t.Fatal(report, err)
	}
	var event indexEvent
	requireEventOK(t, json.Unmarshal(report.Packets[0], &event))
	p := event.Params
	if p.Start != utcMillis(MinUTCUS) || p.End != utcMillis(MinUTCUS+2000000) || len(p.Media) != 1 || len(p.Media[0].Ranges) != 1 ||
		p.Media[0].Ranges[0] != (coverage{utcMillis(MinUTCUS + 1000000), utcMillis(MinUTCUS + 2000000)}) { // 来源范围只包含最后一秒。
		t.Fatal(p)
	}
	expect := []detectionEvent{{"cross", "person", "lineCrossing", utcMillis(MinUTCUS + delta), utcMillis(MinUTCUS + delta), "door"}, // 越线起止相等，目标跨过首个媒体边界后仍只有一条。
		{"visitor", "person", "", utcMillis(MinUTCUS), utcMillis(MinUTCUS + 1004000), ""}}
	if len(p.Detections) != len(expect) || p.Detections[0] != expect[0] || p.Detections[1] != expect[1] {
		t.Fatal(p.Detections)
	}
	// 在逻辑起点可以查到检测，但播放仅允许命中真实分片。
	_, err = openPlayback(t.Context(), newTestDirectory(t, path), id, time.UnixMicro(MinUTCUS), time.Time{})
	if PlaybackCode(err) != "RANGE_UNAVAILABLE" { // 事件存在，缺的是这一时刻的媒体。
		t.Fatal(err)
	}
	reader, err := openPlayback(t.Context(), newTestDirectory(t, path), id, time.UnixMicro(MinUTCUS+1000000), time.Time{}) // 同一身份在真正的 IDR 处可以回放。
	requireEventOK(t, err)
	requireEventOK(t, reader.Close())
}

// failTriggerClose 模拟 report 已同步，但活动标记尚未成功发布为完成标记。
type failTriggerClose struct{ directory }

func (d failTriggerClose) Rename(a, b string, replace bool) error {
	if a == activeEventFile && b == lastEventFile { // 注入点在发件箱提交之后、完成身份发布之前。
		return errors.New("injected event close failure")
	}
	return d.directory.Rename(a, b, replace) // 其他文件操作都走真实临时目录。
}

// TestTriggerOnlyOutboxRecovery 不提供媒体，触发本身是一个零时长点事件。
// 在接收、冻结和 PUBACK 三个阶段重新打开磁盘，检查消息身份、进度与回收。
func TestTriggerOnlyOutboxRecovery(t *testing.T) {
	path := t.TempDir()
	s := eventStore(t, path, new(Catalog))
	s.detector = new(detectionTimeline)
	s.detector.facts = []detectionMark{{ID: "line", Target: "pet", Behavior: "lineCrossing", Rule: "door", First: 50, Last: 50}} // 不启动媒体写入器，瞬时规则是唯一允许上报的事实。
	id, err := s.BeginEventAt(50, MinUTCUS)
	requireEventOK(t, err)
	s.dir = failTriggerClose{s.dir} // 使用同一底层目录句柄，只有收口改名失败。
	if err = s.EndEvent("no_idr"); err == nil {
		t.Fatal("fault did not interrupt close")
	}
	// 未发布的纯检测事件不能被提早 ACK、清理后再因恢复重建。
	batch, _, err := s.catalog.scanReports(t.Context(), s.dir, "") // 读取正常发送者所用的分页枚举结果。
	if err != nil || len(batch) != 0 {
		t.Fatal(batch, err)
	}
	before, err := readReport(s.dir, id) // 冻结条目此时在卡上，仅暂缓派发。
	requireEventOK(t, err)
	requireEventOK(t, s.Close())
	s = eventStore(t, path, new(Catalog)) // 重开时必须以同一业务身份补完收口。
	batch, _, err = s.catalog.scanReports(t.Context(), s.dir, "")
	if err != nil || len(batch) != 1 || batch[0].FileID != id || !sameReportPackets(batch[0].Packets, before.Packets) { // 完整比较消息字节，包括初始业务时间戳。
		t.Fatal(batch, err)
	}
	var event indexEvent
	requireEventOK(t, json.Unmarshal(batch[0].Packets[0], &event))
	p := event.Params
	if p.Mode != "events" || p.RecordingID != id || p.Start != utcMillis(MinUTCUS) || p.End != p.Start || p.Media == nil || len(p.Media) != 0 || // 验证空数组的编码以及零长度的逻辑时间。
		len(p.Detections) != 1 || p.Detections[0].Start != p.Start || p.Detections[0].End != p.End {
		t.Fatal(p)
	}
	if len(eventFiles(t, path, "*.idx"))+len(eventFiles(t, path, "*.mp4")) != 0 { // 纯检测不能产生看似可寻址的索引或视频文件。
		t.Fatal("detection manufactured media")
	}
	_, err = openPlayback(t.Context(), newTestDirectory(t, path), id, time.UnixMicro(MinUTCUS), time.Time{})
	if PlaybackCode(err) != "RECORDING_NOT_FOUND" { // 查询须报告无可播录像。
		t.Fatal(err)
	}
	requireEventOK(t, markReportSent(s.dir, id, 1)) // 从真实发送者相同的入口写 ACK 进度。
	requireEventOK(t, s.Close())
	s = eventStore(t, path, new(Catalog))
	batch, _, err = s.catalog.scanReports(t.Context(), s.dir, "") // 再开卡后只做已确认条目的回收。
	if err != nil || len(batch) != 0 {
		t.Fatal("resubmitted confirmed detection", err)
	}
	for _, suffix := range []string{".sent", ".event"} { // 没有媒体索引需要保护这份确认进度。
		if _, err = s.dir.Open(id+suffix, false); !errors.Is(err, os.ErrNotExist) {
			t.Fatal(suffix, err)
		}
	}
	requireEventOK(t, s.Close())
}

// TestTriggerWithPreRoll 保留早于真实触发的已写预录，逻辑起点由两条事实中的较早者决定。
func TestTriggerWithPreRoll(t *testing.T) {
	path := t.TempDir()
	s := eventStore(t, path, new(Catalog))
	s.detector = new(detectionTimeline)
	s.detector.active[1] = detectionMark{ID: "pre", Target: "person", First: 1100000, Last: 1100000} // 预录样本比这次确认提前 100 毫秒。
	_, err := s.BeginEventAt(1100000, MinUTCUS+100000)
	requireEventOK(t, err)
	s.detector = nil // 媒体段不能重新从检测器采集同一事实。
	writeEventGOP(t, s, MinUTCUS, 0)
	last := s.index.ID
	requireEventOK(t, s.EndEvent("inactive"))
	saved, err := readReport(s.dir, last) // 只有事件统一收口后才从冻结文件读取结果。
	requireEventOK(t, err)
	var event indexEvent
	requireEventOK(t, json.Unmarshal(saved.Packets[0], &event))
	p := event.Params
	if p.Start != utcMillis(MinUTCUS) || p.Media[0].Ranges[0].Start != p.Start || p.Detections[0].Start != utcMillis(MinUTCUS+100000) { // 逻辑起点与媒体起点重合，检测保留自己的起点。
		t.Fatal(p)
	}
	requireEventOK(t, s.Close())
}
