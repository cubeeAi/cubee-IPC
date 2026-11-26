// 读取计时只跟踪本次回放动作的元数据与分片路径，运行数据不会进入录像索引。
package recording

import (
	"context"
	"time"
)

// PlaybackReadTimings 由播放工作者在同一个 goroutine 打开和顺序读取时独占。
// Directory、Lookup、Index、Initialization 和 FirstGOP 只反映初次打开。
// GOPTime 包含首个 GOP，调用方可以在首帧准备成功时保存读数，在结束时取差值。
// 缓存帧与正常 EOF 不增加 GOPReads；开始后失败的磁盘读取仍计入开销。
type PlaybackReadTimings struct {
	Directory, Lookup, Index, Initialization, FirstGOP time.Duration
	GOPTime                                            time.Duration
	GOPReads                                           int
}

type playbackReadTimingKey struct{}

// WithPlaybackReadTimings 通过现有上下文将观察数据带入生产读取器。
// 使用者在读取全部结束前保持同一 goroutine 的所有权，避免跨代次共享指针。
func WithPlaybackReadTimings(ctx context.Context, timings *PlaybackReadTimings) context.Context {
	return context.WithValue(ctx, playbackReadTimingKey{}, timings)
}

// playbackReadTimings 在调试或独立文件调用中可以为空，读取结果沿用同一条路径。
func playbackReadTimings(ctx context.Context) *PlaybackReadTimings {
	timings, _ := ctx.Value(playbackReadTimingKey{}).(*PlaybackReadTimings)
	return timings
}

// addOpenStage 合并同一次查找的热表、时间窗口和全量扫描耗时。
// 第一组分片的读取与解封装在同一阶段计时，定位总时间由上层独立记录。
func (t *PlaybackReadTimings) addOpenStage(stage string, elapsed time.Duration) {
	switch stage {
	case "lookup_id", "lookup_time_window", "scan_directory":
		t.Lookup += elapsed
	case "read_index":
		t.Index += elapsed
	case "read_initialization":
		t.Initialization += elapsed
	case "read_target_gop":
		t.FirstGOP += elapsed
	}
}
