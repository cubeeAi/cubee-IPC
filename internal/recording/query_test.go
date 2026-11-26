// 本文件直接调用 CLI 使用的查询逻辑，在真实临时目录检查索引与媒体 I/O 次数。
// 夹具使用 Store 提交的索引和合成 GOP，覆盖分页、循环回收竞争及活动片段边界。
package recording

import (
	"context"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"testing"
	"time"
)

// queryTestDirectory 使用真实临时文件，统计每次页查询和定位的目录与媒体 I/O。
// 逆序返回目录名以模拟 FAT 目录项顺序与录像时间顺序不一致。
type queryTestDirectory struct {
	countingDirectory     // 复用 Catalog 测试的正式索引打开计数。
	mediaOpens        int // 包括失败的 MP4 打开与随后对 partial 的查找。
}

// Names 保留原枚举次数，在交给查询前打乱它可观察到的时间顺序。
func (d *queryTestDirectory) Names(fn func(string) error) error {
	var names []string // 只重排名称，后续所有文件访问仍转发给同一个临时目录。
	if err := d.countingDirectory.Names(func(name string) error {
		names = append(names, name)
		return nil
	}); err != nil {
		return err
	}
	// 从最新文件开始返回名称，确保查询先排序才能按最早 ID 兑现读写预算。
	for _, name := range slices.Backward(names) {
		if err := fn(name); err != nil {
			return err
		}
	}
	return nil
}

// Open 同时统计 MP4 和 partial 的打开尝试，并复现生产目录包装文件系统错误的行为。
func (d *queryTestDirectory) Open(name string, create bool) (*os.File, error) {
	switch filepath.Ext(name) {
	case ".mp4", ".partial":
		d.mediaOpens++
	}
	file, err := d.countingDirectory.Open(name, create)
	if err != nil {
		return nil, fmt.Errorf("open recording file: %w", err) // 真实块设备目录同样包装 ENOENT。
	}
	return file, nil
}

// TestLocalQueryMixedRecordingModes 用真实 Store 生成全时录像和跨物理段的事件录像。
// 分页只验证本页及后续一条，定位跳过索引时间范围外的文件，事件间隙保留为空。
// 如先审查整卡再返回一页，结果仍可能正确，因此同时断言打开次数。
func TestLocalQueryMixedRecordingModes(t *testing.T) {
	path := t.TempDir()
	base := int64(MinUTCUS + 2*MaxIndexDurationUS) // 下界前仍有合法的历史时间，可覆盖极限时长预筛。
	continuous := openTestStore(t, path, testOptions())
	// 每秒一个 GOP，加上测试配置的一秒段长，固定产生三个完整文件。
	for _, offset := range []uint64{0, 1_000_000, 2_000_000} {
		writeEventGOP(t, continuous, base, offset)
	}
	requireEventOK(t, continuous.Close()) // 同一卡切换模式，保留之前已完成的物理段。

	eventStart := base + 2*MaxIndexDurationUS // 让全时段完全位于查询事件的保守候选窗之外。
	events := eventStore(t, path, nil)        // 独立打开写者，确认本地查询不依赖进程内的事件目录。
	_, err := events.BeginEvent()             // 两个物理段共用同一逻辑身份，列表仍按物理段返回。
	requireEventOK(t, err)
	writeEventGOP(t, events, eventStart, 0)
	writeEventGOP(t, events, eventStart, 3_000_000) // 同一事件包含两段，中间没有采集覆盖。
	requireEventOK(t, events.EndEvent("inactive"))  // 按生产方式完成整个逻辑事件，保留两份物理索引。
	requireEventOK(t, events.Close())               // 测分页时两种模式都只留下正式索引与已完成媒体。
	end := eventStart + 4_000_000                   // 查询右端点为第二个事件 GOP 的实际结束时刻。

	// 两端放置不可解析的索引。只要文件名已证明无交集，查询就不应打开它们。
	// 即使最早的候选覆盖最大段长，它也只能在左端点结束。另一条正好在右端点开始。
	for _, start := range []int64{base - MaxIndexDurationUS, end} {
		name := fmt.Sprintf("rec-%020d-0000000000000001.idx", start)
		requireEventOK(t, os.WriteFile(filepath.Join(path, name), []byte("invalid index outside query"), 0600))
	}
	dir := newTestDirectory(t, path)
	defer dir.Close() // 保留固定的目录代际，计数只涵盖每次查询自身的媒体访问。
	wantStarts := []int64{base, base + 1_000_000, base + 2_000_000, eventStart, eventStart + 3_000_000}
	const limit = 2 // 三页依次覆盖纯全时、两种模式混合、纯事件。
	cursor := ""
	var clips []Clip // 保留各页真实物理 ID，后续按时间定位必须与列表对应。
	for offset := 0; offset < len(wantStarts); offset += limit {
		d := &queryTestDirectory{countingDirectory: countingDirectory{directory: dir}} // 每页独立计数，排除之前打开的文件。
		page, err := query(t.Context(), d, base, end, limit, cursor)
		requireEventOK(t, err)
		wantCount := min(limit, len(wantStarts)-offset)
		wantOpened := min(limit+1, len(wantStarts)-offset) // 多出的索引也要检查媒体，才足以发布游标。
		// 宽范围仍可能有历史候选，但每页只需读到一条有效后续记录。
		if len(page.Clips) != wantCount || d.indexes != wantOpened || d.mediaOpens != wantOpened || d.lists != 1 {
			t.Fatalf("offset=%d clips=%d indexes=%d media=%d scans=%d", offset, len(page.Clips), d.indexes, d.mediaOpens, d.lists)
		}
		cursor = page.NextCursor // 游标由返回的最后一段给出，后续一条仍要留给下一页。
		if offset+wantCount < len(wantStarts) && cursor != page.Clips[wantCount-1].ID ||
			offset+wantCount == len(wantStarts) && cursor != "" {
			t.Fatalf("unexpected cursor at offset %d: %q", offset, cursor)
		}
		clips = append(clips, page.Clips...)
	}
	// 校验完整结果顺序，防止只验证页数却遗漏同卡上的某种模式。
	for i, clip := range clips {
		mode := "continuous" // 前三条来自切换到事件模式前的全时历史。
		if i >= 3 {
			mode = "events"
		}
		// 此批录像均已结束，不能将今天的模式套到旧文件或隐去 Complete。
		if clip.StartUTCUS != wantStarts[i] || clip.Mode != mode || !clip.Complete ||
			(i > 0 && clip.ID <= clips[i-1].ID) {
			t.Fatalf("unexpected clip %d: %+v", i, clip)
		}
	}

	// 窄查询只解码事件的两份索引，前面的全时历史不进入候选窗口。
	d := &queryTestDirectory{countingDirectory: countingDirectory{directory: dir}}
	page, err := query(t.Context(), d, eventStart, end, 128, "") // 给足页大小，读量只能靠时间预筛下降。
	if err != nil || !slices.Equal(page.Clips, clips[3:]) || d.indexes != 2 || d.mediaOpens != 2 {
		t.Fatalf("event-only page %+v, indexes=%d media=%d err=%v", page, d.indexes, d.mediaOpens, err)
	}
	// 从全时首段及事件的两个物理段分别定位，命中的索引无需二次解码。
	for _, i := range []int{0, 3, 4} {
		d := &queryTestDirectory{countingDirectory: countingDirectory{directory: dir}}
		clip := clips[i]
		target := clip.StartUTCUS + 500_000 // 向 GOP 中间发请求，断言返回准确的原请求与 IDR 起点。
		got, err := locate(t.Context(), d, target)
		wantIndexes := 1
		if i == 4 { // 定位第二个物理段也要校验较早段的真实结束时间。
			wantIndexes = 2 // 事件首段仍在候选时间窗内，实际结束早于目标。
		}
		// 重读目标索引或扫描多次目录都属于定位路径退化，即使返回值正确也应失败。
		if err != nil || got.ID != clip.ID || got.PartUTCUS != clip.StartUTCUS || got.TargetUTCUS != target ||
			d.lists != 1 || d.indexes != wantIndexes || d.mediaOpens != 1 {
			t.Fatalf("seek %s: %+v scans=%d indexes=%d media=%d err=%v", clip.Mode, got, d.lists, d.indexes, d.mediaOpens, err)
		}
	}
	// 第一个事件 GOP 在此微秒结束，后一个物理段尚未开始。
	d = &queryTestDirectory{countingDirectory: countingDirectory{directory: dir}}
	if _, err = locate(t.Context(), d, eventStart+1_000_000); err == nil || d.mediaOpens != 0 {
		t.Fatalf("event gap: media=%d err=%v", d.mediaOpens, err)
	}

	// 索引仍在而媒体已被移除时，游标基于下一条可用录像，且还能识别后面有下一页。
	requireEventOK(t, os.Remove(filepath.Join(path, clips[0].ID+".mp4"))) // 只删除该用例生成的媒体，保留原索引模拟竞争。
	d = &queryTestDirectory{countingDirectory: countingDirectory{directory: dir}}
	page, err = query(t.Context(), d, base, end, 1, "") // 找到第一个可用条目后仍须验证一条后续记录。
	if err != nil || !slices.Equal(page.Clips, clips[1:2]) || page.NextCursor != clips[1].ID {
		t.Fatalf("pagination after missing media: %+v %v", page, err)
	}
}

// TestLocalQueryActiveCommittedPrefix 覆盖两种模式下未完成的 partial 查询。
// 存在活动文件、旧索引和新追加数据时，查询范围仍以最后一次提交为准。
// 本地查询对活动事件按物理提交查看，远程回放的事件收口由另外的测试验证。
func TestLocalQueryActiveCommittedPrefix(t *testing.T) {
	for _, mode := range []string{"continuous", "events"} {
		t.Run(mode, func(t *testing.T) {
			path := t.TempDir()
			options := testOptions() // 与实际写入共用配额、边界检查和文件同步逻辑。
			// 段长确保三次写入共享同一个文件。延长检查点节拍，便于明确控制可见边界。
			options.Mode, options.SegmentSeconds, options.SyncInterval = mode, 60, 30*time.Second
			store := openTestStore(t, path, options)
			t.Cleanup(func() { requireEventOK(t, store.Close()) }) // 断言失败也释放写锁，临时目录交由测试框架清理。
			if mode == "events" {
				_, err := store.BeginEvent() // 生产事件写入要求活动业务身份，即使尚未写入第一个物理段。
				requireEventOK(t, err)
			}
			base := MinUTCUS // 最早合法 UTC 仍须能够命中，防止时间下界裁剪误排除首段。
			writeEventGOP(t, store, base, 0)
			writeEventGOP(t, store, base, 2_000_000)
			requireEventOK(t, store.checkpoint())    // 提交两个 GOP，第一段结束后留下文件内缺口。
			writeEventGOP(t, store, base, 4_000_000) // 媒体已追加，正式索引还只公开前两个 GOP。

			dir := newTestDirectory(t, path) // 用独立的读句柄查看磁盘提交，不能读取 Store 的活动内存。
			defer dir.Close()
			d := &queryTestDirectory{countingDirectory: countingDirectory{directory: dir}}
			page, err := query(t.Context(), d, base, base+5_000_000, 128, "") // 查询时间覆盖已写但未提交的尾帧。
			// 两次媒体打开依次验证最终名查找和 partial 回退，覆盖生产的错误包装。
			if err != nil || len(page.Clips) != 1 || page.Clips[0].Mode != mode || page.Clips[0].Complete ||
				page.Clips[0].EndUTCUS != base+3_000_000 || d.mediaOpens != 2 {
				t.Fatalf("active page %+v, media=%d err=%v", page, d.mediaOpens, err)
			}
			d = &queryTestDirectory{countingDirectory: countingDirectory{directory: dir}}
			got, err := locate(t.Context(), d, base+2_000_000) // 左闭边界正好是第二个有效 GOP 的首帧。
			if err != nil || got.ID != page.Clips[0].ID || got.PartUTCUS != base+2_000_000 || d.indexes != 1 || d.mediaOpens != 2 {
				t.Fatalf("active seek: %+v indexes=%d media=%d err=%v", got, d.indexes, d.mediaOpens, err)
			}
			// 左闭右开的第一个 GOP 尾点和未提交的新 GOP 都不能定位到媒体。
			for _, target := range []int64{base + 1_000_000, base + 4_000_000} {
				d := &queryTestDirectory{countingDirectory: countingDirectory{directory: dir}}
				if _, err := locate(t.Context(), d, target); err == nil || d.mediaOpens != 0 {
					t.Fatalf("unavailable target=%d media=%d err=%v", target, d.mediaOpens, err)
				}
			}
			// 取消必须与无可播范围区分，调用方才能识别操作被中止。
			child, cancel := context.WithCancel(t.Context())
			cancel() // 在枚举前取消，即使实际存在目标录像也应返回 context.Canceled。
			if _, err := locate(child, d, base); !errors.Is(err, context.Canceled) {
				t.Fatalf("canceled seek: %v", err)
			}
		})
	}
}
