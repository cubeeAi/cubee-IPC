// C 端输出标准 ADTS，Go 端只解析和封装，不重新编码。
// 本期 AAC 限制为 AAC-LC、16kHz 和单声道。
// 每个编码帧对应一千零二十四个实际采样点。
// 采样率与 RTP 时钟不同，录像不使用 Opus RTP 时基。
// 帧头声明长度必须与收到的完整包一致。
// 带 CRC 的标准头与不带 CRC 的标准头分别剥除。
// 只有公开 ADTS 头可以去除，未知厂商封装必须拒绝。
// 时间戳来自 AI 首样本采集时刻，不使用上传或写盘时间。
// 同一音频分片只包含连续 AAC；断裂之后从真实时间戳重新收集。
// 音频缓冲同时限制帧数与时间，慢卡不能无界滞留载荷。
// 每个 AAC 原始包由录像工作者持有独立副本。
// 样本首时间决定归属的 GOP，单个包不能重复追加到两组。
// 首个视频 IDR 之前的采音不属于当前录像文件。
// 容器 tfdt 保留音视频真实起点偏移。
// 完整 AAC 帧可以跨视频边界，恢复校验仍要限制其尾部范围。
// 停止时未覆盖完整尾部的 GOP 不能作为完整双轨事实提交。
// 本模块不判断声音是否可懂，不声明声学或板端编码已验收。
// 录像音频只接纳标准 ADTS AAC-LC；不把本地代际或厂商头写入 MP4。
// 样本时间来自实际 AI 采集 PTS，与视频使用同一微秒单调域。
package recording

import (
	"errors"
	"log/slog"

	"github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"
	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// audioSample 独立拥有 AAC 原始载荷，pts 为其首个 PCM 样本时间。
// AAC-LC 固定每帧 1024 个采样点，本期限制 16kHz 单声道。
type audioSample struct {
	pts     uint64
	payload []byte
}

// PushAudio 核对 ADTS 的类型、长度、采样率和声道后剥除公开帧头。
// 缓冲最多 64 帧/4.096 秒，超过预算明确终止本次录像而不无限积累。
// 本地代际前缀已在音频协议层去掉。
// 帧 Kind 和 Duration 还要与本期固定 AAC 参数一致。
// 包长度校验早于裁剪 ADTS 头。
// 多 raw data block 的包不符合当前每帧 1024 点约定。
// 采样断裂重置待封装音频，当前视频 GOP 仍继续。
// 缓冲满只舍弃最早的音频，剩余样本仍须按真实时钟核对覆盖。
// 新 payload 副本只属于录像工作者。
// 失败不会追加半个音频样本。
// 本函数不申请硬件通道或重新编码音频。
func (e *Engine) PushAudio(frame media.AudioFrame) error {
	p := frame.Payload
	if frame.Kind != media.AudioAAC || frame.DurationUS != 64000 || frame.TimestampUS == 0 || len(p) < 8 || len(p) > 8192 ||
		p[0] != 0xff || p[1]&0xf6 != 0xf0 || (p[2]>>6) != 1 || ((p[2]>>2)&15) != 8 ||
		((int(p[2]&1)<<2)|int(p[3]>>6)) != 1 || p[6]&3 != 0 {
		return errors.New("unsupported recording AAC format")
	}
	size := (int(p[3]&3) << 11) | (int(p[4]) << 3) | int(p[5]>>5)
	header := 7
	if p[1]&1 == 0 {
		header = 9
	}
	if size != len(p) || len(p) <= header {
		return errors.New("invalid AAC ADTS frame length")
	}
	// 1024/16000 秒正好是 64000 微秒，不需要累计浮点时间。
	// tfdt 只能声明这一段连续样本的起点。切断旧缓存，避免把丢失时间折叠进新声音。
	if e.audioLast != 0 && frame.TimestampUS != e.audioLast+64000 {
		slog.Warn("recording AAC timestamp discontinuity", "previous_us", e.audioLast, "current_us", frame.TimestampUS)
		clear(e.audioSamples)
		e.audioSamples = e.audioSamples[:0]
	}
	if len(e.audioSamples) == 64 {
		// 视频长期等待可解码 IDR 时只保留最近有界的音频。
		copy(e.audioSamples, e.audioSamples[1:])
		e.audioSamples = e.audioSamples[:63]
	}
	e.audioLast = frame.TimestampUS
	e.audioSamples = append(e.audioSamples, audioSample{frame.TimestampUS, append([]byte(nil), p[header:]...)})
	return nil
}

// AudioReadyUntil 检查真实音频是否已覆盖指定视频边界。
// 仅供单一录像工作者调用，不读取系统墙钟或推测静音。
func (e *Engine) AudioReadyUntil(pts uint64) bool {
	return e.audioLast > 0 && e.audioLast+64000 >= pts
}

// audioGOP 提取起点落入本 GOP 的完整 AAC 样本，保留下一 GOP 的尾部。
// 首段跳过早于第一个视频 IDR 的采样，tfdt 保留实际音视频偏移。
// 遍历只作用于当前有界缓冲。
// 早于视频起点的采样不会进入文件。
// 起点在下一个 GOP 的包继续保留。
// 每个原始 AAC 样本最多归属一次输出。
// 音频 tfdt 需要第一个真实采样的时间。
// 消费后清除底层切片中已不用的引用。
// 没有合适的连续音频时提交只含视频的分片，保持视频覆盖真实可用。
// 已被上一分片写入的 AAC 包即使跨过本 GOP 也不会重复写入。
func (e *Engine) audioGOP(start, end uint64) ([]*fmp4.Sample, uint64) {
	var samples []*fmp4.Sample
	var first uint64
	// keep 复用本工作者的有限切片，只把尚未到归属区间的帧留给下一组。
	// 已消费的 payload 被 MP4 样本引用到本次写盘结束，不能并发修改。
	// 跨 GOP 边界的 AAC 包按首采样点归属，整体时长仍保留真实的 1024 点。
	// 因此视频边界和音频首样本可以相差不足一包，但不能任意扩大覆盖。
	keep := e.audioSamples[:0]
	for _, sample := range e.audioSamples {
		if sample.pts < start {
			continue
		}
		if sample.pts >= end {
			keep = append(keep, sample)
			continue
		}
		if len(samples) == 0 {
			first = sample.pts
		}
		samples = append(samples, &fmp4.Sample{Duration: 1024, Payload: sample.payload})
	}
	// 清除已消费引用，避免切片底层继续滞留音频字节。
	for i := len(keep); i < len(e.audioSamples); i++ {
		e.audioSamples[i] = audioSample{}
	}
	e.audioSamples = keep
	if len(samples) == 0 || first > start+64000 || first+uint64(len(samples))*64000 < end {
		return nil, 0
	}
	return samples, first
}
