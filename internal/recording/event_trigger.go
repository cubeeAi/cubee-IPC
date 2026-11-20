package recording

import (
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"os"
	"slices"
)

// eventTrigger 的 Marks 使用相对首次触发的微秒，与物理段的相对偏移使用不同的原点。
// 单个等待 IDR 的窗口最多保留一份索引的检测预算；触发快照没有任何媒体字节或覆盖。
type eventTrigger struct {
	PTS   uint64          `json:"pts"`             // 第一次触发的实际采集 PTS。
	UTC   int64           `json:"utcUs"`           // 同一个 PTS 已在引擎的本代时钟上映射的 UTC。
	Last  uint64          `json:"elapsedUs"`       // 最后一次收到的有效触发相对第一点的偏移。
	Marks []detectionMark `json:"marks,omitempty"` // 与物理段使用同一个检测 ID，冻结时按 ID 合并。
}

// BeginEventAt 在引擎消费真实检测触发时调用，允许早于首个可写入 GOP。
// 在首个 IDR 前可重复调用；已有过程沿用 timeline 的身份，瞬时规则保留原起止点。
func (s *Store) BeginEventAt(pts uint64, utc int64) (string, error) {
	if s.failed || s.options.Mode != "events" || pts == 0 || utc < MinUTCUS || utc > MaxUTCUS { // 拒绝无效锚点后再进行相减，避免无符号时间回绕。
		return "", errors.New("invalid recording event trigger")
	}
	next := s.trigger // 先生成候选快照；TF 同步成功才替换 Store 的权威值。
	if next.PTS == 0 {
		next.PTS, next.UTC = pts, utc // 只有首次触发选择墙钟锚点。
	}
	// 整个等待期以首次触发的 PTS→UTC 锚点对齐，忽略随后视频帧接收时间的抖动。
	if pts < next.PTS || pts-next.PTS > uint64(MaxUTCUS-next.UTC) { // PTS→UTC 映射须停留在设备支持的时间域内。
		return "", errors.New("recording trigger outside capture epoch")
	}
	next.Last = max(next.Last, pts-next.PTS) // 重放一次旧触发不能缩短窗口。
	next.Marks = slices.Clone(next.Marks)    // 快照发布前不能修改上次成功提交的内存切片。
	if err := next.collect(s.detector); err != nil {
		return "", err
	}
	if s.trigger.PTS != 0 && next.Last == s.trigger.Last && slices.Equal(next.Marks, s.trigger.Marks) { // 同一快照从预录与实时路径重复到达时无需再次写卡。
		return s.eventID, nil
	}
	return s.beginEvent(&next) // 事件尚未有任何可播放文件时也能发布触发检查点。
}

// collect 只在短持锁区复制检测元数据，写标记、同步和目录改名全部在检测锁外进行。
// 时间轴可以比录像线程先走若干帧，取与已消费触发区间的交集，不纳入未来事件。
func (t *eventTrigger) collect(timeline *detectionTimeline) error {
	if timeline == nil {
		return nil
	} // 初次命中只有 PTS 时仍保存逻辑边界，不能凭类别掩码伪造标记。
	timeline.mu.Lock()
	marks := append(slices.Clone(timeline.facts), timeline.active[:]...) // 包含已结束的瞬时行为和仍活跃的目标；复制后即可释放锁。
	timeline.mu.Unlock()
	end := t.PTS + t.Last                           // 这是本次已经消费的最晚 PTS，不能预测未来的延录时间。
	positions := make(map[string]int, len(t.Marks)) // 快照内的身份已经唯一，可原地扩展已有过程。
	for i, m := range t.Marks {
		positions[m.ID] = i
	}
	for _, m := range marks {
		if m.ID == "" || m.Last < t.PTS || m.First > end { // 获取其他时间段的观察不会授权将它们绑定到本事件。
			continue
		}
		m.First = max(m.First, t.PTS) - t.PTS // 第一次有效触发之前的目标在场历史属于别的窗口。
		m.Last = min(m.Last, end) - t.PTS     // 与物理索引相同，点事件允许两端相等。
		if i, ok := positions[m.ID]; ok {
			old := &t.Marks[i]
			if m.Target != old.Target || m.Behavior != old.Behavior || m.Rule != old.Rule { // 一个稳定的检测 ID 只能绑定一种目标和规则。
				return errors.New("inconsistent trigger identity")
			}
			old.First, old.Last = min(old.First, m.First), max(old.Last, m.Last) // 已保存的覆盖只能扩展，不能因短时遮挡回缩。
		} else {
			if len(t.Marks) >= MaxParts { // 为后续分包预留最多一个额外发件箱条目。
				return errors.New("event trigger mark budget exhausted")
			}
			positions[m.ID] = len(t.Marks) // 新过程在快照中只占一个槽。
			t.Marks = append(t.Marks, m)
		}
	}
	return nil
}

// validate 检查恢复时的时钟、区间、检测身份和长度，避免将损坏卡上的数据冻结为业务事件。
func (t eventTrigger) validate() error {
	if t.PTS == 0 || t.UTC < MinUTCUS || t.UTC > MaxUTCUS || t.Last > uint64(MaxUTCUS-t.UTC) || t.PTS+t.Last < t.PTS || len(t.Marks) > MaxParts { // 先验证 UTC，再限制无符号偏移，待冻结时才能安全转有符号数。
		return errors.New("invalid recording trigger clock or size")
	}
	seen := make(map[string]bool, len(t.Marks)) // 单个快照内同一身份出现两次表示内容损坏。
	for _, m := range t.Marks {
		if seen[m.ID] || !validDetection(m.ID, m.Target, m.Behavior, m.Rule) || m.First > m.Last || m.Last > t.Last {
			return errors.New("invalid recording trigger detection")
		}
		seen[m.ID] = true
	}
	return nil
}

// encodeEventMarker 的前 36 字节沿用旧标记，旧的无触发标记仍然可以恢复。
func encodeEventMarker(id string, t *eventTrigger) ([]byte, error) {
	if t == nil {
		return []byte(id), nil
	}
	if err := t.validate(); err != nil { // 写入端与恢复端使用相同的事实约束。
		return nil, err
	}
	payload, err := json.Marshal(t) // 保存采集时钟原值；协议毫秒格式只在上报阶段生成。
	if err != nil || len(payload) > MaxIndexBytes {
		return nil, errors.New("event trigger snapshot exceeds budget")
	}
	return append([]byte(id+"\n"), payload...), nil // 换行将固定宽度的身份与扩展快照明确分隔。
}

// readActiveTrigger 只在排他恢复时解码扩展数据。只读目录复核 last-event 只需要固定头部。
func readActiveTrigger(dir directory) (string, eventTrigger, error) {
	var t eventTrigger
	f, err := dir.Open(activeEventFile, false)
	if errors.Is(err, os.ErrNotExist) { // 老卡或已经完成的事件可以没有活动标记。
		return "", t, nil
	}
	if err != nil {
		return "", t, err
	}
	data, err := io.ReadAll(io.LimitReader(f, MaxIndexBytes+38)) // 预算包含头部、分隔符和用来识别超限的额外一字节。
	if err = errors.Join(err, f.Close()); err != nil {
		return "", t, err
	}
	id, body, extended := bytes.Cut(data, []byte{'\n'}) // 历史格式没有换行，仅恢复录制身份。
	if !businessID.Match(id) || len(body) > MaxIndexBytes {
		return "", t, errors.New("invalid active recording marker")
	}
	if extended { // 带分隔符却没有完整的 JSON 是错误状态。
		dec := json.NewDecoder(bytes.NewReader(body))
		dec.DisallowUnknownFields() // 保守拒绝未知字段，避免擅自解释新格式。
		if err = dec.Decode(&t); err != nil {
			return "", t, err
		}
		if dec.Decode(new(any)) != io.EOF { // 不接受第一份 JSON 后拼接的第二份快照。
			return "", t, errors.New("trailing recording trigger data")
		}
		if err = t.validate(); err != nil { // 恢复过程中不查现场检测器。
			return "", t, err
		}
	}
	return string(id), t, nil
}

// bounds 使用独立的触发与媒体边界，空媒体只保留实际观察的起止。
func (t eventTrigger) bounds(parts []eventPart) (int64, int64) {
	start, end := t.UTC, t.UTC+int64(t.Last)
	if len(parts) > 0 {
		if start == 0 || start > parts[0].start { // 预录可能早于触发；零预录时则可能在触发之后。
			start = parts[0].start
		}
		end = max(end, parts[len(parts)-1].end) // 逻辑右界同时包含已保存媒体和最终观测。
	}
	return start, end
}
