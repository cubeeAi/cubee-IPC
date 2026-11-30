package recording

import (
	"context"
	"errors"
	"iter"
	"maps"
	"slices"

	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// eventIndexes 在目录写锁保护下遍历已冻结的成员。每次读一份索引，避免常驻整卡分片表。
// 读错误单独交还给调用者，缺失成员不能变成一个看似正常的短报告。
func (s *Store) eventIndexes(ctx context.Context, parts []eventPart) iter.Seq2[Index, error] {
	return func(yield func(Index, error) bool) {
		for i, p := range parts { // parts 由当前写者从固定挂载的历史摘要中选出。
			if ctx != nil && ctx.Err() != nil { // 冷启动可能被停录打断，取消后不发布半份事实。
				yield(Index{}, ctx.Err())
				return
			}
			var index Index
			var err error
			if p.retired {
				index, _, err = archivedIndex(s.dir, p.id)
				// 仍可上报真实检测和逻辑时间，已删除的媒体必须从可播区间中排除。
				index.Fragments = nil
			} else {
				index, err = readIndex(s.dir, p.id)
			}
			if err == nil && (!index.Complete || index.Mode != "events" || index.RecordingID != s.eventID ||
				index.StartUTCUS != p.start || index.EndUTCUS != p.end || index.VideoCodec != p.codec || index.VolumeID != p.volumeID || i > 0 && parts[i-1].end-p.start >= 1000) { // 回拨达到协议时间精度后不能用同一 UTC 轴解释两段。
				err = errors.New("inconsistent event recording segment")
			}
			if !yield(index, err) || err != nil { // 消费者停止时不再打开下一份索引。
				return
			}
		}
	}
}

// eventRanges 按真实 UTC 微秒合并相邻 GOP，包括跨文件的亚毫秒取整尾差。
// 遇到缺口就交付前一个范围，长事件也只需保存一对当前边界。
func eventRanges(indexes iter.Seq2[Index, error]) iter.Seq2[coverage, error] {
	return func(yield func(coverage, error) bool) {
		var start, end int64              // UTC 范围只包含正值，零用作尚未见到 GOP 的状态。
		for index, err := range indexes { // 各文件已按 UTC 排序，流式处理无需全局排序片段。
			if err != nil {
				yield(coverage{}, err)
				return
			}
			for _, f := range index.Fragments {
				a, b := index.StartUTCUS+int64(f.StartUS), index.StartUTCUS+int64(f.EndUS) // 段内微秒偏移只对本文件的锚点有意义。
				if end != 0 && !ContinuousCoverage(end, a) {                               // 采用与回放相同的连续性判定。
					if !yield(coverage{utcMillis(start), utcMillis(end)}, nil) { // 完成合并后才转协议毫秒，舍入不参与判断。
						return
					}
					start = a // 下一段覆盖的起点不能回填到缺口之前。
				}
				if end == 0 {
					start = a
				}
				end = max(end, b) // 容忍采样时长的量化重叠，覆盖右边界不能倒退。
			}
		}
		if end != 0 { // 空索引序列不会产生伪造的零长度来源。
			yield(coverage{utcMillis(start), utcMillis(end)}, nil)
		}
	}
}

// eventMarks 合并同一检测过程的最早、最晚事实，并按稳定 ID 顺序输出。
// 检测横跨任意多个文件时仍只报告一次；排序不依赖目录枚举或 map 迭代顺序。
// 每页最多保留两段索引预算的 ID，超过预算改为再扫本事件，避免密集检测耗尽设备内存。
func eventMarks(indexes iter.Seq2[Index, error]) iter.Seq2[detectionEvent, error] {
	return func(yield func(detectionEvent, error) bool) {
		const pageSize = 512 // 一次排序的工作集随页大小确定，与录像时长无关。
		var after string     // 严格下界，已经输出的检测不会在下一轮重发。
		for {
			marks := make(map[string]detectionEvent) // 跨文件聚合当前页的出现事实。
			var ceiling string                       // 裁剪之前没有字典序上界。
			for index, err := range indexes {
				if err != nil {
					yield(detectionEvent{}, err)
					return
				}
				for _, m := range index.Marks {
					// 截去本页不可能入选的 ID，下一页会从原始资料重新合并它的所有出现。
					if m.ID <= after || ceiling != "" && m.ID > ceiling { // 多页重扫读取同一批持写锁保护的索引。
						continue
					}
					first, last := utcMillis(index.StartUTCUS+int64(m.First)), utcMillis(index.StartUTCUS+int64(m.Last)) // 固定宽度的 UTC 毫秒文本可按字典序比较。
					mark, ok := marks[m.ID]
					if ok {
						if mark.Target != m.Target || mark.Behavior != m.Behavior || mark.Rule != m.Rule { // 同一检测身份的类别和规则不可在后续段改写。
							yield(detectionEvent{}, errors.New("inconsistent event detection identity"))
							return
						}
						mark.Start, mark.End = min(mark.Start, first), max(mark.End, last) // 采集时间可能跨过媒体缺口，检测边界单独合并。
					} else {
						mark = detectionEvent{m.ID, m.Target, m.Behavior, first, last, m.Rule} // 首次见到的非空检测 ID 决定去重键。
					}
					marks[m.ID] = mark
					if len(marks) == 2*pageSize { // 批量裁剪而非每遇到一个新键就排序。
						keys := slices.Sorted(maps.Keys(marks))
						ceiling = keys[pageSize-1] // 一页已能容纳的最大 ID 只会下降。
						for _, id := range keys[pageSize:] {
							delete(marks, id) // 丢弃的是本轮缓存，磁盘事实仍可在下一轮读到。
						}
					}
				}
			}
			keys := slices.Sorted(maps.Keys(marks)) // 遍历顺序不依赖随机的 Go map 次序。
			page := keys[:min(len(keys), pageSize)] // 最后不足一页时只取实际存在的键。
			for _, id := range page {
				if !yield(marks[id], nil) { // 允许下游在任意包边界停止拉取。
					return
				}
			}
			if ceiling == "" && len(keys) <= pageSize { // 恰好一整页且从未裁剪时不必进行空扫描。
				return
			}
			after = page[len(page)-1] // 严格推进到已交付的最后一个 ID。
		}
	}
}

// eventPages 同步拉取独立分页的覆盖与检测。任一路先读尽后，另一方可继续输出。
// 读盘错误立即停止全部迭代器；仅消费前缀的调用方也会按 defer 释放协程。
func (s *Store) eventPages(ctx context.Context, parts []eventPart) iter.Seq2[indexParams, error] {
	return func(yield func(indexParams, error) bool) {
		// 同一逻辑录像的本地来源只能含一种编码。缺省值保留给历史冻结报文。
		var codec media.VideoCodec
		var volumeID string
		for i, part := range parts {
			if i == 0 {
				codec, volumeID = part.codec, part.volumeID
			} else if effectiveVideoCodec(codec) != effectiveVideoCodec(part.codec) {
				yield(indexParams{}, errors.New("event contains mixed video codecs"))
				return
			}
			// 只有所有成员的原始归属一致才声明卷，未知成员不能用现挂载卷补齐。
			if part.volumeID != volumeID {
				volumeID = ""
			}
		}
		indexes := s.eventIndexes(ctx, parts)                     // 两个视图复用相同的成员校验与恢复上下文。
		nextRange, stopRanges := iter.Pull2(eventRanges(indexes)) // 范围迭代器最多暂存一个未结束的连续区间。
		defer stopRanges()
		// 早期检测的 UTC 锚点与首个媒体文件互相独立，只接入标记迭代器。
		// 下方沿用 detectionId 的跨段去重，因此一个持续过程可以同时跨过首个 IDR 和物理段边界。
		markIndexes := func(yield func(Index, error) bool) {
			if len(s.trigger.Marks) != 0 && !yield(Index{StartUTCUS: s.trigger.UTC, Marks: s.trigger.Marks}, nil) {
				return
			}
			indexes(yield)
		}
		start, end := s.trigger.bounds(parts)
		nextMark, stopMarks := iter.Pull2(eventMarks(markIndexes)) // 检测游标独立，两个列表的分页边界可以不同。
		defer stopMarks()
		for part := 0; ; part++ { // 从零起算，全局序号跨越所有物理文件。
			params := indexParams{
				RecordingID: s.eventID, Mode: "events", Part: part,
				Start: utcMillis(start), End: utcMillis(end), // 公共窗口包括中间不可播放的时间。
				Detections: []detectionEvent{}, Media: []indexSource{}, // 空集合按合同编码为数组。
			}
			var ranges []coverage
			for range 32 { // 每个来源每包至多三十二个实际区间。
				span, err, ok := nextRange()
				if err != nil {
					yield(params, err)
					return
				}
				if !ok { // 仅表示媒体列表读尽，后续仍可发送检测。
					break
				}
				ranges = append(ranges, span)
			}
			if len(ranges) != 0 {
				params.Media = []indexSource{{Source: "local", Storage: "sd0", VolumeID: volumeID, VideoCodec: codec, Ranges: ranges}} // 一块本地卡在同包只占一个来源。
			}
			for range 32 { // 检测与区间各有独立的条目上限。
				mark, err, ok := nextMark()
				if err != nil {
					yield(params, err)
					return
				}
				if !ok {
					break
				}
				params.Detections = append(params.Detections, mark)
			}
			if len(ranges) == 0 && len(params.Detections) == 0 { // 末页之后不生成空协议包。
				return
			}
			if !yield(params, nil) {
				return
			}
		}
	}
}

// saveEventReport 在写者保护下先确定整个事件的 partCount。常见小事件直接使用这次读取的事实。
// 超过单个发件箱的报告再流式读取；每个文件独立冻结与确认，全部共享逻辑消息编号。
func (s *Store) saveEventReport(ctx context.Context, parts []eventPart) error {
	const perFile = 16                // 使每次扫描和 PUBACK 游标继续适用既有单文件预算。
	pages := s.eventPages(ctx, parts) // 整个计数与冻结过程均发生在同一排他写者内。
	var cached []indexParams          // 小事件缓存编码前的字段，得到总包数后即可直接冻结。
	count := 0
	for params, err := range pages {
		if err != nil { // 扫描未完成时不对外发布推测的 partCount。
			return err
		}
		if count < perFile { // 缓存只容纳一个磁盘条目对应的字段。
			cached = append(cached, params)
		}
		count++
	}
	if count == 0 { // 没有媒体成员的窗口由上层单独清理。
		return errors.New("event has no committed facts")
	}
	files := (count + perFile - 1) / perFile // 向上取整，余包也有独立的确认进度。
	if files > len(parts)+1 || files > len(parts) && len(s.trigger.Marks) == 0 {
		return errors.New("event exceeds physical index fact budget")
	}
	if files == 1 { // 多条目事件重新流式读取，避免整份报文常驻。
		pages = func(yield func(indexParams, error) bool) {
			for _, p := range cached {
				if !yield(p, nil) {
					return
				}
			}
		}
	}
	// 取自已持久化的末样本。若报告已发布、活动标记仍在，重算得到相同时间和字节。
	_, end := s.trigger.bounds(parts)
	stamp := end / 1000
	var entry reportFile // 一次序列化并同步一个受字节配额限制的文件。
	for params, err := range pages {
		if err != nil {
			return err
		}
		if params.Part%perFile == 0 { // 每个独立发件箱条目从当前全局分包编号开始。
			entry = reportFile{RecordingID: s.eventID}
			if files > 1 { // 小事件保留原本的单文件外层格式。
				entry.First, entry.Total = params.Part, count
			}
		}
		params.Count = count                        // 最后一包与第一包携带相同的总包数。
		packet, err := marshalReport(params, stamp) // 对最终信封而非字段估算执行 16 KiB 限制。
		if err != nil {
			return err
		}
		entry.Packets = append(entry.Packets, packet)
		if len(entry.Packets) == perFile || params.Part+1 == count { // 尾文件不足十六包也需要发布。
			// 每物理段最多 512 条区间或标记，故每 16 包至少有一个可用的受管文件名。
			// 成员的完成索引或临时事实索引为恢复保留相同的分包与进度身份。
			i := len(parts) - files + params.Part/perFile
			id := s.eventID // 纯检测或额外首包使用业务名，避免创建可被误认成物理媒体的索引。
			if i >= 0 {
				id = parts[i].id
			}
			if err = s.catalog.reports.saveFile(s.dir, id, entry); err != nil { // 部分条目此前已确认时，保存入口识别相应的 sent 进度。
				return err
			}
		}
	}
	return nil
}
