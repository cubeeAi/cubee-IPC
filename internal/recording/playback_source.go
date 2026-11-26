// 设备通过同一个已配置的 TF 录像目录定位全时和事件录像。
// 业务 ID 只用于查询目录表，实际媒体由已验证的落盘索引选择。
// 缓存不保留文件或媒体字节，不能延长循环覆盖的资源寿命。
// 更换 TF 卡后按新挂载身份查询，旧卡缓存不能解析到新卡上的录像。
package recording

import (
	"context"
	"log/slog"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// PlaybackSource 持有目录打开入口与有界身份表。每次定位重新打开固定目录并验证索引。
type PlaybackSource struct {
	open    func() (directory, error) // 具体目录由本地存储配置决定，网络请求只携带业务 ID。
	catalog *Catalog                  // 多个观看共享的映射不包含媒体字节。
}

// NewPlaybackSource 创建独立读者；同一来源共享完整目录或最近一次校验过的录像寻址。
func NewPlaybackSource(options storage.Options) *PlaybackSource {
	return new(Catalog).PlaybackSource(options) // 独立调用不依赖设备录像服务已经启动。
}

// PlaybackSource 在设备所有观看会话中复用录像恢复阶段建立的目录。
// 写者继续登记新片和移除被覆盖的片段，读者重新绑定目录句柄后才使用映射。
func (c *Catalog) PlaybackSource(options storage.Options) *PlaybackSource {
	return &PlaybackSource{catalog: c, open: func() (directory, error) { return storage.OpenDirectory(options) }}
}

// Open 重新核对实际挂载，独占目录句柄由成功读取器接管，失败时立即释放。
// 打开目录可能在内核中等待，返回时重新检查准备上下文。
// 若请求已取消，成功取得的句柄也由此处释放，读取器不会接管。
func (s *PlaybackSource) Open(ctx context.Context, id string, at, end time.Time) (*PlaybackReader, error) {
	started := time.Now()
	dir, err := s.open() // 每次定位重新绑定挂载，缓存不能复活上一张卡。
	if timings := playbackReadTimings(ctx); timings != nil {
		timings.Directory = time.Since(started)
	}
	if ctx.Err() != nil {
		if err == nil {
			_ = dir.Close()
		}
		slog.Warn("recording open was interrupted", "stage", "open_directory", "recording_id", id)
		return nil, ctx.Err()
	}
	if err != nil {
		return nil, &PlaybackError{"STORAGE_NOT_READY"}
	}
	if s.catalog == nil { // 独立测试来源也按相同规则缓存成功发现的历史。
		s.catalog = new(Catalog)
	}
	// 接下来的定位会重新验证正式索引，避免在滚动覆盖后读到旧映射。
	return s.catalog.openPlayback(ctx, dir, id, at, end)
}
