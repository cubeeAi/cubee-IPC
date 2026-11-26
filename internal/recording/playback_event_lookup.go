package recording

import (
	"context"
	"errors"
	"math"
	"os"
	"slices"
	"strings"
)

const maxColdEventIndexes = 64 // 只做有界邻段读取。长事件或边界证据不足时交给正式目录。

// eventClockOffset 取当前录像代际的 UTC 与采集时钟差。
// 同一事件在时钟重新锚定前收口。跨物理段时两种时钟同时推进，差值保持不变。
func eventClockOffset(index Index) (int64, bool) {
	if index.CaptureStartUS == 0 || index.CaptureStartUS > math.MaxInt64 {
		return 0, false
	}
	return index.StartUTCUS - int64(index.CaptureStartUS), true
}

// findColdEvent 从目标段沿物理时间排序找到完整的已收口事件。
// 同一时钟映射只有一个活动事件，分离的另一条完整事件可界定边界。
// 跨重启、校时的其他映射可能在目录中交错，跳过这类邻段继续找证据。
func findColdEvent(ctx context.Context, dir directory, target Index, nearby []string) (playbackPath, error) {
	anchor, ok := eventClockOffset(target)
	seed := describeEventPart(target)
	if !ok || seed == nil || len(nearby) > maxColdEventIndexes {
		return playbackPath{}, nil
	}
	before, err := readEventMarker(dir, lastEventFile)
	if err != nil {
		return playbackPath{}, err
	}
	var names []string
	scanned := 0
	err = dir.Names(func(name string) error {
		if err := ctx.Err(); err != nil {
			return err
		}
		scanned++
		if scanned > maxPlaybackDirectoryEntries {
			return &PlaybackError{"RESOURCE_LIMIT"}
		}
		if physical, ok := strings.CutSuffix(name, ".idx"); ok && recordID.MatchString(physical) {
			if len(names) <= maxPlaybackMembers {
				names = append(names, physical)
			}
		}
		return nil
	})
	if err != nil || len(names) > maxPlaybackMembers {
		return playbackPath{}, err // 标签过多时交由完整目录按实际成员计数。
	}
	slices.Sort(names) // 固定宽度起始 UTC 与 Index.Validate 共用同一排序。
	center, ok := slices.BinarySearch(names, target.ID)
	if !ok {
		return playbackPath{}, nil
	}
	parts := []eventPart{*seed}
	reads := 0
	for _, step := range []int{-1, 1} {
		edge := *seed
		for i := center + step; i >= 0 && i < len(names); i += step {
			if err := ctx.Err(); err != nil {
				return playbackPath{}, err
			}
			if reads >= maxColdEventIndexes {
				return playbackPath{}, nil
			}
			reads++
			index, err := readIndex(dir, names[i])
			if errors.Is(err, os.ErrNotExist) {
				continue // 删除只撤销已有成员。目录末尾仍可作为边界。
			}
			if err != nil {
				return playbackPath{}, &PlaybackError{"MEDIA_CORRUPT"}
			}
			offset, known := eventClockOffset(index)
			part := describeEventPart(index)
			if index.RecordingID == target.RecordingID {
				if part == nil || !known || offset != anchor {
					return playbackPath{}, nil
				}
				parts = append(parts, *part)
				edge = *part
				continue
			}
			if part == nil || !known || offset != anchor {
				continue
			}
			// 不重叠的同代完整事件已在当前事件之外。量化尾差沿用原回放的毫秒边界。
			if step < 0 && part.end-edge.start < 1000 || step > 0 && edge.end-part.start < 1000 {
				break
			}
			return playbackPath{}, nil
		}
	}
	for _, id := range nearby {
		if !slices.ContainsFunc(parts, func(p eventPart) bool { return p.id == id }) {
			return playbackPath{}, nil // 目标窗口已见过更远成员，邻段证据不足以收口。
		}
	}
	active, err := readEventMarker(dir, activeEventFile)
	if err != nil || active == target.RecordingID {
		return playbackPath{}, err
	}
	after, err := readEventMarker(dir, lastEventFile)
	if err != nil || before != after {
		return playbackPath{}, err // 枚举期间提交了事件，以完整目录重新确认成员。
	}
	slices.SortFunc(parts, func(a, b eventPart) int { return strings.Compare(a.id, b.id) })
	return playbackPath{parts: parts}, nil
}
