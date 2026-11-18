// 当前观看的逻辑身份解析缓存只保留最近一次物理映射。
// 缓存不保留文件或媒体字节，不能延长循环覆盖的资源寿命。
package recording

import (
	"context"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// PlaybackSource 由同一观看的唯一读取工作者串行使用。
// 它复用已验证的物理身份，避免每次拖动都重新读取整卡索引。
// 该对象不提供并发 Open，控制器必须等待旧读取器退出再调用。
// cache 只是寻址提示，每次仍重新打开真实挂载和正式索引。
// 首次选择另一 recordingId 才走有界目录扫描。
// 不能通过产品配置注入其他 open 函数或跳过设备检查。
type PlaybackSource struct {
	// open 每次固定当前真实挂载，重新插卡不能沿用旧目录描述符。
	open func() (directory, error)
	// logical 和 physical 同时更新，永远不混用两次打开的身份。
	logical, physical string
}

// NewPlaybackSource 只冻结本地存储配置，不访问磁盘或创建目录。
// 调用方持有对象至观看结束，生命周期不跨平台会话复用。
// 配置来自已核对设备，不接受 data channel 传入路径。
// 返回后只由唯一读取工作者使用，无需让 SDK 回调持锁等待。
// 真正的介质与权限验证仍在每次 Open 中执行。
func NewPlaybackSource(options storage.Options) *PlaybackSource {
	return &PlaybackSource{open: func() (directory, error) { return storage.OpenDirectory(options) }}
}

// Open 按逻辑身份及时间重新确认实际媒体，同时复用最近映射。
// 相同录像的 seek/resume 不枚举整卡，但仍读取并校验最新 idx。
// .idx 已进入墓碑时明确失效，不回退扫描以寻找重号旧副本。
// 另一逻辑录像使用正常有界扫描，成功后替换唯一缓存。
// 打开失败不保留目录，成功结果的所有权交给读取工作者。
// 暂停关闭读取器后，此对象只留下两个有界元数据字符串。
func (s *PlaybackSource) Open(ctx context.Context, id string, at, end time.Time) (*PlaybackReader, error) {
	dir, err := s.open()
	if err != nil {
		return nil, &PlaybackError{"STORAGE_NOT_READY"}
	}
	var reader *PlaybackReader
	// 已验证的物理名称不能来自客户端，也不接受不同逻辑 ID 复用。
	// hint 不等于资源保留，readIndex 的真实存在性仍是唯一依据。
	if id == s.logical && s.physical != "" {
		reader, err = openPlayback(ctx, dir, id, at, end, s.physical)
	} else {
		reader, err = openPlayback(ctx, dir, id, at, end)
	}
	if err != nil {
		return nil, err
	}
	// 只有完成当前挂载和索引验证之后才更新寻址提示。
	// 被取消或损坏的请求不会污染下次恢复所用的身份。
	s.logical, s.physical = id, reader.index.ID
	return reader, nil
}
