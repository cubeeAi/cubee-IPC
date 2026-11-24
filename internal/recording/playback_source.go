// 当前观看的逻辑身份解析缓存只保留最近一次物理映射。
// 缓存不保留文件或媒体字节，不能延长循环覆盖的资源寿命。
package recording

import (
	"context"
	"log/slog"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// PlaybackSource 持有目录打开入口与有界身份表。每次定位重新打开固定目录并验证索引。
type PlaybackSource struct {
	open        func() (directory, error) // 具体目录由本地存储配置决定，网络请求只携带业务 ID。
	catalog     *Catalog                  // 多个观看共享的映射不包含媒体字节。
	archiveScan chan struct{}             // 非空表示只读旧目录，预热和冷请求共用一个扫描名额。
}

// NewPlaybackSource 创建独立读者；相同来源的多个请求共享上次完整扫描的所有身份。
func NewPlaybackSource(options storage.Options) *PlaybackSource {
	return new(Catalog).PlaybackSource(options) // 独立调用不依赖设备录像服务已经启动。
}

// NewArchivePlaybackSource 为旧目录使用独立的本地索引，避免覆盖活动写入目录的快照。
// 本入口只读取固定目录，换卡时由目录身份区分新旧快照。
func NewArchivePlaybackSource(options storage.Options) *PlaybackSource {
	return &PlaybackSource{
		catalog:     new(Catalog),
		archiveScan: make(chan struct{}, 1),
		open: func() (directory, error) {
			dir, err := storage.OpenDirectory(options)
			if err != nil {
				return nil, err
			}
			return archiveDirectory{directory: dir, location: dir.LocationIdentity()}, nil
		},
	}
}

// archiveDirectory 用固定路径的挂载身份复用旧索引，其余读写边界由真实目录保持。
type archiveDirectory struct {
	directory
	location string // 固定路径上的已验证挂载身份，不受 FAT inode 回收影响。
}

// Identity 只替换索引缓存键。FAT 回收可变 inode 不会触发整目录重扫。
func (d archiveDirectory) Identity() string { return d.location }

// Warm 预热只读录像索引。真实挂载仍在每次回放打开时重新核对。
func (s *PlaybackSource) Warm(ctx context.Context) error {
	dir, err := s.open()
	if err != nil {
		return err
	}
	defer dir.Close()
	return s.warmArchive(ctx, dir)
}

// warmArchive 串行处理同一历史目录的冷扫描，等待者可受回放准备时限取消。
func (s *PlaybackSource) warmArchive(ctx context.Context, dir directory) error {
	if s.archiveScan != nil {
		select {
		case s.archiveScan <- struct{}{}:
			defer func() { <-s.archiveScan }()
		case <-ctx.Done():
			return ctx.Err()
		}
	}
	return s.catalog.warmPlayback(ctx, dir)
}

// PlaybackSource 在设备所有观看会话中复用录像恢复阶段建立的目录。
func (c *Catalog) PlaybackSource(options storage.Options) *PlaybackSource {
	return &PlaybackSource{catalog: c, open: func() (directory, error) { return storage.OpenDirectory(options) }}
}

// OpenWithArchive 在同一张卡的当前目录和旧目录间按业务 ID 寻址。
// 当前目录没有登记该 ID 时先尝试已登记的旧录像，避免访问无关的当前目录。
func (s *PlaybackSource) OpenWithArchive(ctx context.Context, id string, at, end time.Time, archive *PlaybackSource) (*PlaybackReader, error) {
	if archive != nil && !s.catalog.knowsPlaybackID(id) {
		if reader, err := archive.openIndexed(ctx, id, at, end); reader != nil || err != nil {
			return reader, err
		}
	}
	reader, err := s.Open(ctx, id, at, end)
	if err != nil && archive != nil {
		switch PlaybackCode(err) {
		case "RECORDING_NOT_FOUND", "STORAGE_NOT_READY":
			old, oldErr := archive.Open(ctx, id, at, end)
			if PlaybackCode(oldErr) != "STORAGE_NOT_READY" {
				return old, oldErr
			}
		}
	}
	return reader, err
}

// Open 重新核对实际挂载，独占目录句柄由成功读取器接管，失败时立即释放。
func (s *PlaybackSource) Open(ctx context.Context, id string, at, end time.Time) (*PlaybackReader, error) {
	dir, err := s.open() // 每次定位重新绑定挂载，缓存不能复活上一张卡。
	if ctx.Err() != nil {
		if err == nil {
			_ = dir.Close()
		}
		slog.Warn("recording open was interrupted", "stage", "open_directory", "archive", s.archiveScan != nil, "recording_id", id)
		return nil, ctx.Err()
	}
	if err != nil {
		return nil, &PlaybackError{"STORAGE_NOT_READY"}
	}
	if s.catalog == nil { // 独立测试来源也按相同规则缓存成功发现的历史。
		s.catalog = new(Catalog)
	}
	if s.archiveScan != nil {
		if err := s.warmArchive(ctx, dir); err != nil {
			if ctx.Err() != nil {
				slog.Warn("recording open was interrupted", "stage", "prepare_archive_index", "recording_id", id)
			}
			_ = dir.Close()
			return nil, err
		}
		// 旧目录无本设备写者，已校验的完整快照可以直接回答不存在，免去重复冷扫。
		generation := dir.Identity()
		s.catalog.mu.Lock()
		_, known := s.catalog.paths[id]
		cached := s.catalog.generation == generation && s.catalog.paths != nil
		s.catalog.mu.Unlock()
		if cached && !known {
			_ = dir.Close()
			return nil, &PlaybackError{"RECORDING_NOT_FOUND"}
		}
	}
	return s.catalog.openPlayback(ctx, dir, id, at, end)
}

// openIndexed 仅尝试旧目录已登记的业务 ID。未命中时返回空结果，由当前目录继续查找。
func (s *PlaybackSource) openIndexed(ctx context.Context, id string, at, end time.Time) (*PlaybackReader, error) {
	s.catalog.mu.Lock()
	generation := s.catalog.generation
	path, known := s.catalog.paths[id]
	s.catalog.mu.Unlock()
	if !known {
		return nil, nil
	}
	dir, err := s.open()
	if err != nil {
		return nil, nil // 未能复核旧目录时仍允许当前目录查找。
	}
	if dir.Identity() != generation {
		_ = dir.Close()
		return nil, nil
	}
	if path.conflict {
		_ = dir.Close()
		return nil, &PlaybackError{"MEDIA_CORRUPT"}
	}
	return s.catalog.openPlayback(ctx, dir, id, at, end)
}
