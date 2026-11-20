// Engine 接收完整 Annex B AU，复用硬编码载荷，不进行视频解码或编码。
// 模式在本次工作者寿命内固定；事件模式仅在已确认的检测窗口内提交。
// 时间轴的一个映射代际可以包含多个正常轮转文件。
// 正常切段不重设 UTC 锚点，避免磁盘调度抖动在文件交界处累积漂移。
// 接收墙上时钟相对 PTS 跳变超过两秒时结束当前文件并重建映射。
// 丢帧本身不校准时钟；它产生真实缺口并要求新的 IDR。
// 未提交 GOP 保持独立所有权，不与 Viewer 共享可修改的样本切片。
// 源 Payload 只读，封装转换产生自己的 AVCC 数据，返回后不借用 SDK 缓冲。
package recording

import (
	"bytes"
	"errors"
	"fmt"
	"log/slog"
	"time"

	"github.com/bluenviron/mediacommon/v2/pkg/codecs/h264"
	"github.com/bluenviron/mediacommon/v2/pkg/codecs/mpeg4audio"
	"github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"
	"github.com/bluenviron/mediacommon/v2/pkg/formats/mp4/codecs"
	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// Engine 由录像工作者串行调用，队列与硬件所有权仍归媒体管理器。
// 未提交 GOP 的总字节、帧数和时间都有限制，溢出后从新 IDR 恢复。
type Engine struct {
	// event 仅由录像线程访问，连续录像不分配待命缓冲。
	event *eventWindow
	// 音频缓冲只由录像工作者使用，配置在初始化块中固定为本代事实。
	audioSamples []audioSample
	audioLast    uint64

	// store 同一时刻只有一个所有者；自然轮转期间仅把它借给 rotation 对应的任务。
	// 新 GOP 的压缩样本仍由 Engine 收集，不与磁盘任务共享或新增一份媒体队列。
	rotation <-chan error
	store    *Store
	// requestKeyframe 交回媒体管理器合并投递，录像器不直接调用 SDK。
	requestKeyframe func()
	// init 和参数集是本工作者持有的副本，不能借用输入 AU 的易失切片。
	init, sps, pps []byte
	// samples 仅缓存当前 GOP；flush 返回后立即释放对载荷的引用。
	samples []*fmp4.Sample
	// bytes 计算当前压缩样本总量，封装头另由写入缓冲独立限额。
	bytes int
	// firstPTS 必须来自当前 GOP 的 IDR，作为该分片的解码起点。
	firstPTS uint64
	// UTC 锚点对应完整 AU 被接收的时刻，不冒充传感器曝光时刻。
	// anchorPTS 与 anchorUTC 配对；仅校时回退或明显跳变时重建。
	anchorPTS uint64
	anchorUTC int64
	// anchored 区分未取得首个合法 IDR 与已建立映射，零 PTS 不是哨兵。
	anchored bool
	// last 只保存前一帧头部事实，用于识别丢帧及单调时钟回退。
	last media.Frame
	// waiting 为本录像消费者的恢复状态，不影响直播消费者。
	waiting bool
	// Dropped 仅统计本工作者丢弃的输入，不是客户端或 SDK 丢包总数。
	Dropped uint64
}

// NewEngine 不取得硬件，调用者必须已持有唯一 Recorder 引用。
// requestKeyframe 只投递有界请求，不能在该回调中操作 SDK。
func NewEngine(store *Store, requestKeyframe func()) *Engine {
	e := &Engine{store: store, requestKeyframe: requestKeyframe, waiting: true}
	if store != nil && store.options.Mode == "events" {
		e.event = &eventWindow{policy: store.options.Event}
	}
	return e
}

// waitForKey 清空本工作者未提交的 GOP 并要求新的解码恢复点。
// 不修改另一位直播消费者的队列或授权状态。
func (e *Engine) waitForKey() {
	// 仅丢弃本地尚未提交的压缩引用，已经落盘的索引保持原事实。
	// 关键帧请求由共享媒体层合并，慢卡重复恢复不直接争用 SDK。
	// 重新得到合法 IDR 前，增量帧没有完整参考链，必须跳过。
	e.samples = nil
	e.bytes = 0
	e.waiting = true
	e.Dropped++
	if e.requestKeyframe != nil {
		e.requestKeyframe()
	}
}

// flush 将完整参考链交给存储工作者，返回前不再保留样本载荷。
// UTC 区间由生产者单调 PTS 映射，磁盘变慢不会改变录像拍摄顺序。
func (e *Engine) flush() error {
	// 本次要追加媒体、处理断流或结束代际时，先收回之前借出的 Store。
	// 空 GOP 同样要等待，否则取消可能在归还目录锁前销毁仍被使用的句柄。
	if err := e.waitRotation(); err != nil {
		return err
	}
	if len(e.samples) == 0 {
		return nil
	}
	// firstPTS 来自锚点之后的 IDR；PTS 回退在 Push 中先结束旧文件。
	// 磁盘调用可能变慢，因此 UTC 不使用 flush 时的当前墙上时钟。
	// WriteGOP 返回后释放样本，失败前缀的恢复职责移交给 Store。
	utc := e.anchorUTC + int64(e.firstPTS-e.anchorPTS)
	var audio []*fmp4.Sample
	var firstAudio uint64
	var err error
	if e.store.options.Audio {
		end := e.firstPTS
		for _, sample := range e.samples {
			end += uint64(sample.Duration)
		}
		audio, firstAudio, err = e.audioGOP(e.firstPTS, end)
		if err != nil {
			return err
		}
	}
	if e.event == nil {
		err = e.store.writeAV(e.init, e.firstPTS, utc, e.samples, audio, firstAudio)
	} else {
		group := eventGOP{e.init, e.firstPTS, utc, e.samples, audio, firstAudio, e.bytes}
		for _, sample := range audio {
			group.bytes += len(sample.Payload)
		}
		err = e.event.accept(e.store, group)
	}
	e.samples = nil
	e.bytes = 0
	return err
}

// Push 校验输入并在 IDR、丢帧和时钟变化处明确切断参考链。
// 仅支持当前已验收的 H.264 Baseline，无 B 帧时 DTS=PTS。
// ObservedAt 来自媒体接收者，用于有界队列时限和 UTC 锚点。
func (e *Engine) Push(frame media.Frame) error {
	// 输入来自媒体管理器的完整帧协议，仍复核类型、时长及最大 AU。
	// 此入口不接受任意 NAL 或 socket 读取块，也不接受音频封装。
	// 失败直接结束本次录像尝试，不能把不明内容追加到现有容器。
	if frame.Kind != media.H264 || frame.DurationUS == 0 || frame.DurationUS > 1000000 || len(frame.Payload) > 512*1024 {
		return errors.New("invalid recording video metadata")
	}
	// 关键帧标记必须与实际 IDR 和参数集相符，不能盲信外部标志。
	// 对 H.264 的检查不解码图像，只确认录制所需的协议结构。
	key, _, err := media.InspectH264(frame.Payload)
	if err != nil || key != (frame.Flags&media.FlagKeyframe != 0) {
		return errors.New("invalid recording access unit")
	}
	// 生产路径在完整读入 AU 时打点，保留 Go 单调时钟用于排队时限。
	// 零值兼容只在本进程直接调用的测试，不改变线协议的 32 字节头部。
	observed := frame.ObservedAt
	if observed.IsZero() {
		observed = time.Now()
	}
	// 慢卡之后不补写无限陈旧的排队内容；恢复请求与队列均有界。
	// 最多接受半秒排队延迟，避免 IO 恢复后把陈旧媒体伪装成实时录制。
	// 已有连续参考链可正常收口；陈旧的新输入不进入样本缓冲。
	// 保存头部后立即去掉 Payload，不能额外滞留一个最大 AU。
	if time.Since(observed) > 500*time.Millisecond {
		if err = e.flush(); err != nil {
			return err
		}
		if err = e.finishBoundary("stale_input"); err != nil {
			return err
		}
		e.waitForKey()
		e.last = frame
		e.last.Payload = nil
		return nil
	}
	// 序号识别订阅队列丢弃，PTS 识别源中断和生产时钟回退。
	// 允许帧时长一半的偏差以容忍采集节拍抖动，超出则切断覆盖。
	// 前一帧不存在时不计算差值，避免无符号减法把首帧误判为巨大缺口。
	// 序号用于发现订阅队列丢弃，即使 PTS 差恰好接近帧时长也可识别。
	// PTS 的额外间隔检查覆盖采集源本身停顿而 Go 序号连续的情形。
	gap := false
	if e.last.TimestampUS != 0 {
		gap = frame.TimestampUS <= e.last.TimestampUS
		if !gap {
			gap = frame.TimestampUS-e.last.TimestampUS > uint64(e.last.DurationUS)+uint64(e.last.DurationUS)/2
		}
		if frame.Sequence != 0 && e.last.Sequence != 0 && frame.Sequence != e.last.Sequence+1 {
			gap = true
		}
	}
	// UTC 仅在明确代际内线性映射生产者 PTS，不能跨 NTP 大幅跳变连线。
	// 两秒阈值包括有限传输延迟，不把小幅接收抖动变成大量短文件。
	// 变化后等待新 IDR 重建锚点，历史文件保留原始真实时间区间。
	clockChanged := false
	if e.anchored && frame.TimestampUS >= e.anchorPTS {
		difference := observed.UnixMicro() - (e.anchorUTC + int64(frame.TimestampUS-e.anchorPTS))
		clockChanged = difference > 2000000 || difference < -2000000
	}
	// 结束旧文件先于等待新恢复点，因此时间轴可显示采集中断留下的空白。
	// 已有 GOP 是丢失发生之前的连续前缀，可以独立提交。
	// 错误返回后不再消费下一帧，由上层关闭文件并有限退避。
	if gap || clockChanged {
		// 只记录帧头与接收时限，区分源 PTS 跳变和订阅丢帧；不打印任何媒体载荷。
		// 健康情况下不逐帧输出，异常日志由既有轮转器限制总量。
		// PTS 差只在未回退时求值，避免无符号减法掩盖真实回退。
		var ptsDelta uint64
		if frame.TimestampUS >= e.last.TimestampUS {
			ptsDelta = frame.TimestampUS - e.last.TimestampUS
		}
		slog.Warn("recording input discontinuity", "previous_sequence", e.last.Sequence, "sequence", frame.Sequence, "pts_delta_us", ptsDelta, "pts_regressed", frame.TimestampUS < e.last.TimestampUS, "input_age_ms", time.Since(observed).Milliseconds(), "clock_changed", clockChanged, "queue_full_at_us", frame.RecorderOverflowAtUS, "queue_full_sequence", frame.RecorderOverflowSequence)
		if err = e.flush(); err != nil {
			return err
		}
		reason := "input_gap"
		if clockChanged {
			reason = "clock_change"
		}
		if e.event != nil && !clockChanged && frame.TimestampUS > e.last.TimestampUS {
			// 同一采集时钟内的丢帧只结束物理段；窗口仍有效时继续同一业务身份。
			e.event.pre, e.event.bytes = nil, 0
			err = e.store.Finish(reason)
		} else {
			err = e.finishBoundary(reason)
		}
		if err != nil {
			return err
		}
		e.waitForKey()
		// 只有真实生产者 PTS 回退才重置检测代际，普通 UTC 校准不会改变 NPU 的时基。
		if frame.TimestampUS < e.last.TimestampUS {
			e.store.detector.resetClock()
			if e.event != nil {
				e.event.floor = 0
			}
		}
		if clockChanged || frame.TimestampUS < e.anchorPTS {
			e.anchored = false
		}
	}
	// 双轨分片以实际相邻视频 PTS 定界。固定帧率的标称时长只用于最后一帧；
	// 累加取整后的时长会在相邻 GOP 间遗漏或重复归属恰好落在边界的 AAC 包。
	if e.store.options.Audio && !gap && !clockChanged && e.last.TimestampUS != 0 && len(e.samples) > 0 {
		e.samples[len(e.samples)-1].Duration = uint32(frame.TimestampUS - e.last.TimestampUS)
	}
	// 保存头部事实，不保存上一帧媒体载荷，避免额外滞留一个大 AU。
	e.last = frame
	e.last.Payload = nil
	if e.event != nil {
		if err = e.advanceEvent(frame.TimestampUS, key); err != nil {
			return err
		}
	}
	// 等待状态不积累 P 帧，也不让新采集代际依赖上一次录像的参考图像。
	// 正常首帧就是 IDR 时可以直接向下建立参数与时间映射。
	if e.waiting && !key {
		return nil
	}
	if e.waiting && e.store.options.Audio {
		// 视频可先于 AAC 就绪。只从音频能覆盖的 IDR 开始，旧视频不补静音。
		// 第一个 AAC 包可以晚于 IDR 不足一包，容器保留它相对画面的真实偏移。
		if len(e.audioSamples) == 0 || (e.audioSamples[0].pts > frame.TimestampUS &&
			e.audioSamples[0].pts-frame.TimestampUS >= 64000) {
			e.waitForKey()
			return nil
		}
	}
	// Annex B 到 AVCC 转换必须在完整 AU 上执行，保持原帧的全部切片。
	// 库解析结果暂时借用输入；正式样本封装会建立本工作者持有的字节。
	var nalus h264.AnnexB
	if err = nalus.Unmarshal(frame.Payload); err != nil {
		return err
	}
	// 每次 IDR 先提交旧 GOP，随后检查参数集是否需要另起文件。
	// 文件内部不允许悄悄更换解码配置，否则 avcC 与媒体将不一致。
	if key {
		if err = e.flush(); err != nil {
			return err
		}
		var sps, pps []byte
		for _, nalu := range nalus {
			switch nalu[0] & 31 {
			case 7:
				sps = nalu
			case 8:
				pps = nalu
			}
		}
		// 当前板端验收为 Baseline；拒绝 Main/High 避免误用 DTS=PTS。
		// SPS/PPS 必须随关键帧提供，不能在新代际借用旧源参数冒充完整恢复点。
		if len(sps) < 4 || sps[1] != 66 || len(pps) < 2 {
			return errors.New("recording requires supported Baseline SPS/PPS")
		}
		// 参数集副本只在变化时替换，写入 ftyp/moov 的上限固定为 64 KiB。
		// 第三方封装器仅处理容器，真实编码数据来自唯一 C 服务。
		if !bytes.Equal(sps, e.sps) || !bytes.Equal(pps, e.pps) {
			if len(e.init) > 0 {
				if err = e.finishBoundary("codec_change"); err != nil {
					return err
				}
			}
			e.sps = append([]byte(nil), sps...)
			e.pps = append([]byte(nil), pps...)
			init := fmp4.Init{Tracks: []*fmp4.InitTrack{{ID: 1, TimeScale: 1000000, Codec: &codecs.H264{SPS: e.sps, PPS: e.pps}}}}
			if e.store.options.Audio {
				init.Tracks = append(init.Tracks, &fmp4.InitTrack{ID: 2, TimeScale: 16000,
					Codec: &codecs.MPEG4Audio{Config: mpeg4audio.AudioSpecificConfig{Type: 2, SampleRate: 16000, ChannelConfig: 1}}})
			}
			buffer := &boundedBuffer{limit: 65536}
			if err = init.Marshal(buffer); err != nil {
				return fmt.Errorf("encode recording initialization: %w", err)
			}
			e.init = buffer.data
		}
		e.waiting = false
		if !e.anchored {
			e.anchorPTS = frame.TimestampUS
			e.anchorUTC = observed.UnixMicro()
			e.anchored = true
		}
		e.firstPTS = frame.TimestampUS // 该值同时定位下个 GOP 首帧以及新索引的采集锚点。
		utc := e.anchorUTC + int64(frame.TimestampUS-e.anchorPTS)
		// 事件模式不写空文件，也须在报告就绪前确认时间能生成合法的 TF 索引。
		if e.event != nil && (utc < MinUTCUS || utc > MaxUTCUS) {
			return errors.New("invalid event recording wall clock")
		}
		if e.event == nil {
			err = e.beginGOP(frame.TimestampUS, utc)
		} else {
			err = e.event.beginGOP(e.store, e.init, frame.TimestampUS, utc)
		}
		if err != nil {
			return err
		}
	}
	// 参数集进入 avcC，媒体样本仅保留编码数据及必要 SEI。
	// AVCC 只是封装转换，不是视频重编码。
	// SPS/PPS 位于 avcC，AUD 不参与样本；SEI 和视频切片保留原顺序。
	// 每个 NAL 改成长度前缀，内容字节不重编码或修改。
	filtered := make(h264.AVCC, 0, len(nalus))
	for _, nalu := range nalus {
		kind := nalu[0] & 31
		if kind != 7 && kind != 8 && kind != 9 {
			filtered = append(filtered, nalu)
		}
	}
	payload, err := filtered.Marshal()
	if err != nil {
		return err
	}
	// 字节、帧数、时间三者任何一项超限都停止积累，防止异常 GOP 放大内存。
	// 可用前缀正常提交后等待新 IDR，丢弃触发超限的增量帧及其后续依赖链。
	// 不能靠丢掉中间一个 P 帧再继续追加来压缩缓冲。
	if e.bytes+len(payload) > MaxGOPBytes || len(e.samples) >= MaxGOPFrames || frame.TimestampUS-e.firstPTS+uint64(frame.DurationUS) > 2000000 {
		if err = e.flush(); err != nil {
			return err
		}
		if err = e.finishBoundary("gop_budget"); err != nil {
			return err
		}
		e.waitForKey()
		return nil
	}
	e.samples = append(e.samples, &fmp4.Sample{Duration: frame.DurationUS, IsNonSyncSample: !key, Payload: payload})
	e.bytes += len(payload)
	return nil
}

// beginGOP 在已提交旧 GOP 后处理新 IDR。普通 GOP 和首个文件沿用同步路径。
// 自然轮转将旧段完成、发件箱和新段初始化作为一个顺序任务；写入器没有并发访问。
// 期间上游继续交付新 GOP 的帧，磁盘慢操作不会叠加到上一 GOP 的同步等待中。
func (e *Engine) beginGOP(pts uint64, utc int64) error {
	store, init := e.store, e.init
	if !store.rotationDue(pts) {
		return store.BeginGOP(init, pts, utc)
	}
	// 调用前 flush 已收回上一任务。固定一槽结果可在调用方停录时先行发布。
	// init 是当前编解码代际的不可变副本；下一次更换 SPS/PPS 前也会调用 flush。
	done := make(chan error, 1) // 写者归还结果时不依赖下一帧是否到达。
	e.rotation = done           // 先登记唯一在途写者，取消与停录也可通过同一入口回收。
	go func() {
		start := time.Now()
		err := store.BeginGOP(init, pts, utc) // 旧段冻结及新段初始化均由此写者依序完成。
		slog.Info("recording segment rotation", "elapsed_ms", time.Since(start).Milliseconds(), "success", err == nil)
		done <- err // 把写盘错误交回录像主管，由其执行既有恢复策略。
	}()
	return nil
}

// waitRotation 仅由 Engine 所有者调用；读到结果后归还 Store 并透传磁盘错误。
// 永不并发启动第二个落盘任务，磁盘停顿超过一个 GOP 时仍应用原有有界队列策略。
func (e *Engine) waitRotation() error {
	if e.rotation == nil { // 普通帧和未开始过轮转的停止路径无须等待。
		return nil
	}
	err := <-e.rotation // 收到结果即证明后台已放弃目录与索引的所有权。
	e.rotation = nil    // 只有收回上一次写者以后，才允许下一次自然切段。
	return err
}

// Close 先尝试提交最后完整参考链，再释放全部存储句柄。
// 写入失败时留下 partial 和已同步索引，供下次恢复。
func (e *Engine) Close() error {
	err := e.finishSamples()
	return errors.Join(err, e.store.Close())
}

// Finish 提交最后有效参考链并结束文件，但不释放目录与排他锁。
// 只有正常配置交接调用此方法，失败后仍须 Close 释放存储。
// 音频没有覆盖尾部时舍弃未提交 GOP，不能补造静音扩大实际覆盖。
func (e *Engine) Finish(reason string) error {
	if err := e.finishSamples(); err != nil {
		return err
	}
	return e.finishBoundary(reason)
}

// finishSamples 只由唯一录像工作者调用，不能与 Push 并发。
// 独立提取尾部收口使正常停止和配置交接采用同一音视频完整性规则。
func (e *Engine) finishSamples() error {
	// 缺音轨尾部可能直接丢弃暂存 GOP，仍须在释放或转交 Store 之前 join。
	if err := e.waitRotation(); err != nil {
		return err
	}
	if e.store.options.Audio && len(e.samples) > 0 {
		end := e.firstPTS
		for _, sample := range e.samples {
			end += uint64(sample.Duration)
		}
		if !e.AudioReadyUntil(end) {
			e.samples = nil
			e.bytes = 0
		}
	}

	// 只有本工作者调用 Close；媒体引用在 Runner 中先释放以尽快撤销采集。
	// flush 失败后 Store 的失败标志禁止再次发布未经索引的尾部。
	// 磁盘错误与句柄关闭错误一同上交，不用后一个成功覆盖前一个失败。
	return e.flush()
}
