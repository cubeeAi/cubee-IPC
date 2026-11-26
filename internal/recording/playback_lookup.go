// 冷开先按目标 UTC 筛选正式索引，避免逐份打开 FAT 上的历史索引。
package recording

import (
	"context"
	"errors"
	"os"
	"strconv"
	"strings"
	"time"
)

// maxPlaybackDirectoryEntries 单独约束目录枚举，包含非本程序创建的文件。
const (
	maxPlaybackDirectoryEntries = 100000
	maxPlaybackMembers          = 16384 + 16 // 活跃历史上限另留有限的过渡索引。
)

// playbackLookupHint 只保留最近一次已校验的寻址，不持有目录、索引或视频字节。
// 每次使用仍验证同一挂载代际及落盘内容，拖动时可省去重复的目录枚举。
type playbackLookupHint struct {
	generation string
	logical    string
	path       playbackPath
}

// findColdPlayback 用请求时间找到能覆盖目标的完整物理索引。
// 事件需要继续确认完整成员范围，任何范围不确定的结果由全量目录处理。
// 文件名起点只用于初步筛选，正式索引验证身份、结束时间与封装边界。
func findColdPlayback(ctx context.Context, dir directory, id string, at time.Time) (playbackPath, error) {
	// 同毫秒内的起点可能晚于传入的微秒值。取整后加 999 与实际分片定位规则一致。
	atMS := at.UnixMilli()
	latest := atMS*1000 + 999
	earliest := atMS*1000 - MaxIndexDurationUS
	var target Index
	var nearby []string // 已看见的同身份事件段必须归入最终成员范围。
	var candidates, matches, scanned int
	sawOtherMode := false
	err := dir.Names(func(name string) error {
		if err := ctx.Err(); err != nil {
			return err
		}
		scanned++
		if scanned > maxPlaybackDirectoryEntries {
			return &PlaybackError{"RESOURCE_LIMIT"}
		}
		physical, ok := strings.CutSuffix(name, ".idx")
		if !ok || !recordID.MatchString(physical) {
			return nil
		}
		// 正式索引会复核文件名 UTC 与索引起点的一致性。
		start, err := strconv.ParseInt(physical[4:24], 10, 64)
		if err != nil || start < earliest || start > latest {
			return nil
		}
		index, err := readIndex(dir, physical)
		if errors.Is(err, os.ErrNotExist) {
			return nil // 列名后循环回收已撤销正式索引。
		}
		if err != nil {
			return &PlaybackError{"MEDIA_CORRUPT"}
		}
		if index.RecordingID != id {
			return nil
		}
		matches++
		if index.Mode == "events" {
			if index.Complete && len(index.Fragments) != 0 && len(nearby) <= maxColdEventIndexes {
				nearby = append(nearby, physical) // 保留一个额外元素表示超出邻段预算。
			}
		} else {
			sawOtherMode = true
		}
		if index.Complete && len(index.Fragments) != 0 && index.EndUTCUS/1000 > atMS {
			candidates++
			target = index
		}
		return nil
	})
	if err != nil {
		return playbackPath{}, err
	}
	if candidates != 1 {
		return playbackPath{}, nil
	}
	if err := ctx.Err(); err != nil {
		return playbackPath{}, err
	}
	// 尚未发布的逻辑事件仍按现有活跃标记处理。
	active, err := readEventMarker(dir, activeEventFile)
	if err != nil || active == id {
		return playbackPath{}, err
	}
	if target.Mode == "continuous" && matches == 1 {
		return playbackPath{physical: target.ID}, nil
	}
	if target.Mode == "events" && !sawOtherMode {
		return findColdEvent(ctx, dir, target, nearby)
	}
	return playbackPath{}, nil
}
