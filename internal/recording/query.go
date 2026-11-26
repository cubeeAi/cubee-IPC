// 查询读取已提交索引，输出稳定标识和时间区间，不向客户端暴露绝对路径。
// 本文件不启动 HTTP 服务、MQTT 连接或媒体采集。
// 查询只依赖写入时保存的时间与字节偏移，无需对整个 MP4 逐帧扫描。
// 日期视图可把一天换算为带时区的 UTC 半开区间，再分页获取片段摘要。
// 时间轴应进一步使用分片范围展示内部缺口，文件外边界不保证每个微秒都有样本。
// 一次结果不是目录快照锁；循环覆盖可以在下一次读取前淘汰该文件。
// 客户端需要将文件已回收作为正常失效处理，不能缓存永久有效的路径。
// 未来实际媒体读取应有有界读取保护和期限，目前只提供元数据查询。
// 本地 CLI 未开放远程端口，正式回放协议仍需平台鉴权和资源合同。
// 录制过程中可查询已经提交的媒体前缀，覆盖随正式索引更新。
// 底层 mount ID 在每次打开前核对，插卡代际变化必须重新建立目录对象。
package recording

import (
	"context"
	"errors"
	"os"
	"slices"
	"strconv"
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

// query 先用文件名排除时间窗外的索引，再按游标顺序检查本页及一条后续记录。
// 每页单独取当前目录的候选名称，循环回收与新提交仍可发生在两页之间。
// 所有返回条目都经过正式索引和已提交媒体长度校验，活动片段仍按已提交前缀查询。
func query(ctx context.Context, dir directory, from, to int64, limit int, after string) (Page, error) {
	page := Page{Clips: make([]Clip, 0)} // 空结果仍编码为数组，保持 CLI JSON 约定。
	if err := ctx.Err(); err != nil {
		return page, err
	}
	// 范围为 UTC 微秒左闭右开；游标仍使用稳定的物理文件 ID。
	if from < MinUTCUS || to > MaxUTCUS || to <= from || limit < 1 || limit > 128 || after != "" && !recordID.MatchString(after) {
		return page, errors.New("invalid recording query interval, limit or cursor")
	}
	ids, err := queryCandidateIDs(ctx, dir, from, to, after) // 目录流在打开单个索引前已释放。
	if err != nil {
		return page, err
	}
	for _, id := range ids {
		if err := ctx.Err(); err != nil {
			return page, err
		}
		index, err := readQueryIndex(dir, id, from, to)
		if err != nil {
			return page, err
		}
		if len(index.Fragments) == 0 { // 已消失、尚未有 GOP 或实际范围无交集的候选都不可入页。
			continue
		}
		visible, err := checkQueryMedia(dir, index)
		if err != nil {
			return page, err
		}
		if !visible {
			continue
		}
		// 只有确认多一条可用录像才发布游标；下一页严格从当前页最后一条之后开始。
		if len(page.Clips) == limit {
			page.NextCursor = page.Clips[len(page.Clips)-1].ID
			break
		}
		page.Clips = append(page.Clips, Clip{ID: id, Mode: index.Mode, StartUTCUS: index.StartUTCUS, EndUTCUS: index.EndUTCUS, Bytes: index.Bytes, Complete: index.Complete})
	}
	return page, nil
}

// queryCandidateIDs 枚举有界的正式索引名称；目录在并发改名时可能重复给出同一物理 ID。
// 文件名起点仅用于排除不可能相交的文件。Index.Validate 会复核起点和实际时长。
// 列名与正式索引读取分开，排序只保留候选字符串，不持有解码后的索引。
func queryCandidateIDs(ctx context.Context, dir directory, from, to int64, after string) ([]string, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	var ids []string                      // 候选数量上限同时约束排序所需的内存。
	scanned := 0                          // 预算沿用游标之后的受管索引总数，时间过滤只缩小候选集合。
	earliest := from - MaxIndexDurationUS // 恰好在 from 结束的段与左闭右开窗口无交集。
	err := dir.Names(func(name string) error {
		// 每个目录项都可响应超时，已经阻塞在内核中的读取仍由系统调用返回。
		if err := ctx.Err(); err != nil {
			return err
		}
		// 扫描范围与目录自然顺序无关，必须排除已经由游标覆盖的物理 ID。
		id, ok := strings.CutSuffix(name, ".idx") // 临时提交和墓碑有各自的事务所有者。
		if !ok || id <= after || !recordID.MatchString(id) {
			return nil
		}
		scanned++
		if scanned > 16384+16 { // 允许合法历史上限及有限的过渡文件。
			return errors.New("recording query scan budget exhausted")
		}
		// 物理 ID 的定宽起点和下方 ID 排序共用同一个时间坐标。
		start, err := strconv.ParseInt(id[4:24], 10, 64) // 超出 int64 的正时间戳无法与合法 UTC 窗口相交。
		if err == nil && start > earliest && start < to {
			ids = append(ids, id)
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	slices.Sort(ids)                // 同微秒起点按随机后缀排序，沿用原游标顺序。
	return slices.Compact(ids), nil // 索引原子替换期间同一物理名也只进入本页一次。
}

// readQueryIndex 读取并核对候选的真实提交范围；空索引表示本次查询无需继续检查媒体。
// 完整解析仍验证业务版本、物理身份和分片边界，损坏的候选必须报告读取错误。
func readQueryIndex(dir directory, id string, from, to int64) (Index, error) {
	index, err := readIndex(dir, id)
	if errors.Is(err, os.ErrNotExist) { // 列名后被循环回收视为已退出覆盖，包含生产目录包装的 ENOENT。
		return Index{}, nil
	}
	if err != nil {
		return Index{}, err
	}
	// 较短或尚未完成的物理段可能远早于文件名预筛使用的时长上限。
	if index.EndUTCUS <= from || index.StartUTCUS >= to || len(index.Fragments) == 0 {
		return Index{}, nil
	}
	return index, nil
}

// checkQueryMedia 核对正式 MP4 或活动 partial 仍存在且大小覆盖已提交边界。
// 较长的活动文件只暴露索引承诺的前缀，分片摘要由媒体读取和恢复流程验证。
func checkQueryMedia(dir directory, index Index) (bool, error) {
	file, err := openIndexedMedia(dir, index)
	if errors.Is(err, os.ErrNotExist) { // 循环回收可在读取索引后移除媒体。
		return false, nil
	}
	if err != nil {
		return false, err
	}
	stat, err := file.Stat() // 通过已打开的文件句柄检查长度，避免按名字复核另一份媒体。
	if err = errors.Join(err, file.Close()); err != nil {
		return false, err
	}
	if stat.Size() < int64(index.Bytes) {
		return false, errors.New("indexed media shorter than committed range")
	}
	return true, nil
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

// locate 枚举一次可能覆盖目标的物理段，并按原分页顺序选择首个匹配的已提交 GOP。
// 只核对实际命中分片的媒体，文件外边界内的采集缺口仍返回无覆盖。
// 重叠的 UTC 区间按物理 ID 顺序逐段查找，允许同刻校时或跨模式切换留下的历史。
func locate(ctx context.Context, dir directory, target int64) (Location, error) {
	if target < MinUTCUS || target >= MaxUTCUS {
		return Location{}, errors.New("recording seek time outside supported range")
	}
	// 微秒精度下，查询一个单位的半开区间即验证单个目标时刻。
	ids, err := queryCandidateIDs(ctx, dir, target, target+1, "")
	if err != nil {
		return Location{}, err
	}
	for _, id := range ids {
		if err := ctx.Err(); err != nil {
			return Location{}, err
		}
		index, err := readQueryIndex(dir, id, target, target+1)
		if err != nil {
			return Location{}, err
		}
		if len(index.Fragments) == 0 {
			continue
		}
		// 分片有序，同一时刻若落进多个分片，沿用首个命中的 IDR。
		relative := uint64(target - index.StartUTCUS) // 时间交集检查已保证相减非负。
		number := slices.IndexFunc(index.Fragments, func(part Fragment) bool {
			return relative >= part.StartUS && relative < part.EndUS
		})
		if number < 0 {
			continue // 目标在 GOP 缺口时继续检查其它可能同刻录制的段。
		}
		// 复用已解码索引校验媒体大小与已提交字节，避免同段解析两次。
		visible, err := checkQueryMedia(dir, index)
		if err != nil {
			return Location{}, err
		}
		if visible {
			part := index.Fragments[number] // 输出带回真实 IDR 起点，保留调用者原始微秒目标。
			return Location{ID: id, InitBytes: index.InitBytes, TargetUTCUS: target, PartUTCUS: index.StartUTCUS + int64(part.StartUS), Fragment: part}, nil
		}
	}
	return Location{}, errors.New("no committed recording covers the requested time")
}
