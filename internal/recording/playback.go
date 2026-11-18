// 回放读取只使用完成的逻辑录像身份，不接受网络提供的文件名或偏移。
// 每次只缓存一个受限 GOP；文件在读取完成后立即关闭，不阻碍循环回收。
package recording

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"io"
	"os"
	"strings"
	"time"

	"github.com/bluenviron/mediacommon/v2/pkg/codecs/h264"
	"github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"
	"github.com/bluenviron/mediacommon/v2/pkg/formats/mp4/codecs"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// PlaybackError 只携带协议错误码，不能把文件名或介质内容返回网络。
// Code 只取正式回放错误码，底层路径和原始文件内容不出设备。
// 错误对象不授予重试或换卡许可，调用者仍需检查会话状态。
type PlaybackError struct{ Code string }

// Error 返回可审计且不含用户媒体的稳定错误码。
func (e *PlaybackError) Error() string { return e.Code }

// PlaybackCode 提取读取失败原因；取消由调用者的代次状态机单独处理。
func PlaybackCode(err error) string {
	var e *PlaybackError
	if errors.As(err, &e) {
		return e.Code
	}
	return "MEDIA_CORRUPT"
}

// PlaybackRange 是实际有媒体的 UTC 左闭右开区间。
// 字段按正式索引的毫秒精度序列化，内部解封装仍保留微秒。
type PlaybackRange struct {
	// StartAt 不使用文件修改时间或用户所在时区。
	StartAt time.Time `json:"startAt"`
	// EndAt 不包含缺口，也不包含下一段的第一帧。
	EndAt time.Time `json:"endAt"`
}

// PlaybackInfo 是已校验的单条全时录像；不暴露物理路径。
// 这里只发布已经打开并核对的录像元数据。
// Position 是分片首个 IDR 的真实时刻，不是请求的任意帧。
// EndAt 已与本次窗口求交，播放不能越过用户指定的结束。
// HasAudio 来自已提交索引，与当前是否发送音频分别判断。
type PlaybackInfo struct {
	// RecordingID 与平台 recordingIndexed 的业务身份相同。
	RecordingID string
	// EndAt 用于限制本次窗口，Position 是实际 IDR 起点。
	EndAt, Position time.Time
	// Range 是 Position 所在的连续区间，而非整个文件外边界。
	Range PlaybackRange
	// HasAudio 来自文件初始化段，是否向观看者发送由授权及 open 意图决定。
	HasAudio bool
}

// PlaybackFrame 同时携带发送样本和真实历史时间。
// Frame 的载荷由返回值独占，不借用下一次 Next 会修改的缓冲。
// Frame 中 TimestampUS 属于容器相对时间，RTC 会另建发送时钟。
// At 是录制发生时刻，不按文件读取速度推进。
// Range 维持同一连续覆盖的身份，跨缺口时供上层发事件。
// 单个返回值不包含文件句柄，调用方没有延长磁盘保留的能力。
type PlaybackFrame struct {
	Frame media.Frame
	// Audio 包含起点落在本视频帧时间窗的原始 AAC 样本，保留两轨的真实偏移。
	Audio []PlaybackAAC
	// At 用于界面定位，绝不能直接充当 RTP 时间戳。
	At time.Time
	// Range 用于发现跨真实缺口；同一连续区间内保持一致。
	Range PlaybackRange
}

// PlaybackAAC 保留文件中一个 1024 点 AAC-LC 样本；Payload 在调用者持有期间只读。
type PlaybackAAC struct {
	At      time.Time
	Payload []byte
}

// PlaybackReader 独占固定目录及当前分片，不持有写入锁。
// 方法由唯一读取工作者串行调用；Close 后不能继续使用。
// dir 属于本读取器，任何打开失败或 Close 都会释放。
// index 是打开时的已完成快照，循环删除通过每分片可见性复核发现。
// codec 的参数来自 moov，不能借用另一个直播会话的 SPS。
// width 和 height 经合法范围检查后才转换为 uint16。
// part 指向下次加载位置，samples 保存当前唯一分片。
// pts 随已返回的样本递增，不取操作系统墙钟。
// rangeAt 只表示当前覆盖，不能用逻辑文件总范围替代缺口。
// end 是当前播放窗口，既不回写文件也不修改平台索引。
type PlaybackReader struct {
	dir   directory
	index Index
	info  PlaybackInfo
	// codec 与尺寸来自已校验的初始化，不用现场摄像头代替。
	codec         *codecs.H264
	width, height uint16
	// part 指向下一次要读取的分片；samples 只保留一个 GOP。
	part    int
	samples []*fmp4.Sample
	// 音轨的 tfdt 以每秒 16000 个采样点计，与视频微秒时基独立。
	audio      []*fmp4.Sample
	audioTicks uint64
	pts        uint64
	rangeAt    PlaybackRange
	// end 是本次窗口，不改变索引中永久保存的真实结束时间。
	end time.Time
}

// OpenPlayback 只读核对真实挂载，再按逻辑 ID 打开已完成全时录像。
// 失败不自动挂载、格式化或退回根分区；目录所有权交给成功结果。
// options 由本地私有配置确定，网络请求不能指定分区或根目录。
// 公开入口必须先经过 OpenDirectory 的设备及挂载代际检查。
// 只读播放不申请 Store 的写锁，不妨碍同一进程继续录像。
// 目录准备、挂载和格式化不是本函数的副作用。
// 成功返回将唯一目录所有权交给读取器。
// 失败只返回稳定的存储状态，不把真实设备路径送回客户端。
func OpenPlayback(ctx context.Context, options storage.Options, id string, at, end time.Time) (*PlaybackReader, error) {
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return nil, &PlaybackError{"STORAGE_NOT_READY"}
	}
	return openPlayback(ctx, dir, id, at, end)
}

// openPlayback 接受目录所有权，所有失败路径都关闭它。
// 测试可注入临时目录，产品入口始终先核对实际 TF 卡。
// 调用时即取得 dir 所有权，错误不能遗留目录描述符。
// 按合法受管索引枚举业务身份，不从 recordingId 拼接路径。
// 遍历总目录项数有限，并在每条项前响应取消。
// 遍历顺序不决定匹配，重号业务身份按损坏处理。
// 只有完整、全时且带稳定业务身份的索引可远程播放。
// schema 1 的历史文件不能凭空补造 recordingId 冒充新上报记录。
// 时间检查先于片段分配，超范围请求不读取整段媒体。
// 请求与区间按正式毫秒精度比较，媒体内部仍保留微秒。
// 定位只在实际片段内命中，不能用文件外边界填补缺口。
// 初始化长度先由 Index.Validate 限额，再分配读取缓冲。
// 完成初始化读取立刻关闭媒体 FD，后续只暂存已验证参数。
// SHA-256 与容器轨道检查共同防止读到陈旧簇或另一份文件。
// 实际 SPS 决定尺寸，不能用硬编码直播分辨率替代历史格式。
// 目标 GOP 在构造返回前校验，后续帧转换仍由 Next 完成。
// 所有失败都保持卡内容不变，不通过删除损坏录像自愈。
func openPlayback(ctx context.Context, dir directory, id string, at, end time.Time) (*PlaybackReader, error) {
	return new(Catalog).openPlayback(ctx, dir, id, at, end)
}

// openPlayback 从当前挂载的目录表定位，首次遇到未登记的历史卡时建立完整快照。
func (c *Catalog) openPlayback(ctx context.Context, dir directory, id string, at, end time.Time) (reader *PlaybackReader, result error) {
	defer func() {
		if result != nil {
			_ = dir.Close()
		}
	}()
	if id == "" || len(id) > 256 || at.UnixMicro() < MinUTCUS || at.UnixMicro() >= MaxUTCUS {
		return nil, &PlaybackError{"BAD_PAYLOAD"}
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	generation := dir.Identity() // 相同设备节点重新挂载后属于新的寻址空间。
	c.mu.Lock()
	revision := c.revision // 记录开始查找时的版本，避免发布过时目录。
	physical := ""
	var known bool
	authoritative := c.writer == generation && c.generation == generation
	if c.generation == generation {
		physical, known = c.paths[id] // 复制字符串后立即释放锁，读者不借用可变 map。
	}
	c.mu.Unlock()
	if authoritative && !known {
		return nil, &PlaybackError{"RECORDING_NOT_FOUND"}
	} // 写者同步维护完整映射，已回收 ID 不再触发全卡扫描。
	if authoritative && physical == "" {
		return nil, &PlaybackError{"MEDIA_CORRUPT"}
	} // 持锁期间的已知重号拒绝选片。
	if physical == "" {
		// 没有写者（例如只读历史卡）时首次扫描所有正式索引，并核对重复身份。
		// 只发布完整快照；取消、坏索引、扫描与写者竞争时都不覆盖写者的更新。
		paths, err := scanPlaybackPaths(ctx, dir)
		if err != nil {
			return nil, err
		}
		var ok bool
		physical, ok = paths[id]
		c.mu.Lock()
		if revision == c.revision && (c.writer == "" || c.writer == generation) {
			// 另一张卡的读取仍可使用自己的扫描结果，不能覆盖当前写者维护的目录。
			c.paths, c.generation = paths, generation
			c.revision++
		} else if c.generation == generation && c.paths != nil {
			// 写者可能刚回收或登记重号；最新表中的结论优先于扫描期间的旧名字。
			physical, ok = c.paths[id]
		}
		c.mu.Unlock()
		if !ok { // 含删除操作的新版目录优先于扫描得到的旧位置。
			return nil, &PlaybackError{"RECORDING_NOT_FOUND"}
		}
		if physical == "" {
			return nil, &PlaybackError{"MEDIA_CORRUPT"}
		}
	}
	// 提示从不授予文件访问；墓碑、身份不符与未完成索引分别报告原协议结果。
	// 只以本地受管文件名寻址，比较索引中的业务身份后才解释请求时间窗。
	index, err := readIndex(dir, physical)
	if errors.Is(err, os.ErrNotExist) {
		return nil, &PlaybackError{"RECORDING_NOT_FOUND"}
	}
	if err != nil || index.RecordingID != id {
		return nil, &PlaybackError{"MEDIA_CORRUPT"}
	}
	if !index.Complete || index.Mode != "continuous" {
		return nil, &PlaybackError{"UNSUPPORTED_TYPE"}
	}
	logicalEnd := time.UnixMilli(index.EndUTCUS / 1000).UTC()
	if end.IsZero() {
		end = logicalEnd
	}
	if !end.After(at) || end.After(logicalEnd) {
		return nil, &PlaybackError{"RANGE_UNAVAILABLE"}
	}
	part := -1
	// 请求按上报毫秒精度匹配，避免微秒尾数使合法范围起点无法命中。
	// 定位仍回到该分片的真实 IDR，不将缺口静默映射为相邻录像。
	for n, fragment := range index.Fragments {
		start := (index.StartUTCUS + int64(fragment.StartUS)) / 1000
		stop := (index.StartUTCUS + int64(fragment.EndUS)) / 1000
		if at.UnixMilli() >= start && at.UnixMilli() < stop {
			part = n
			break
		}
	}
	// 逻辑起止相包不代表中间有帧，缺口起播必须明确失败。
	// gapPolicy 属于后续连播行为，不改变这个定位约束。
	if part < 0 {
		return nil, &PlaybackError{"RANGE_UNAVAILABLE"}
	}
	file, err := openIndexedMedia(dir, index)
	if err != nil {
		return nil, &PlaybackError{"RECORDING_NOT_FOUND"}
	}
	init := make([]byte, index.InitBytes)
	_, err = file.ReadAt(init, 0)
	closeErr := file.Close()
	if err != nil || closeErr != nil {
		return nil, &PlaybackError{"MEDIA_CORRUPT"}
	}
	sum := sha256.Sum256(init)
	if hex.EncodeToString(sum[:]) != index.InitSHA256 {
		return nil, &PlaybackError{"MEDIA_CORRUPT"}
	}
	var decoded fmp4.Init
	// 当前文件模式只允许单 H.264 或 H.264 加真实 AAC 两种初始化。
	// 即使本次选择无声，也不能把缺音轨或多出未知轨道的容器当正常文件。
	// AAC 的时基与参数必须匹配设备实际录制的固定配置。
	// 这种校验描述文件事实，不宣称回放执行器已经实现历史音频。
	// 媒体摘要与轨道合同分别检查，互相不能代替。
	// 后续每个 GOP 的轨道数量还会再次与初始化对应。
	expectedTracks := 1
	if index.Audio {
		expectedTracks = 2
	}
	if err = decoded.Unmarshal(bytes.NewReader(init)); err != nil || len(decoded.Tracks) != expectedTracks {
		return nil, &PlaybackError{"MEDIA_CORRUPT"}
	}
	codec, ok := decoded.Tracks[0].Codec.(*codecs.H264)
	if !ok || decoded.Tracks[0].ID != 1 || decoded.Tracks[0].TimeScale != 1000000 {
		return nil, &PlaybackError{"UNSUPPORTED_CODEC"}
	}
	// 即使本次无声播放，文件声明的音轨也必须与真实初始化一致。
	// 历史 AAC 的事实不授予当前执行器将其误当 Opus 发布的权限。
	if index.Audio {
		track := decoded.Tracks[1]
		aac, ok := track.Codec.(*codecs.MPEG4Audio)
		if !ok || track.ID != 2 || track.TimeScale != 16000 || aac.Config.Type != 2 || aac.Config.SampleRate != 16000 || aac.Config.ChannelConfig != 1 {
			return nil, &PlaybackError{"MEDIA_CORRUPT"}
		}
	}
	var sps h264.SPS
	// 尺寸和 profile 都来自存储的 SPS，不重新获取现场采集引用。
	if err = sps.Unmarshal(codec.SPS); err != nil || sps.Width() < 1 || sps.Width() > 4096 || sps.Height() < 1 || sps.Height() > 4096 || len(codec.PPS) > 4096 {
		return nil, &PlaybackError{"UNSUPPORTED_CODEC"}
	}
	reader = &PlaybackReader{dir: dir, index: index, codec: codec, part: part, end: end, width: uint16(sps.Width()), height: uint16(sps.Height())}
	reader.info = PlaybackInfo{RecordingID: id, EndAt: end, Position: time.UnixMicro(index.StartUTCUS + int64(index.Fragments[part].StartUS)).UTC(), HasAudio: index.Audio}
	reader.info.Range = reader.coverage(part)
	// 返回前读取并校验目标 GOP，使暂停定位也能确认恢复点真实可用。
	// 文件不跨此调用保持打开；后续只能缓存这一组有界样本。
	if err = reader.load(ctx); err != nil {
		return nil, err
	}
	return reader, nil
}

// Info 返回独立值快照，调用方不能修改索引或初始化参数。
// 返回普通值不转移目录、索引或 codec 的所有权。
// 外部持有该快照不会阻止循环覆盖，也不构成后续读取的保证。
// 该方法与 Next 一样由读取工作者串行调用。
func (r *PlaybackReader) Info() PlaybackInfo { return r.info }

// coverage 与 recordingIndexed 使用同一条协议精度连续性规则。
// 不足一毫秒的 GOP 时长取整尾差不能产生三十次虚假的回放 gap。
// 一毫秒及以上缺口仍阻断扩展，保留 gapPolicy 的实际行为。
// 输出截成毫秒，样本 PTS、展示时长和本地分片摘要保持原值。
// 区间只用于播放定位与界面状态，不包含磁盘偏移。
func (r *PlaybackReader) coverage(part int) PlaybackRange {
	first, last := part, part
	for first > 0 && ContinuousCoverage(int64(r.index.Fragments[first-1].EndUS), int64(r.index.Fragments[first].StartUS)) {
		first--
	}
	for last+1 < len(r.index.Fragments) && ContinuousCoverage(int64(r.index.Fragments[last].EndUS), int64(r.index.Fragments[last+1].StartUS)) {
		last++
	}
	return PlaybackRange{
		StartAt: time.UnixMilli((r.index.StartUTCUS + int64(r.index.Fragments[first].StartUS)) / 1000).UTC(),
		EndAt:   time.UnixMilli((r.index.StartUTCUS + int64(r.index.Fragments[last].EndUS)) / 1000).UTC(),
	}
}

// load 先复核正式索引仍可见，再短时打开并读完一个 GOP。
// 墓碑已替换索引时不继续借用删除后的文件 FD，写入清理始终优先。
// 本方法不持有长期媒体 FD，读完分片后立即 Close。
// 索引先被写入器改成墓碑，因此正式 idx 消失就是失效信号。
// 即使同名路径后来出现新卡，也必须通过固定目录的挂载复核。
// 片段字节数和时长都有上限，不把整个 MP4 放进内存。
// 内核 I/O 可能阻塞，context 不能保证立即中断 ReadAt。
// 读取返回后再次核对取消，迟到数据不能被下一代任务复用。
// 摘要相符仍需检查序号、轨道 ID、tfdt 与样本数量。
// 首样本必须是同步点，非同步起点不能满足拖动恢复。
// 无 B 帧的文件时间约束显式拒绝非零 PTSOffset。
// 所有样本时长求和必须与索引结束一致，不猜测帧率。
// 只保存本 GOP 的样本，下一组加载会释放上一组可达缓存。
func (r *PlaybackReader) load(ctx context.Context) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if r.dir == nil {
		return &PlaybackError{"RECORDING_REMOVED"}
	}
	if r.part >= len(r.index.Fragments) {
		return io.EOF
	}
	fragment := r.index.Fragments[r.part]
	if fragment.Length > 2*1024*1024 || fragment.EndUS-fragment.StartUS > 2000000 {
		return &PlaybackError{"RESOURCE_LIMIT"}
	}
	// 原子索引消失说明已进入循环删除，不靠已缓存路径继续读旧录像。
	check, err := r.dir.Open(r.index.ID+".idx", false)
	if err != nil {
		return &PlaybackError{"RECORDING_REMOVED"}
	}
	_ = check.Close()
	file, err := openIndexedMedia(r.dir, r.index)
	if err != nil {
		return &PlaybackError{"RECORDING_REMOVED"}
	}
	data := make([]byte, fragment.Length)
	_, err = file.ReadAt(data, int64(fragment.Offset))
	closeErr := file.Close()
	if err != nil || closeErr != nil {
		return &PlaybackError{"MEDIA_CORRUPT"}
	}
	if err = ctx.Err(); err != nil {
		return err
	}
	sum := sha256.Sum256(data)
	if hex.EncodeToString(sum[:]) != fragment.SHA256 {
		return &PlaybackError{"MEDIA_CORRUPT"}
	}
	var parts fmp4.Parts
	if err = parts.Unmarshal(data); err != nil || len(parts) != 1 || parts[0].SequenceNumber != uint32(r.part+1) {
		return &PlaybackError{"MEDIA_CORRUPT"}
	}
	expected := 1
	if r.index.Audio {
		expected = 2
	}
	if len(parts[0].Tracks) != expected || parts[0].Tracks[0].ID != 1 || parts[0].Tracks[0].BaseTime != fragment.StartUS {
		return &PlaybackError{"MEDIA_CORRUPT"}
	}
	samples := parts[0].Tracks[0].Samples
	// 摘要只证明字节相符，样本数和同步边界还需独立核对。
	// 否则可被索引成完整 GOP 的截断容器会在拖动时无法恢复。
	if len(samples) != int(fragment.Samples) || len(samples) == 0 || samples[0].IsNonSyncSample {
		return &PlaybackError{"MEDIA_CORRUPT"}
	}
	var duration uint64
	for _, sample := range samples {
		if sample.PTSOffset != 0 || sample.Duration == 0 || len(sample.Payload) > 512*1024 {
			return &PlaybackError{"MEDIA_CORRUPT"}
		}
		duration += uint64(sample.Duration)
	}
	// 累计实际样本时长不能与索引覆盖不一致，避免游标推进出不存在的时间。
	// 该比较使用微秒，正式 JSON 毫秒截断不能参与容器一致性判断。
	if duration != fragment.EndUS-fragment.StartUS {
		return &PlaybackError{"MEDIA_CORRUPT"}
	}
	if r.index.Audio {
		track := parts[0].Tracks[1]
		// 写入器用整除得到 tfdt，首采样允许不到一个 tick 的取整误差。
		// 同时检查视频边界和每包长度，异常值不能参与时间换算或进入解码器。
		if track.ID != 2 || len(track.Samples) == 0 || len(track.Samples) > 40 ||
			track.BaseTime < fragment.StartUS*16/1000 || track.BaseTime > (fragment.StartUS+64000)*16/1000 {
			return &PlaybackError{"MEDIA_CORRUPT"}
		}
		for _, a := range track.Samples {
			if a.Duration != 1024 || a.PTSOffset != 0 || len(a.Payload) == 0 || len(a.Payload) > 768 {
				return &PlaybackError{"MEDIA_CORRUPT"}
			}
		}
		r.audio, r.audioTicks = track.Samples, track.BaseTime
	}
	r.samples, r.pts, r.rangeAt = samples, fragment.StartUS, r.coverage(r.part)
	r.part++
	return nil
}

// Next 解封装单个完整 AU；关键帧补齐当前文件的 SPS/PPS。
// 这里只转换容器封装，不做视频编解码，也不改变历史 UTC。
// 取消和关闭检查先于任何读取或样本处理。
// 当前缓存耗尽才加载下一 GOP，不超前读取整个文件。
// 先检查播放窗口，窗口结束后不触碰后续片段。
// AVCC 的长度前缀在完整样本中解析，输出完整 Annex B AU。
// IDR 每次补齐同一文件 SPS/PPS，满足重新订阅和丢包恢复。
// 码流实际 IDR 标记必须与容器同步标记一致。
// 每帧仍经过媒体层封装检查，不能把合法 moof 当作有效 H.264。
// 窗口尾部只裁剪该样本的展示时长，不修改编码载荷或原文件。
// 成功构造后才消费样本，错误不会虚报进度。
// 返回载荷独立于下一次读取的内部样本列表。
func (r *PlaybackReader) Next(ctx context.Context) (PlaybackFrame, error) {
	if err := ctx.Err(); err != nil {
		return PlaybackFrame{}, err
	}
	if r.dir == nil {
		return PlaybackFrame{}, &PlaybackError{"RECORDING_REMOVED"}
	}
	if len(r.samples) == 0 {
		// 窗口已经到达时不再打开下一分片，避免对已结束播放做多余 I/O。
		if r.part < len(r.index.Fragments) && !time.UnixMicro(r.index.StartUTCUS+int64(r.index.Fragments[r.part].StartUS)).Before(r.end) {
			return PlaybackFrame{}, io.EOF
		}
		if err := r.load(ctx); err != nil {
			return PlaybackFrame{}, err
		}
	}
	s := r.samples[0]
	at := time.UnixMicro(r.index.StartUTCUS + int64(r.pts)).UTC()
	if !at.Before(r.end) {
		return PlaybackFrame{}, io.EOF
	}
	var nalus h264.AVCC
	if err := nalus.Unmarshal(s.Payload); err != nil {
		return PlaybackFrame{}, &PlaybackError{"MEDIA_CORRUPT"}
	}
	annex := h264.AnnexB(nalus)
	if !s.IsNonSyncSample {
		annex = append(h264.AnnexB{r.codec.SPS, r.codec.PPS}, annex...)
	}
	data, err := annex.Marshal()
	if err != nil {
		return PlaybackFrame{}, &PlaybackError{"MEDIA_CORRUPT"}
	}
	key, _, err := media.InspectH264(data)
	// 同步标记必须与实际 IDR 内容一致，不能只相信容器 flags。
	// 只有可恢复的关键帧才能作为新媒体轨道的首帧。
	if err != nil || key == s.IsNonSyncSample {
		return PlaybackFrame{}, &PlaybackError{"MEDIA_CORRUPT"}
	}
	flags := uint16(0)
	if key {
		flags = media.FlagKeyframe
	}
	// 窗口尾部按剩余时长裁剪样本展示时间，不扩大客户端指定的 endAt。
	duration := s.Duration
	// 已确认 at 在窗口内，剩余时间为正，转换无符号值不会下溢。
	// 截短展示时长只影响本次读者，不回写原索引的历史范围。
	if remaining := uint64(r.end.Sub(at) / time.Microsecond); remaining < uint64(duration) {
		duration = uint32(remaining)
	}
	frame := media.Frame{Kind: media.H264, Flags: flags, TimestampUS: r.pts + 1, DurationUS: duration, Width: r.width, Height: r.height, Payload: data}
	// 成功构造帧后才推进游标，失败不能被当作已读取的有效样本。
	var audio []PlaybackAAC
	for len(r.audio) > 0 {
		// 先乘后除保留半微秒精度；音轨在 GOP 分界处仍按真实 tfdt 推进。
		startUS := r.audioTicks * 1000 / 16
		if startUS >= r.pts+uint64(duration) {
			break
		}
		audio = append(audio, PlaybackAAC{At: time.UnixMicro(r.index.StartUTCUS + int64(startUS)).UTC(), Payload: r.audio[0].Payload})
		r.audio, r.audioTicks = r.audio[1:], r.audioTicks+1024
	}
	r.pts += uint64(s.Duration)
	r.samples = r.samples[1:]
	return PlaybackFrame{Frame: frame, Audio: audio, At: at, Range: r.rangeAt}, nil
}

// Close 释放目录和最多一组 GOP 的内存，重复关闭安全。
// 它不操作写入器、不删除文件，也不保留 FD 来阻止最早覆盖。
// 唯一读取工作者负责调用，外层不能与 Next 同时抢关文件。
// 先清空本地引用，重复 Close 不会再次操作目录。
// 释放缓冲使暂停不长期保留已经循环删除的录像数据。
// 函数不持写锁，不负责修改写入器的历史集合。
// 关闭错误上交控制状态机，不能提前确认资源全部释放。
func (r *PlaybackReader) Close() error {
	dir := r.dir
	r.dir, r.samples, r.audio = nil, nil, nil
	if dir != nil {
		return dir.Close()
	}
	return nil
}

// scanPlaybackPaths 只在没有可用恢复快照时解码存量索引，失败不缓存部分结果。
// 正式文件可能在列名后进入循环删除；其他解析错误仍会阻止信任这份目录。
func scanPlaybackPaths(ctx context.Context, dir directory) (playbackPaths, error) {
	paths := make(playbackPaths) // 只常驻身份字符串，每份完整索引只在本次迭代内借用。
	scanned := 0                 // 总预算包含非本程序的文件，异常目录不会一直占用准备线程。
	err := dir.Names(func(name string) error {
		if err := ctx.Err(); err != nil { // 先检查取消，再进行可能阻塞的单文件访问。
			return err
		}
		scanned++
		if scanned > 100000 {
			return &PlaybackError{"RESOURCE_LIMIT"}
		}
		key, ok := strings.CutSuffix(name, ".idx") // 只有正式 idx 可代表一个对外可见的提交。
		if !ok || !recordID.MatchString(key) {
			return nil
		}
		index, err := readIndex(dir, key)   // 严格校验版本、片段边界和冻结报告后才登记。
		if errors.Is(err, os.ErrNotExist) { // 循环覆盖与扫描竞争属于正常移除。
			return nil
		}
		if err != nil {
			return &PlaybackError{"MEDIA_CORRUPT"}
		}
		paths.add(index.RecordingID, key) // 业务重号完整保留为冲突，不能让目录顺序决定播放内容。
		if len(paths) > 16384+16 {        // 上限与恢复允许的历史数量和过渡项保持一致。
			return &PlaybackError{"RESOURCE_LIMIT"}
		}
		return nil
	})
	if err != nil { // 没有完成枚举时不发布任何候选映射。
		return nil, err
	}
	return paths, nil
}

// WarmPlayback 在关闭录制时由存储观察者为历史卡建表，耗时不占用之后的回放接单预算。
// 打开或换卡失败不会影响设备上报存储状态；下一次观察可重试。
func (c *Catalog) WarmPlayback(ctx context.Context, options storage.Options) error {
	dir, err := storage.OpenDirectory(options)
	if err != nil {
		return err
	}
	defer dir.Close() // 预热不持有长期 TF 目录句柄。
	generation := dir.Identity()
	c.mu.Lock()
	revision := c.revision
	ready := c.generation == generation && c.paths != nil // 空但完整建好的目录也是有效快照。
	c.mu.Unlock()
	if ready {
		return nil
	}
	paths, err := scanPlaybackPaths(ctx, dir) // 解析历史时不占目录锁，正常录像仍可创建新片。
	if err != nil {
		return err
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	if revision == c.revision && (c.writer == "" || c.writer == generation) { // 恢复或新段登记先完成时，以更新的数据为准。
		c.generation, c.paths = generation, paths
		c.revision++
	}
	return nil
}
