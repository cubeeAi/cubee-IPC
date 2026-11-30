// 时间索引只记录元数据、提交边界和分片摘要，不写入媒体内容。
// 查询依据采集时钟到 UTC 的映射，不使用文件修改时间。
// 索引和媒体是两个对象，不能把一次 JSON 写入当作原子双文件提交。
// 写入器先同步媒体，再以新快照替换旧索引，Bytes 表达唯一可见前缀。
// Complete 表示逻辑结束；物理文件名在下一步从 partial 原子转为 mp4。
// 因此读取者必须兼容名称切换窗口，恢复者必须核对已声明边界。
// schema 1 保留旧视频读兼容，schema 2 显式记录业务身份、AAC 和冻结报告。
// UTC 起止用于检索，CaptureStartUS 与 fragment 时间用于容器 seek。
// 摘要是故障检测值而非访问凭据，不能据此绕过远程回放授权。
// 播放目标落在无覆盖区间时，应报告缺口，不能凭文件外边界补出视频。
// 所有数值都在分配媒体缓冲前校验，损坏索引不得放大内存或触发路径逃逸。
package recording

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"regexp"
	"strconv"

	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// businessID 独立于物理文件名，只携带随机代际，不泄漏本地目录。
// 循环删除以后也不能把同一个逻辑身份再分配给新录像。
var businessID = regexp.MustCompile("^rec-[0-9a-f]{32}$")

// recordID 限定物理文件命名空间；普通用户文件不属于清理目标。
var recordID = regexp.MustCompile("^rec-[0-9]{20}-[0-9a-f]{16}$")

// Fragment 描述一个从 IDR 开始的完整 moof/mdat。
// StartUS/EndUS 使用文件内微秒时基，范围为左闭右开。
type Fragment struct {
	// Offset/Length 是实际文件范围，不能指向未提交尾部。
	Offset uint64 `json:"offset"`
	Length uint32 `json:"length"`
	// StartUS/EndUS 对应 tfdt 与样本时长总和，不能依赖帧序号估算。
	StartUS uint64 `json:"startUs"`
	EndUS   uint64 `json:"endUs"`
	// SHA256 用于恢复及按需读取时发现截断或陈旧簇数据。
	SHA256 string `json:"sha256"`
	// 样本数用于恢复时核对 trun，不能仅凭 box 长度认定片段完整。
	Samples uint32 `json:"samples"`
	// VideoOnly 标记已声明 AAC 轨的文件中未追加新音频包的分片。
	VideoOnly bool `json:"videoOnly,omitempty"`
}

// Index 是一个文件的有界原子快照，媒体先同步，索引后发布。
// Complete=false 时仅 Bytes 之前的完整分片对查询可见。
// ClockMapping 明确 UTC 是在接收完整 AU 时对生产者 PTS 建立的锚点。
type Index struct {
	// Marks 记录采集时间与录像的交集，断电恢复以最近持久快照为准。
	Marks []detectionMark `json:"marks,omitempty"`
	// RecordingID 是独立业务身份，与物理名称无关且覆盖后也不复用。
	RecordingID string `json:"recordingId,omitempty"`
	// VolumeID 随物理段首次提交持久化，恢复和补报均沿用原始写入卷。
	VolumeID string `json:"volumeId,omitempty"`
	// Reports 保存完成全时段的冻结包。事件段按同一身份收口后写入独立发件箱。
	Reports    []json.RawMessage `json:"reports,omitempty"`
	ReportedAt int64             `json:"reportedAt,omitempty"`

	// Audio 标记本文件实际含 AAC 轨道，旧视频索引缺省为 false。
	Audio bool `json:"audio,omitempty"`
	// VideoCodec 取自实际落盘轨道。历史索引无此字段，按 H.264 读取。
	VideoCodec media.VideoCodec `json:"videoCodec,omitempty"`

	// SchemaVersion 固定索引协议版本，读取者遇到新版本必须明确拒绝。
	SchemaVersion int `json:"schemaVersion"`
	// ID 同时关联索引和媒体名称；随机后缀防止校时后同刻覆盖。
	ID string `json:"id"`
	// Mode 描述历史文件归属，循环清理不按模式另建保留池。
	Mode string `json:"mode"`
	// StartUTCUS 是文件首个 IDR 在当前时钟映射中的 UTC 微秒值。
	StartUTCUS int64 `json:"startUtcUs"`
	// EndUTCUS 为最后已提交样本的结束时刻，采用左闭右开区间。
	EndUTCUS int64 `json:"endUtcUs"`
	// CaptureStartUS 保留生产者原始 PTS，供文件内 tfdt 计算相对时间。
	CaptureStartUS uint64 `json:"captureStartUs"`
	// ClockMapping 公开接收锚点的语义，避免将软件接收时刻当成曝光时刻。
	ClockMapping string `json:"clockMapping"`
	// TimeScale 固定每秒一百万单位，与 C 视频协议的微秒时基一致。
	TimeScale uint32 `json:"timeScale"`
	// 初始化块包含实际视频恢复参数与已启用时的 AAC 配置。
	InitBytes  uint32 `json:"initBytes"`
	InitSHA256 string `json:"initSha256"`
	// Bytes 是索引可见边界，文件可能存在尚未提交的尾部。
	Bytes uint64 `json:"bytes"`
	// Complete 仅在停止追加并提交快照后置真，不能代表卡的物理断电保证。
	Complete bool `json:"complete"`
	// Reason 记录正常轮转、停机或恢复原因，不包含设备凭据及媒体内容。
	Reason string `json:"reason,omitempty"`
	// Fragments 保存已追加的完整 GOP；数量受 MaxParts 固定约束。
	Fragments []Fragment `json:"fragments"`
}

// Validate 拒绝损坏、跨文件、整数越界和不连续字节范围。
// 时间上允许采集产生微小缺口，但不能回退或超出单文件预算。
func (index Index) Validate(id string) error {
	if !recordID.MatchString(id) || index.ID != id || (index.SchemaVersion < 1 || index.SchemaVersion > 3) {
		return errors.New("invalid recording index identity or version")
	}
	// 版本二引入独立业务身份和可选 AAC，旧版本不能伪装这些新字段。
	if index.SchemaVersion >= 2 && !businessID.MatchString(index.RecordingID) {
		return errors.New("invalid recording business identity")
	}
	if index.SchemaVersion == 1 && (index.Audio || index.VideoCodec != "" || index.RecordingID != "" || index.VolumeID != "" || len(index.Reports) > 0) {
		return errors.New("new recording fields require index schema 2")
	}
	// 历史索引缺少卷标识时保持未知。新索引只能保存协议允许的 FAT 序列。
	if index.VolumeID != "" && !storage.ValidVolumeID(index.VolumeID) {
		return errors.New("invalid recording index volume identity")
	}
	if codec := effectiveVideoCodec(index.VideoCodec); codec != media.CodecH264 && codec != media.CodecH265 {
		return errors.New("invalid recording index video codec")
	}
	// 文件标识中的冗余起始时间必须与索引一致，损坏索引不能重排覆盖顺序。
	stamped, stampErr := strconv.ParseInt(id[4:24], 10, 64)
	if stampErr != nil || stamped != index.StartUTCUS {
		return errors.New("recording identity/UTC mismatch")
	}
	// 复数 events 使用共享业务身份，分段索引不能携带独立的上报包。
	// 旧版单数 event 的读入规则保留，不能把它解释为新事件成员。
	if index.Mode == "events" && (index.SchemaVersion != 3 || len(index.Reports) != 0 || index.ReportedAt != 0) {
		return errors.New("invalid event segment schema or report") // 防止物理事件段冒用独立完成报告。
	}
	if index.Mode != "continuous" && index.Mode != "event" && index.Mode != "events" {
		return errors.New("invalid recording index mode")
	}
	if index.StartUTCUS < MinUTCUS || index.EndUTCUS > MaxUTCUS || index.EndUTCUS < index.StartUTCUS {
		return errors.New("invalid recording UTC interval")
	}
	// 目前媒体没有 B 帧，文件时间基与采集 PTS 使用相同微秒单位。
	// 拒绝未知映射避免客户端把 RTP 时钟或文件 mtime 错当 UTC。
	if index.TimeScale != 1000000 || index.ClockMapping != "producer_pts_to_receive_utc" {
		return errors.New("unsupported recording clock mapping")
	}
	if index.InitBytes == 0 || index.InitBytes > 65536 || !digest(index.InitSHA256) || len(index.Fragments) > MaxParts {
		return errors.New("invalid recording initialization or index limit")
	}
	// 从初始化块末尾累加实际字节，每个分片必须紧接前一块。
	// 所有长度先限额再求和，后续 ReadAt 与分配才有可信边界。
	// 索引不允许跳过隐藏字节或指向其他文件中的数据。
	offset := uint64(index.InitBytes)
	// 索引不按媒体目标时长假设连续，而是逐条保留实际采集区间。
	// 下游平台分包从同一片段表构造，不能另造一条更宽的逻辑覆盖。
	// 先验证全部偏移与长度，再让恢复器分配某个片段的读取缓冲。
	var previousStart uint64
	for n, part := range index.Fragments {
		if part.Offset != offset || part.Length == 0 || part.Length > MaxGOPBytes+65536 || part.EndUS <= part.StartUS || part.EndUS > MaxIndexDurationUS || !digest(part.SHA256) || part.Samples == 0 || part.Samples > MaxGOPFrames || part.VideoOnly && !index.Audio {
			return errors.New("invalid recording fragment")
		}
		if n == 0 && part.StartUS != 0 || n > 0 && part.StartUS <= previousStart {
			return errors.New("non-monotonic recording fragment time")
		}
		previousStart = part.StartUS
		offset += uint64(part.Length)
		if offset > MaxFileBytes+MaxGOPBytes {
			return errors.New("recording file exceeds budget")
		}
	}
	if offset != index.Bytes {
		return errors.New("recording committed byte boundary mismatch")
	}
	// 空初始化快照的结束时间等于开始时间，不构成可播放覆盖。
	// 有媒体时以最后样本结束为准，目标时长不能补齐真实缺口。
	var duration uint64
	if len(index.Fragments) > 0 {
		duration = index.Fragments[len(index.Fragments)-1].EndUS
	}
	if index.EndUTCUS-index.StartUTCUS != int64(duration) {
		return errors.New("recording UTC/media duration mismatch")
	}
	if len(index.Marks) > 512 || (index.SchemaVersion < 3 && len(index.Marks) != 0) {
		return errors.New("invalid detection index budget or schema")
	}
	if len(index.Marks) > 0 {
		seen := make(map[string]bool, len(index.Marks))
		for _, m := range index.Marks {
			if seen[m.ID] || !validDetection(m.ID, m.Target, m.Behavior, m.Rule) || m.Last < m.First || m.First >= duration || m.Last > duration {
				return errors.New("invalid detection index interval or identity")
			}
			seen[m.ID] = true
		}
	}
	return validateReports(index)
}

// digest 只接受固定长度十六进制摘要，不把任意字符串当作校验值。
func digest(value string) bool {
	if len(value) != 64 {
		return false
	}
	for _, c := range value {
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f') {
			return false
		}
	}
	return true
}

// decodeIndex 限制输入字节并拒绝未知字段及多个 JSON 对象。
// 解析失败不能用文件名或 mtime 构造成功索引。
func decodeIndex(reader io.Reader, id string) (Index, error) {
	var index Index
	data, err := io.ReadAll(io.LimitReader(reader, MaxIndexBytes+1))
	if err != nil || len(data) > MaxIndexBytes {
		return index, errors.New("recording index exceeds read budget")
	}
	// 限制器多读一字节以区分恰好达到预算与实际超限。
	// 拒绝未知字段可以使版本升级显式失败，避免旧程序错误理解新语义。
	// 读取者不接受尾随第二对象，防止损坏快照被部分解析成成功。
	decoder := json.NewDecoder(bytes.NewReader(data))
	decoder.DisallowUnknownFields()
	if err = decoder.Decode(&index); err != nil {
		return index, fmt.Errorf("decode recording index: %w", err)
	}
	if decoder.Decode(new(any)) != io.EOF {
		return index, errors.New("recording index has trailing data")
	}
	return index, index.Validate(id)
}
