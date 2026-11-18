// 查询读取已提交索引，输出稳定标识和时间区间，不向客户端暴露绝对路径。
// 本文件不启动 HTTP 服务、MQTT 连接或媒体采集。
// 查询只依赖写入时保存的时间与字节偏移，无需对整个 MP4 逐帧扫描。
// 日期视图可把一天换算为带时区的 UTC 半开区间，再分页获取片段摘要。
// 时间轴应进一步使用分片范围展示内部缺口，文件外边界不保证每个微秒都有样本。
// 一次结果不是目录快照锁；循环覆盖可以在下一次读取前淘汰该文件。
// 客户端需要将文件已回收作为正常失效处理，不能缓存永久有效的路径。
// 未来实际媒体读取应有有界读取保护和期限，目前只提供元数据查询。
// 本地 CLI 未开放远程端口，正式回放协议仍需平台鉴权和资源合同。
// 已提交前缀可在全时写入时查询，不要求一分钟文件全部关闭才出现。
// 底层 mount ID 在每次打开前核对，插卡代际变化必须重新建立目录对象。
package recording

import (
	"context"
	"errors"
	"os"
	"sort"
	"strings"

	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// Clip 是按时间查询返回的最小索引摘要。
// 完整与正在录制的已提交前缀分别通过 Complete 表达。
type Clip struct {
	// ID 供下一步定位或分页使用，调用者不能借它指定任意路径。
	ID string `json:"id"`
	// Mode 是历史片段模式，不是当前设备策略或新控制能力。
	Mode string `json:"mode"`
	// StartUTCUS 与 EndUTCUS 表示实际已提交覆盖的外部边界。
	StartUTCUS int64 `json:"startUtcUs"`
	EndUTCUS   int64 `json:"endUtcUs"`
	// Bytes 限定可见媒体前缀；活动文件超出的尾部尚不可回看。
	Bytes uint64 `json:"bytes"`
	// Complete 为假仍可查询已提交前缀，不应显示未提交的新帧。
	Complete bool `json:"complete"`
}

// Page 限制单次查询结果，NextCursor 是稳定文件标识。
// 下一页沿用相同时间范围，不能把未返回结果当作录像不存在。
type Page struct {
	// Clips 即使为空也编码为数组；数量不超过调用方的合法 limit。
	Clips []Clip `json:"clips"`
	// NextCursor 仅在确定还有结果时返回，稳定 ID 防止目录遍历顺序乱页。
	NextCursor string `json:"nextCursor,omitempty"`
}

// Location 指向目标时刻所在的完整恢复分片。
// 初始化块与分片范围可供后续回放读取，不包含临时播放授权。
type Location struct {
	// ID 绑定同一媒体文件，初始化块与目标分片必须从此 ID 读取。
	ID string `json:"id"`
	// InitBytes 指向从零开始的 ftyp/moov，单独分片必须配合它解码。
	InitBytes uint32 `json:"initBytes"`
	// TargetUTCUS 保留调用者所求时刻，供播放器丢弃恢复点之前的样本。
	TargetUTCUS int64 `json:"targetUtcUs"`
	// PartUTCUS 是目标所属 IDR 的 UTC，通常早于用户请求时刻。
	PartUTCUS int64 `json:"partUtcUs"`
	// Fragment 给出整个可恢复 GOP 的范围及摘要，不能任意截成 NAL。
	Fragment Fragment `json:"fragment"`
}

// Query 在真实已挂载介质上读取有界分页，返回左闭右开时间交集。
// 目录检查与实际读取独立于录像启停，查询不会启动录制。
func Query(ctx context.Context, options storage.Options, from, to int64, limit int, after string) (Page, error) {
	// 公开入口始终走真实块设备与挂载检查，不存在配置可启用的临时目录后端。
	// 目录描述符只属于本次调用，返回前释放；无需取得录像写入锁。
	// 原子索引快照使读者可以与唯一写入者并行。
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return Page{}, err
	}
	defer dir.Close()
	return query(ctx, dir, from, to, limit, after)
}

// query 的文件系统替身仅用于测试；公开 Query 始终验证真实挂载。
// 保存最多 limit+1 条结果，扫描数量上限避免失控目录长期占用资源。
func query(ctx context.Context, dir directory, from, to int64, limit int, after string) (Page, error) {
	// 查询返回的是提交事实，不是摄像头许可或播放器授权。
	// 初始化为空数组以区分正常无录像与读取失败；错误必须单独返回。
	page := Page{Clips: make([]Clip, 0)}
	if err := ctx.Err(); err != nil {
		return page, err
	}
	// 范围为 UTC 微秒左闭右开，游标只接受本应用稳定标识。
	// limit 同时限制结果对象和每次返回体，不允许零表示无限。
	if from < MinUTCUS || to > MaxUTCUS || to <= from || limit < 1 || limit > 128 || after != "" && !recordID.MatchString(after) {
		return page, errors.New("invalid recording query interval, limit or cursor")
	}
	// 目录由固定批次遍历；可取消点在每条目录项，避免无界 CPU 扫描。
	// 介质内核 I/O 本身仍可能阻塞，context 不能强行终止内核文件系统调用。
	// 扫描上限独立于配置，损坏或异常目录不能无限占用查询资源。
	scanned := 0
	err := dir.Names(func(name string) error {
		if err := ctx.Err(); err != nil {
			return err
		}
		// 只有正式 .idx 是提交入口，.idx.tmp 和 .deleting 均不可见。
		// 正在循环删除的录像先退出查询集合，避免继续生成悬空条目。
		if !strings.HasSuffix(name, ".idx") {
			return nil
		}
		id := strings.TrimSuffix(name, ".idx")
		if !recordID.MatchString(id) || id <= after {
			return nil
		}
		scanned++
		if scanned > 16400 {
			return errors.New("recording query scan budget exhausted")
		}
		// 并发删除可能发生在列名之后，ENOENT 视为该条已经退出覆盖。
		// 其他解析、权限和损坏错误必须报告，不能伪装成正常空结果。
		index, err := readIndex(dir, id)
		// 与循环删除竞争时可跳过刚刚消失的索引，其他错误明确报告。
		if os.IsNotExist(err) {
			return nil
		}
		if err != nil {
			return err
		}
		if index.EndUTCUS <= from || index.StartUTCUS >= to || len(index.Fragments) == 0 {
			return nil
		}
		file, err := openIndexedMedia(dir, index)
		if os.IsNotExist(err) {
			return nil
		}
		if err != nil {
			return err
		}
		// 活动 partial 可以比索引长，但不能比已提交前缀短。
		// 本查询只检查存在性和长度；分片摘要在恢复及后续实际读取时使用。
		// 返回偏移不是允许客户端越过已提交边界的授权。
		stat, err := file.Stat()
		file.Close()
		if err != nil {
			return err
		}
		if stat.Size() < int64(index.Bytes) {
			return errors.New("indexed media shorter than committed range")
		}
		// 目录读取顺序不稳定，保留最早的 limit+1 条候选再排序。
		// 多出的一个条目仅用于判断还有下一页，不把整个卡目录常驻内存。
		page.Clips = append(page.Clips, Clip{ID: id, Mode: index.Mode, StartUTCUS: index.StartUTCUS, EndUTCUS: index.EndUTCUS, Bytes: index.Bytes, Complete: index.Complete})
		sort.Slice(page.Clips, func(i, j int) bool { return page.Clips[i].ID < page.Clips[j].ID })
		if len(page.Clips) > limit+1 {
			page.Clips = page.Clips[:limit+1]
		}
		return nil
	})
	if err != nil {
		return page, err
	}
	// 游标取当前页最后一条 ID，下一次采用严格大于比较。
	// 循环删除旧文件不会导致后续页重新返回已经交付过的 ID。
	if len(page.Clips) > limit {
		page.Clips = page.Clips[:limit]
		page.NextCursor = page.Clips[len(page.Clips)-1].ID
	}
	return page, nil
}

// openIndexedMedia 兼容文件发布与索引提交之间的短暂名称切换。
// 两种名称都通过同一固定目录打开，绝不接受调用方路径。
func openIndexedMedia(dir directory, index Index) (*os.File, error) {
	// 完成索引先于媒体重命名，因此短暂窗口内 complete 文件仍可能叫 partial。
	// 先尝试最终名称，再兼容活动名称，两个打开都使用同一固定目录。
	file, err := dir.Open(index.ID+".mp4", false)
	if errors.Is(err, os.ErrNotExist) {
		return dir.Open(index.ID+".partial", false)
	}
	return file, err
}

// Locate 查找目标时刻所在的 IDR 分片，落在缺口时明确失败。
// 不扫描整个 MP4，也不把目标静默替换为邻近但无关的录像。
func Locate(ctx context.Context, options storage.Options, target int64) (Location, error) {
	// 目标时刻定位不启动媒体源，不读取应用密钥，也不连接平台。
	// 返回的是从 IDR 开始的整个分片，播放器仍需从恢复点解码到目标。
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return Location{}, err
	}
	defer dir.Close()
	return locate(ctx, dir, target)
}

// locate 按合法单文件的最大覆盖窗口分页查询候选索引。
// 窗口包含最大十五分钟目标及 GOP 对齐余量，与索引时长校验共用上限。
func locate(ctx context.Context, dir directory, target int64) (Location, error) {
	if target < MinUTCUS || target >= MaxUTCUS {
		return Location{}, errors.New("recording seek time outside supported range")
	}
	from := target - MaxIndexDurationUS
	if from < MinUTCUS {
		from = MinUTCUS
	}
	// 一次查询最多 128 条，但短片或校时重叠可能产生更多候选。
	// 分页上限覆盖整个合法目录预算，不能只查第一页便错误声称没有录像。
	// 每页仍使用相同范围，稳定游标确保候选向前推进。
	cursor := ""
	for pageNumber := 0; pageNumber < 130; pageNumber++ {
		page, err := query(ctx, dir, from, target+1, 128, cursor)
		if err != nil {
			return Location{}, err
		}
		for _, clip := range page.Clips {
			if target < clip.StartUTCUS || target >= clip.EndUTCUS {
				continue
			}
			index, err := readIndex(dir, clip.ID)
			if err != nil {
				return Location{}, err
			}
			// 文件起止是外边界，真正命中必须落在某个已提交分片范围内。
			// 间隔缺口明确报错，不把目标静默移到后一段录像。
			relative := uint64(target - index.StartUTCUS)
			for _, part := range index.Fragments {
				if relative >= part.StartUS && relative < part.EndUS {
					return Location{ID: clip.ID, InitBytes: index.InitBytes, TargetUTCUS: target, PartUTCUS: index.StartUTCUS + int64(part.StartUS), Fragment: part}, nil
				}
			}
		}
		if page.NextCursor == "" {
			break
		}
		cursor = page.NextCursor
	}
	return Location{}, errors.New("no committed recording covers the requested time")
}
