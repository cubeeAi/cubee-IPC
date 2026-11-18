// 当前观看的逻辑身份解析缓存只保留最近一次物理映射。
// 缓存不保留文件或媒体字节，不能延长循环覆盖的资源寿命。
package recording

import (
	"context"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// PlaybackSource 持有目录打开入口与有界身份表。每次定位重新打开固定目录并验证索引。
type PlaybackSource struct {
	open    func() (directory, error) // 具体目录由本地存储配置决定，网络请求只携带业务 ID。
	catalog *Catalog                  // 多个观看共享的映射不包含媒体字节。
}

// NewPlaybackSource 创建独立读者；相同来源的多个请求共享上次完整扫描的所有身份。
func NewPlaybackSource(options storage.Options) *PlaybackSource {
	return new(Catalog).PlaybackSource(options) // 独立调用不依赖设备录像服务已经启动。
}

// PlaybackSource 在设备所有观看会话中复用录像恢复阶段建立的目录。
func (c *Catalog) PlaybackSource(options storage.Options) *PlaybackSource {
	return &PlaybackSource{catalog: c, open: func() (directory, error) { return storage.OpenDirectory(options) }}
}

// Open 对每次请求重新经过挂载核对，目录所有权随后交给读取器或在错误时释放。
// 读者由会话工作者独占；跨会话共享的目录表有独立互斥边界。
func (s *PlaybackSource) Open(ctx context.Context, id string, at, end time.Time) (*PlaybackReader, error) {
	dir, err := s.open() // 每次定位重新绑定挂载，缓存不能复活上一张卡。
	if err != nil {
		return nil, &PlaybackError{"STORAGE_NOT_READY"}
	}
	if s.catalog == nil { // 独立测试来源也按相同规则缓存成功发现的历史。
		s.catalog = new(Catalog)
	}
	return s.catalog.openPlayback(ctx, dir, id, at, end)
}
