// 录像报告以可信设备身份与 recordingId 定位，而不是文件路径。
// 本地文件 ID 只参与描述符相对寻址和循环回收。
// 全时段与逻辑事件分别取得 128 位随机业务身份，事件内各物理段共享该值。
// 全时录像完成段对应一条逻辑记录，不汇总成进行中的长记录。
// 检测标记来自与本段相交的实测结果；没有命中时编码为空数组。
// 仅有封面不代表有可播放视频，报告来源只来自已提交分片。
// 每个分片起于实际 IDR，缺失参考链的输入不会进入覆盖。
// coverage 的起止来自采集 PTS 到 UTC 的既有映射。
// 平台使用毫秒文本，本地精确分片索引仍保留微秒事实。
// 逻辑起止只是总边界，内部缺口必须在 ranges 中继续存在。
// 区间合并消除不足一毫秒的量化尾差，达到一毫秒的真实缺口继续保留。
// 每个事件包至多包含三十二个来源区间。
// 分包总数在事实完成后确定，索引完成之前不发布最终事件。
// 每个分包都有独立但稳定的 messageId。
// 原始 timestamp 和 JSON 字节随完成索引冻结。
// 再次发送只恢复冻结字节，不能以当前时间刷新历史事实。
// 独立 event 文件构成 TF 上的可靠发件箱。
// 视频循环覆盖不授权删除未确认的业务报告。
// sent 文件只保存下一未确认的分包序号。
// 只有真实 Publish 确认后才能推进 sent 进度。
// 进度保存失败时允许重复发送，不能直接假定平台已经接收。
// 平台依赖稳定业务身份去重，MQTT packetId 不承担该职责。
// 事件文件有单项字节、总字节和条数三层容量限制。
// 容量耗尽时拒绝新关键提交，保留已有未确认事实。
// 磁盘枚举按有界快照分页，不把所有载荷同时读入内存。
// 每次扫描期间媒体可能被删除，业务报告仍由独立文件持有。
// 索引已发完时保留完成进度，恢复不能再次创建同一发件箱条目。
// 原子快照使用同目录临时文件、文件同步和目录同步。
// 任何中间阶段失败都保留明确错误，不把 rename 等同于耐久。
// 读取磁盘内容也必须验证事件类型、身份、分包和大小。
// 本模块没有 HTTP、COS、房间 Token 或媒体下载接口。
// 平台对本地来源失效的更新合同延期，不在这里发明消息。
// 完成录像的业务报告与物理文件名分离，只有已提交事实才能冻结上报。
// 原始报文和发送进度保存在 TF，网络不可用不占用录像实时队列。
package recording

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
	"io"
	"os"
	"sort"
	"strconv"
	"strings"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// coverage 是真实可播的左闭右开区间，不把文件总边界当作连续覆盖。
// 字段使用正式 UTC 毫秒表示，媒体容器仍保留微秒时基。
type coverage struct {
	Start string `json:"startAt"`
	End   string `json:"endAt"`
}

// indexEvent 只携带物模型定义的事件字段，不携带设备凭据与路径。
// 设备归属由认证 Topic 决定，params 不允许替换设备身份。
type indexEvent struct {
	// Event 固定 recordingIndexed，磁盘恢复不能发送其他事件类型。
	Event string `json:"eventId"`
	// Message 在完成时生成独立身份，同一包补发沿用原值。
	Message string `json:"messageId"`
	// Type 使用正式 info 枚举，不根据本地异常改造成告警。
	Type string `json:"eventType"`
	// Timestamp 是冻结时的 Unix 毫秒，区别于请求层 ts 秒。
	Timestamp int64 `json:"timestamp"`
	// Params 不接受设备标识覆盖，设备归属由认证 Topic 决定。
	Params indexParams `json:"params"`
}

// indexParams 描述已收口的逻辑录像及其本地来源。
// Detections 携带本包分配到的检测标记，和媒体覆盖分别分页。
type indexParams struct {
	// RecordingID 与物理 ID 分离，分包共享相同逻辑录像身份。
	// RecordingID 为冻结事件的共同录像身份，不能由游标替换。
	RecordingID string `json:"recordingId"`
	// Channel 为本板唯一视频通道零，不从 SDK 通道号直接透传。
	Channel int `json:"channel"`
	// Mode 区分完成的全时段与已收口的逻辑事件窗口。
	Mode string `json:"mode"`
	// Start 表示逻辑总起点；可播放覆盖仍必须以 Ranges 为准。
	Start string `json:"startAt"`
	// End 为最后真实样本结束，不能按目标片长计算。
	End string `json:"endAt"`
	// Part 是从零开始的本次分包序号，进度文件记录下一未确认包。
	Part int `json:"partIndex"`
	// Count 在录像完成后固定，所有包的公共字段必须一致。
	Count int `json:"partCount"`
	// Detections 由持久快照重建；可选行为字段仅在实际规则命中时提供。
	Detections []detectionEvent `json:"detections"`
	// Media 只描述真实落盘来源，上传图片不会新增 cloud 视频。
	Media []indexSource `json:"media"`
}

// indexSource 仅支持已实现的本地 TF，缩略图不能增加云视频来源。
// storageId 固定标识本板 TF 槽位。
type indexSource struct {
	// Source 当前固定 local，不把本地文件名写成可访问 URL。
	Source string `json:"source"`
	// Storage 当前固定 sd0，用来识别设备槽位而非卷路径。
	Storage string `json:"storageId"`
	// VolumeID 取自录像写入时的索引，缺少原始归属的旧报告继续省略。
	VolumeID string `json:"volumeId,omitempty"`
	// VideoCodec 来自源索引，未声明的历史包保持原始字段布局。
	VideoCodec media.VideoCodec `json:"videoCodec,omitempty"`
	// Ranges 每包至多三十二段；真实缺口不能被总边界覆盖。
	Ranges []coverage `json:"ranges"`
}

// utcMillis 固定输出毫秒 UTC，不受 timeZone 和 timeFormat 影响。
// 正式平台时间精度与本地精确索引分别保留。
func utcMillis(us int64) string { return time.UnixMicro(us).UTC().Format("2006-01-02T15:04:05.000Z") }

// ContinuousCoverage 按协议的一毫秒精度判断相邻覆盖是否连续。
// 容器样本时长取整可能使一个 GOP 尾部比下一个 PTS 少几十微秒。
// 这种不足一毫秒的尾差不拆成新的业务区间，也不改变本地媒体时间。
// 一毫秒及以上的缺口必须保留，不能用帧长或目标片长无限放宽。
// 使用微秒差比较可避免同一尾差因 UTC 的毫秒边界位置而时而合并。
func ContinuousCoverage(previousEnd, nextStart int64) bool {
	return nextStart <= previousEnd || nextStart-previousEnd < 1000
}

// buildReports 为新完成录像按协议精度生成已合并的覆盖报告。
// 本地仍保留逐 GOP 字节偏移和微秒边界，不能拿上报区间代替寻址。
// 已冻结旧报告只能原样恢复，不调用本函数重写相同 messageId 的内容。
func buildReports(index Index, stamp int64) ([]json.RawMessage, error) {
	return buildReportsWithPrecision(index, stamp, true)
}

// buildReportsWithPrecision 保留两种确定算法，仅用于生成新包和校验旧包。
// 新报告合并不足一毫秒尾差；旧算法只用于验证历史冻结字节。
// 两种算法共用身份、时间、字段和分包限制，不能宽松接受任意历史报文。
// 精度参数来自本地调用，不能由平台或 TF 内容选择新的放宽阈值。
// 每包仍至多三十二个独立区间，真正的缺口不因压缩包体而消失。
// 不跨缺口合并，不截断；完整 UTF-8 编码仍必须低于 16KiB。
// 调用者提供的索引必须已经冻结媒体边界。
// 本函数只读取分片元数据，不打开媒体字节。
// 起点和终点转换使用相同 UTC 规则。
// 区间分组不会把后一个片段的起点提前。
// 没有可播分片时拒绝生成全时事件。
// 公共字段在所有分包中保持一致。
// 空检测数组必须编码为 [] 而不是 null。
// 每包都带本地来源和明确 storageId。
// 完整包大小在最终 UTF-8 编码之后检查。
// 返回切片归调用者持有，后续不能修改已冻结字节。
// 不在本函数分配签名 URL 或媒体访问权限。
// 失败不会返回一半可用的分包集合。
func buildReportsWithPrecision(index Index, stamp int64, mergeRounding bool) ([]json.RawMessage, error) {
	if !businessID.MatchString(index.RecordingID) || stamp <= 0 || len(index.Fragments) == 0 {
		return nil, errors.New("recording report identity or facts missing")
	}
	var ranges []coverage
	var previousEnd int64
	for _, fragment := range index.Fragments {
		start := index.StartUTCUS + int64(fragment.StartUS)
		end := index.StartUTCUS + int64(fragment.EndUS)
		// 只有新生成报告按毫秒精度消除取整尾差；历史校验保留原算法。
		joined := start <= previousEnd
		if mergeRounding {
			joined = ContinuousCoverage(previousEnd, start)
		}
		if len(ranges) > 0 && joined {
			if end > previousEnd {
				ranges[len(ranges)-1].End = utcMillis(end)
			}
		} else {
			ranges = append(ranges, coverage{utcMillis(start), utcMillis(end)})
		}
		if end > previousEnd {
			previousEnd = end
		}
	}
	marks := make([]detectionEvent, 0, len(index.Marks))
	for _, m := range index.Marks {
		marks = append(marks, detectionEvent{m.ID, m.Target, m.Behavior, utcMillis(index.StartUTCUS + int64(m.First)), utcMillis(index.StartUTCUS + int64(m.Last)), m.Rule})
	}
	// 同一份冻结索引决定两类事实的顺序。仅含后续标记的包使用空来源列表。
	count := (max(len(ranges), len(marks)) + 31) / 32
	packets := make([]json.RawMessage, 0, count)
	for part := 0; part < count; part++ {
		lo, hi := part*32, (part+1)*32
		sources := []indexSource{}
		if lo < len(ranges) {
			sources = append(sources, indexSource{Source: "local", Storage: "sd0", VolumeID: index.VolumeID, VideoCodec: index.VideoCodec, Ranges: ranges[lo:min(hi, len(ranges))]})
		}
		detections := marks[min(lo, len(marks)):min(hi, len(marks))]
		params := indexParams{index.RecordingID, 0, "continuous", utcMillis(index.StartUTCUS), utcMillis(index.EndUTCUS),
			part, count, detections, sources}
		data, err := marshalReport(params, stamp)
		if err != nil {
			return nil, err
		}
		packets = append(packets, data)
	}
	return packets, nil
}

// marshalReport 是全时与事件录像共用的协议编码入口，限制完整 UTF-8 信封大小。
func marshalReport(params indexParams, stamp int64) (json.RawMessage, error) {
	data, err := json.Marshal(indexEvent{"recordingIndexed", fmt.Sprintf("%s:p%d", params.RecordingID, params.Part), "info", stamp, params})
	if err != nil || len(data) > 16384 {
		return nil, errors.New("recording report exceeds 16KiB")
	}
	return data, nil
}

// validateReports 防止磁盘中的原始 JSON 被改成另一种事件或身份。
// 报文重新生成后逐字节比较，确保重发身份、时间和事实永久冻结。
// 没有报告的旧索引继续按旧格式读取。
// 出现报告时间而没有分包是损坏状态。
// 有分包的索引必须已经结束追加。
// 原始报告时间须处于受支持的 UTC 范围。
// 重新构造只用于一致性校验，不替换磁盘原包。
// 同一身份的字段变化被视作冲突而非新版本。
// 校验不依赖文件当前 mtime。
// 任何分包数量不符都会使恢复失败。
func validateReports(index Index) error {
	if len(index.Reports) == 0 {
		if index.ReportedAt != 0 {
			return errors.New("recording report timestamp without packets")
		}
		return nil
	}
	if !index.Complete || index.ReportedAt < MinUTCUS/1000 || index.ReportedAt > MaxUTCUS/1000 {
		return errors.New("invalid frozen report state")
	}
	expected, err := buildReports(index, index.ReportedAt)
	if err == nil && sameReportPackets(expected, index.Reports) {
		return nil
	}
	// 旧索引可能已经以同一个 messageId 被平台接收，必须保留原始字节。
	// 只接受旧算法可逐字重建的结果，不重写索引、不重置 sent 进度。
	// 历史多区间仍可读取回放，新生成录像使用上面的合并规则。
	legacy, err := buildReportsWithPrecision(index, index.ReportedAt, false)
	if err == nil && sameReportPackets(legacy, index.Reports) {
		return nil
	}
	return errors.New("frozen recording report content mismatch")
}

// sameReportPackets 同时核对包数、顺序和完整字节，不接受部分匹配。
// 业务身份、分包身份和原始时间都由确定编码包含在比较之中。
// 比较过程不修改输入，也不会将新结果替换到历史冻结报告。
func sameReportPackets(expected, actual []json.RawMessage) bool {
	if len(expected) != len(actual) {
		return false
	}
	for i := range expected {
		if !bytes.Equal(expected[i], actual[i]) {
			return false
		}
	}
	return true
}

// PendingReport 是一个磁盘持久报告的有限内存快照。
// Part 为下一未确认分包序号，不能由 MQTT packetId 代替。
type PendingReport struct {
	// FileID 只定位本地发件箱，不发给平台作为业务身份。
	FileID      string
	RecordingID string
	// Packets 是本页独立拥有的有界原包，发送方不得修改。
	Packets []json.RawMessage
	// Part 在确认进度文件后推进，失败时允许安全重复发送。
	Part int
}

// ScanReports 单次有界枚举并按稳定文件标识分页，最多返回八条记录。
// 读取期间文件可能被循环覆盖；已经消失的项不会被推断为仍可播放。
// 每个扫描对象只在本次调用内持有目录描述符。
// ctx 取消在枚举和处理各项时分别检查。
// 稳定游标只表示本地文件顺序，不是平台业务序号。
// 枚举条数超过固定目录预算时显式失败。
// 排序不按当前墙钟重新解释历史先后。
// 一次最多装入八个记录的冻结报文。
// 部分发送记录从持久 part 位置恢复。
// 未发现进度文件时从第零包开始。
// 损坏进度不能当作已经发送完成。
// 已发完事件可以从独立发件箱删除。
// 删除视频不会导致这里构造虚假覆盖。
// 完成整轮扫描后回到起点以发现迟到完成项。
// 读取期间条目消失是合法循环覆盖交错。
// 其他介质错误保留给调用者，不偷偷换目录。
func ScanReports(ctx context.Context, options storage.Options, after string) ([]PendingReport, string, error) {
	return new(Catalog).ScanReports(ctx, options, after)
}

// ScanReports 在清理已送达文件时同步归还本挂载的上报配额。
func (c *Catalog) ScanReports(ctx context.Context, options storage.Options, after string) ([]PendingReport, string, error) {
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return nil, after, err
	}
	defer dir.Close()
	return c.scanReports(ctx, dir, after)
}

// scanReports 在调用者已固定的目录上完成一次分页；调用者负责归还目录句柄。
func (c *Catalog) scanReports(ctx context.Context, dir directory, after string) ([]PendingReport, string, error) {
	names := make([]string, 0, 128)
	err := dir.Names(func(name string) error {
		if err := ctx.Err(); err != nil {
			return err
		}
		if strings.HasSuffix(name, ".event") {
			id := strings.TrimSuffix(name, ".event")
			if reportKey(id) && id > after {
				names = append(names, id)
			}
		}
		if len(names) > 16384 {
			return errors.New("recording report scan limit exceeded")
		}
		return nil
	})
	if err != nil {
		return nil, after, err
	}
	sort.Strings(names)
	result := make([]PendingReport, 0, 8)
	cursor := after
	for _, id := range names {
		if err := ctx.Err(); err != nil {
			return nil, cursor, err
		}
		cursor = id
		// 纯检测条目没有 idx 来保留 ACK 进度。先等逻辑事务收口再公开这类条目，
		// 这样清理 .sent 后重启，也不会从残留的活动标记再次生成同一报告。
		if businessID.MatchString(id) {
			active, err := readEventMarker(dir, activeEventFile)
			if err != nil {
				return nil, cursor, err
			}
			if active == id {
				continue
			}
		}
		saved, err := readReport(dir, id)
		if errors.Is(err, os.ErrNotExist) {
			continue
		}
		if err != nil {
			return nil, cursor, err
		}
		// 缺失进度从零重发，接收方按稳定 messageId 去重。
		// 有进度但无法解析属于持久状态损坏，不能猜作已经发送完成。
		// 读取多一字节判断超限，短数字之外的尾随内容不被忽略。
		part := 0
		file, err := dir.Open(id+".sent", false)
		if err == nil {
			data, readErr := io.ReadAll(io.LimitReader(file, 17))
			closed := file.Close()
			if readErr != nil || closed != nil || len(data) > 16 {
				return nil, cursor, errors.New("invalid recording send progress")
			}
			part, err = strconv.Atoi(string(data))
			if err != nil || part < 0 || part > len(saved.Packets) {
				return nil, cursor, errors.New("invalid recording send count")
			}
		} else if !errors.Is(err, os.ErrNotExist) {
			return nil, cursor, err
		}
		// event 只有全部确认后才能回收，不能按视频是否存在提前删业务事实。
		// sent 在旧媒体仍保留时继续作为恢复门禁，防止完整索引再次入队。
		// 视频已经淘汰后两者才都可摘除；索引恢复不会再看到这个 ID。
		// 这个清理不向平台报告录像失效，失效合同本期明确延期。
		if part == len(saved.Packets) {
			if err = c.reports.remove(dir, id); err != nil && !errors.Is(err, os.ErrNotExist) {
				return nil, cursor, err
			}
			// 视频已经淘汰时，完成进度也不再需要保留为恢复门禁。
			indexFile, openErr := dir.Open(id+".idx", false)
			if errors.Is(openErr, os.ErrNotExist) {
				indexFile, openErr = dir.Open(id+eventFactsSuffix, false)
			}
			if openErr == nil {
				if err = indexFile.Close(); err != nil {
					return nil, cursor, err
				}
			} else if errors.Is(openErr, os.ErrNotExist) {
				if err = dir.Remove(id + ".sent"); err != nil && !errors.Is(err, os.ErrNotExist) {
					return nil, cursor, err
				}
			} else {
				return nil, cursor, openErr
			}
			if err = dir.Sync(); err != nil {
				return nil, cursor, err
			}
			continue
		}
		if part < len(saved.Packets) {
			result = append(result, PendingReport{id, saved.RecordingID, saved.Packets, part})
		}
		if len(result) == 8 {
			return result, cursor, nil
		}
	}
	// 一轮枚举结束后回到开头，下一次还能发现较早文件的迟到完成快照。
	return result, "", nil
}

// MarkReportSent 只在真实 PUBACK 后提交下一分包进度。
// 进度跟随独立事件保留，即使本地视频已覆盖也须确认原消息。
// 调用点必须已经收到可靠传输确认。
// part 表示下一包而不是最后一包的索引。
// 输入本地 ID 必须处于受管命名空间。
// 进度不能越过冻结分包总数。
// 没有事件文件时不制造新的报告身份。
// 临时进度文件不能覆盖其他录像的对象。
// 文件写入与同步都完成后才发布名称。
// 目录同步失败仍返回错误，允许之后重复投递。
// 视频是否仍保留不决定业务结果的确认进度。
func MarkReportSent(options storage.Options, id string, part int) error {
	if !reportKey(id) || part < 1 || part > MaxParts {
		return errors.New("invalid recording send progress")
	}
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return err
	}
	defer dir.Close()
	return markReportSent(dir, id, part)
}

// markReportSent 将单个已确认分包的进度与同一目录代际的冻结文件核对后持久化。
func markReportSent(dir directory, id string, part int) error {
	saved, err := readReport(dir, id)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	if part > len(saved.Packets) {
		return errors.New("send progress outside frozen report")
	}
	temp := id + ".sent.tmp"
	if err = dir.Remove(temp); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	file, err := dir.Open(temp, true)
	if err != nil {
		return err
	}
	_, err = file.WriteString(strconv.Itoa(part))
	if err == nil {
		err = file.Sync()
	}
	closed := file.Close()
	if err != nil || closed != nil {
		return errors.Join(err, closed)
	}
	if err = dir.Rename(temp, id+".sent", true); err != nil {
		return err
	}
	return dir.Sync()
}

// reportFile 为独立 TF 发件箱条目，冻结的包不随媒体淘汰被覆盖。
// 单条最多 256 KiB，全部条目最多 64 MiB/16384 条，满时拒绝新关键提交。
type reportFile struct {
	// First 和 Total 仅用于跨多个磁盘条目的事件；单文件与旧卡保持同一 JSON。
	// 分包信封保存全局编号，而每个 sent 进度只确认当前文件内的包。
	First       int               `json:"first,omitempty"`
	Total       int               `json:"total,omitempty"`
	RecordingID string            `json:"recordingId"`
	Packets     []json.RawMessage `json:"packets"`
}

// reportKey 全时段和事件成员可以用物理名，纯检测额外条目用原逻辑名，两类名称互斥。
func reportKey(id string) bool { return recordID.MatchString(id) || businessID.MatchString(id) }

// readReport 只读一个受管名称，不能将磁盘原文直接当成任意上行。
// 验证信封、身份、类型、分包和长度，拒绝被替换的事件载荷。
// 输入 id 仅用于固定目录中的单个叶子文件。
// 读取限额先于 JSON 反序列化，避免磁盘文件放大内存。
// 结构拒绝未知字段，不接受另一种报告形状。
// 每个原始分包还需再次核对事件信封。
// 业务 recordingId 与外层快照必须一致。
// messageId 必须由稳定业务身份和分包序号组成。
// 任何包大于上限都会拒绝整个条目。
// 返回对象只拥有自有缓冲，不借用已关闭文件。
func readReport(dir directory, id string) (reportFile, error) {
	var saved reportFile
	file, err := dir.Open(id+".event", false)
	if err != nil {
		return saved, err
	}
	data, err := io.ReadAll(io.LimitReader(file, maxOutboxEntryBytes+1))
	closed := file.Close()
	if err != nil || closed != nil || len(data) > maxOutboxEntryBytes {
		return saved, errors.New("recording outbox entry exceeds budget")
	}
	decoder := json.NewDecoder(bytes.NewReader(data))
	decoder.DisallowUnknownFields()
	if err = decoder.Decode(&saved); err != nil {
		return saved, err
	}
	if decoder.Decode(&struct{}{}) != io.EOF {
		return saved, errors.New("recording outbox trailing data")
	}
	count := len(saved.Packets)
	if businessID.MatchString(id) && id != saved.RecordingID || !businessID.MatchString(saved.RecordingID) || count < 1 || count > 16 {
		return saved, errors.New("invalid recording outbox identity")
	}
	total := saved.Total // 旧条目缺省为零，分片条目明确保存全局包数。
	if saved.First == 0 && total == 0 {
		total = count // 历史及小事件使用独立完整的单个磁盘条目。
	} else if total <= 16 || total > maxReportCount*16 || saved.First < 0 || saved.First%16 != 0 || saved.First > total-count || count != min(16, total-saved.First) {
		return saved, errors.New("invalid recording outbox partition")
	}
	seen := make(map[string]bool)
	var commonStart, commonEnd, commonMode string
	var commonStamp int64
	// 同一发件箱中的来源分片应沿用同一卷，空串表示所有媒体分片均未声明。
	var commonVolumeID string
	var commonCodec media.VideoCodec // 同一来源的所有媒体包共享同一实际编码。
	var previousEnd time.Time        // 同一磁盘条目内的范围跨 MQTT 包也须保持时间顺序。
	for n, packet := range saved.Packets {
		var event indexEvent
		if len(packet) > 16384 || cubee.DecodeJSON(packet, &event) != nil || event.Event != "recordingIndexed" || event.Type != "info" ||
			event.Timestamp < MinUTCUS/1000 || event.Timestamp > MaxUTCUS/1000 ||
			event.Params.RecordingID != saved.RecordingID || event.Params.Part != saved.First+n || event.Params.Count != total ||
			event.Message != fmt.Sprintf("%s:p%d", saved.RecordingID, saved.First+n) {
			return saved, errors.New("invalid recording outbox packet")
		}
		params := event.Params
		start, err := time.Parse(time.RFC3339Nano, params.Start)
		if err != nil {
			return saved, errors.New("invalid report start time")
		}
		end, err := time.Parse(time.RFC3339Nano, params.End)
		if err != nil || end.Before(start) || end.Equal(start) && (params.Mode != "events" || len(params.Media) > 0) || params.Channel != 0 || (params.Mode != "continuous" && params.Mode != "events") ||
			params.Detections == nil || len(params.Detections) > 32 || params.Media == nil || len(params.Media) > 1 {
			return saved, errors.New("invalid report recording facts")
		}
		if (saved.Total != 0 || businessID.MatchString(id)) && params.Mode != "events" {
			return saved, errors.New("only events may span outbox entries")
		}
		if n == 0 {
			commonStart, commonEnd, commonStamp, commonMode = params.Start, params.End, event.Timestamp, params.Mode
		}
		if params.Start != commonStart || params.End != commonEnd || event.Timestamp != commonStamp || params.Mode != commonMode {
			return saved, errors.New("inconsistent report parts")
		}
		for _, m := range params.Detections {
			if !validDetection(m.ID, m.Target, m.Behavior, m.Rule) || seen[m.ID] || !validMarkTimes(m, start, end) {
				return saved, errors.New("invalid recording detection")
			}
			seen[m.ID] = true
		}
		if len(params.Media) == 0 {
			if params.Mode != "events" && params.Part == 0 || len(params.Detections) == 0 {
				return saved, errors.New("empty report facts")
			}
			continue
		}
		src := params.Media[0]
		codec := effectiveVideoCodec(src.VideoCodec)
		if codec != media.CodecH264 && codec != media.CodecH265 || commonCodec != "" && codec != commonCodec {
			return saved, errors.New("invalid recording outbox video codec")
		}
		if src.VolumeID != "" && !storage.ValidVolumeID(src.VolumeID) || commonCodec != "" && src.VolumeID != commonVolumeID {
			return saved, errors.New("invalid recording outbox volume identity")
		}
		commonCodec, commonVolumeID = codec, src.VolumeID
		if src.Source != "local" || src.Storage != "sd0" || len(src.Ranges) < 1 || len(src.Ranges) > 32 {
			return saved, errors.New("invalid local report ranges")
		}
		previous := previousEnd
		for _, span := range src.Ranges {
			first, e := time.Parse(time.RFC3339Nano, span.Start)
			if e != nil {
				return saved, errors.New("invalid report range start")
			}
			last, e := time.Parse(time.RFC3339Nano, span.End)
			if e != nil || !last.After(first) || first.Before(previous) || first.Before(start) || last.After(end) {
				return saved, errors.New("invalid report coverage")
			}
			previous = last
		}
		previousEnd = previous
	}
	return saved, nil
}

// validMarkTimes 与录像使用同一个 UTC 毫秒时基；瞬时行为允许起止相等。
func validMarkTimes(m detectionEvent, lo, hi time.Time) bool {
	a, e := time.Parse(time.RFC3339Nano, m.Start)
	b, f := time.Parse(time.RFC3339Nano, m.End)
	return e == nil && f == nil && !a.Before(lo) && !b.Before(a) && !b.After(hi) && utcMillis(a.UnixMicro()) == m.Start && utcMillis(b.UnixMicro()) == m.End
}

const maxOutboxEntryBytes = 256 * 1024

// save 由唯一录像工作者在提交完成快照后调用。
// 已存在的冻结条目绝不换内容；恢复和重试沿用同一份事实。
// 该函数只能由持有录像写入锁的工作者调用。
// 相同本地 ID 的事件一旦存在便只核对一致性。
// 请求重试不会重新生成原始业务时间。
// 已经确认全部包的历史不能重新排入发件箱。
// 扫描占用量使用实际文件字节，不用记录数推测字节。
// 容量限制同时考虑现存条目和本次新增条目。
// 缓存满时已有记录保持不变。
// 临时文件名属于当前录像，旧临时项可重新创建。
// 最终发布不允许覆盖另一个已存在的正式事件。
// 数据同步先于名称发布，名称发布先于目录同步。
// 文件关闭失败同样阻止返回成功。
// 该函数不会因为发送成功而删除本地录像。
// 新对象只放在已固定 TF 根目录中。
func (q *reportQuota) save(dir directory, index Index) error {
	if len(index.Reports) == 0 {
		return nil
	}
	return q.saveFile(dir, index.ID, reportFile{RecordingID: index.RecordingID, Packets: index.Reports})
}

// saveFile 保存一个有界的发件箱条目。恢复已发布的一部分时，先核对冻结字节与确认进度。
// 事件分包可各自重传，文件 ID 属于物理目录，消息 ID 和 partIndex 始终属于整个事件。
func (q *reportQuota) saveFile(dir directory, id string, entry reportFile) error { // 调用者持有目录写锁，所有成员名由已验证索引生成。
	if existing, err := readReport(dir, id); err == nil {
		expected, _ := json.Marshal(entry)
		actual, _ := json.Marshal(existing)
		if !bytes.Equal(expected, actual) {
			return errors.New("recording outbox identity conflict")
		}
		return nil
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	// 完成发送的历史索引不重新入队；进度与原分包数量必须一致。
	// 网络发送者和恢复者职责不同：发送者提交进度，恢复者只读取这个证明。
	// 已确认的业务事实可以释放 event 字节，但旧索引不得再制造新消息。
	// 因此即使介质还保留视频，也不应在每次启动重新通知同一录像。
	progress, err := dir.Open(id+".sent", false)
	if err == nil {
		data, readErr := io.ReadAll(io.LimitReader(progress, 17))
		closed := progress.Close()
		if readErr != nil || closed != nil {
			return errors.Join(readErr, closed)
		}
		count, e := strconv.Atoi(string(data))
		if e != nil || count < 0 || count > len(entry.Packets) {
			return errors.New("invalid completed report progress")
		}
		if count == len(entry.Packets) {
			return nil
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	data, err := json.Marshal(entry)
	if err != nil || len(data) > maxOutboxEntryBytes {
		return errors.New("recording outbox entry exceeds budget")
	}
	// 容量控制针对独立可靠发件箱，不把正常视频覆盖当作清理未确认消息授权。
	// 文件计数限制目录规模，字节限制约束持久缓存，两者不能相互替代。
	// 达到任一限制都拒绝本次新关键提交，已有消息保持原身份和次序。
	// 上层停止尝试并可在网络恢复释放空间后重试，不能覆盖旧消息腾位置。
	// 唯一写者和发送者采用同一把锁，删除不会与初始统计或发布后的计数相互穿插。
	q.mu.Lock()
	defer q.mu.Unlock() // 后续名称发布和计数推进共同完成后，再允许发送者归还配额。
	if err := q.reserve(dir, int64(len(data))); err != nil {
		return err
	}
	temp := id + ".event.tmp"
	if err = dir.Remove(temp); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	file, err := dir.Open(temp, true)
	if err != nil {
		return err
	}
	_, err = file.Write(data)
	if err == nil {
		err = file.Sync()
	}
	closed := file.Close()
	if err != nil || closed != nil {
		return errors.Join(err, closed)
	}
	if err = dir.Rename(temp, id+".event", false); err != nil {
		return err
	}
	// rename 已改变可见集合。即使后续目录同步失败，重开写者也会从磁盘重建。
	q.count++
	q.bytes += int64(len(data))
	return dir.Sync()
}
