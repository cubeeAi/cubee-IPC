// Opus 每个 RTP 载荷是一个标准编码包，不使用为视频设计的大型组帧表。
// 抖动缓冲固定八包、等待六十毫秒，DTX 和暂时停包不结束授权。
package rtc

import (
	"context"
	"net"
	"sync"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/pion/webrtc/v4"
)

// opusPacket 拥有当前 RTP 包副本，序号按 uint16 的自然回绕比较。
// 编码载荷的所有权随包转入抖动槽。
// arrived 使用本机墙钟的单调部分。
// RTP 时间戳不能充当 Unix 时间。
// present 区分有效包与默认零值。
// 序号零在回绕后仍是合法包。
type opusPacket struct {
	sequence  uint16
	timestamp uint32
	payload   []byte
	arrived   time.Time
	present   bool
}

// opusJitter 的 next 表示下一期待序号，槽数是固定内存上限。
// 丢包超过等待窗口后跳到最近可用包，不重播旧包或无限等待缺包。
// 固定数组不会按远端声明长度扩张。
// 每个槽最多持有一个包。
// 重复包不增加队列长度。
// 等待缺失包有明确时间上限。
// 大跳跃优先恢复实时窗口。
type opusJitter struct {
	slots       [8]opusPacket
	next        uint16
	initialized bool
}

// push 拒绝过旧和重复包，大跳跃表示旧窗口已经不可恢复，丢弃旧延迟。
// push 先按有符号差处理回绕。
// 窗口小于半个序号空间。
// 过去的包不能回退 next。
// 同序号已入队时忽略重复。
// 新窗口丢弃所有旧延迟。
// 载荷不会被拼接成视频式样本。
func (j *opusJitter) push(p opusPacket) {
	if !j.initialized {
		j.initialized = true
		j.next = p.sequence
	}
	distance := int16(p.sequence - j.next)
	if distance < 0 {
		return
	}
	if distance >= int16(len(j.slots)) {
		j.slots = [8]opusPacket{}
		j.next = p.sequence
	}
	index := int(p.sequence) % len(j.slots)
	if j.slots[index].present && j.slots[index].sequence == p.sequence {
		return
	}
	p.present = true
	j.slots[index] = p
}

// pop 只按序交付，超过六十毫秒才跨过缺失包；每次调用最多检查八槽。
// pop 最多扫描八个槽。
// 连续包可以立即按序交付。
// 有空洞时检查等待是否超限。
// 超限后跳到最近的未来序号。
// 不会生成伪造的 Opus 补帧。
// 丢失恢复交给标准解码状态。
// 返回后该槽释放对载荷的引用。
func (j *opusJitter) pop(now time.Time) (opusPacket, bool) {
	if !j.initialized {
		return opusPacket{}, false
	}
	index := int(j.next) % len(j.slots)
	if !j.slots[index].present || j.slots[index].sequence != j.next {
		nearest := -1
		distance := int16(32767)
		expired := false
		for i, p := range j.slots {
			if p.present {
				delta := int16(p.sequence - j.next)
				if delta >= 0 && delta < distance {
					nearest = i
					distance = delta
				}
				if now.Sub(p.arrived) >= 60*time.Millisecond {
					expired = true
				}
			}
		}
		if nearest < 0 || !expired {
			return opusPacket{}, false
		}
		index = nearest
		j.next = j.slots[index].sequence
	}
	result := j.slots[index]
	j.slots[index] = opusPacket{}
	j.next++
	return result, true
}

// deadline 返回最早空洞到期；空队列无读期限，避免 DTX 期间空轮询。
// 取消使用独立唤醒，不依赖这个抖动期限。
// deadline 只扫描固定八槽。
// 无积压时返回零期限。
// 到期由真实读取超时唤醒。
// 取消另有显式中断入口。
// 不会在静默时反复创建定时任务。
func (j *opusJitter) deadline() time.Time {
	var until time.Time
	for _, p := range j.slots {
		if p.present {
			candidate := p.arrived.Add(60 * time.Millisecond)
			if until.IsZero() || candidate.Before(until) {
				until = candidate
			}
		}
	}
	return until
}

// talker 仅读取当前 exact SID 的 Opus，实际发送前再次校验代际。
// 空洞使用六十毫秒截止；无包时阻塞等待，由取消主动唤醒读取。
// talker 的寿命只属于当前 SID。
// 取消与代际更新都会结束循环。
// 读取超时不是发话停止证据。
// DTX 间隙允许保持 playing。
// 轨道生命周期由 SDK 事件收口。
// 超过最大载荷长度按媒体故障处理。
// 网络包本身不能产生 playing。
// 每次交付前再次核对门禁。
// 有限排空不会等待一个永久缺失包。
// C 解码器还会检查真实包结构。
// 下行播放不改变设备听音意图。
// 退出一定关闭本工作者的 done。
func (v *voiceSession) talker(ctx context.Context, track *webrtc.TrackRemote, generation uint64, done chan struct{}) {
	defer close(done)
	// 期限设置与取消之间建立同步边界。
	// 停止后不能再次清除已经设置的唤醒期限。
	// 回调结束后才释放 RTP 工作者所有权。
	var deadlineMu sync.Mutex
	interrupted := make(chan struct{})
	// 取消后主动设置已到期的读期限。
	// 空闲 DTX 不需要周期性读超时。
	// 回调结束信号由本工作者等待。
	// 旧轨道的唤醒不会作用于新 SID。
	// mutex 防止取消和清零期限发生反向覆盖。
	// 这个任务只在取消时启动一次。
	// 标准库负责停止尚未触发的回调。
	stopInterrupt := context.AfterFunc(ctx, func() {
		defer close(interrupted)
		deadlineMu.Lock()
		defer deadlineMu.Unlock()
		_ = track.SetReadDeadline(time.Now())
	})
	defer func() {
		if !stopInterrupt() {
			<-interrupted
		}
	}()
	var jitter opusJitter
	for ctx.Err() == nil && v.talkGeneration.Load() == generation {
		// 期限与取消共享小锁，取消后的零期限不能重新覆盖唤醒信号。
		deadlineMu.Lock()
		if ctx.Err() != nil {
			deadlineMu.Unlock()
			return
		}
		err := track.SetReadDeadline(jitter.deadline())
		deadlineMu.Unlock()
		if err != nil {
			v.control.Failed("talk", generation)
			return
		}
		packet, _, err := track.ReadRTP()
		now := time.Now()
		if err != nil {
			if timeout, ok := err.(net.Error); !ok || !timeout.Timeout() {
				if ctx.Err() == nil {
					v.control.TrackEnded(generation)
				}
				return
			}
		} else {
			if len(packet.Payload) > 65536 {
				v.control.Failed("talk", generation)
				return
			}
			// ReadRTP 载荷已归本调用持有，再复制一份限制其借用寿命。
			// 只有八个槽和至多四个下行帧会继续持有编码数据。
			jitter.push(opusPacket{sequence: packet.SequenceNumber, timestamp: packet.Timestamp, payload: append([]byte(nil), packet.Payload...), arrived: now})
		}
		// 这一轮只排空已经可交付的有限包。
		// 生产者不会在这个循环无限制造新包。
		// 停止可以在下一包边界立即生效。
		// 交付的单位仍是一个完整标准 Opus 包。
		for {
			packet, ok := jitter.pop(now)
			if !ok {
				break
			}
			if ctx.Err() != nil || v.talkGeneration.Load() != generation {
				return
			}
			duration, err := media.OpusDuration(packet.payload)
			if err != nil {
				v.control.Failed("talk", generation)
				return
			}
			frame := media.AudioFrame{Frame: media.Frame{Kind: media.AudioDown, Payload: packet.payload, DurationUS: duration, TimestampUS: uint64(packet.timestamp) * 1000000 / 48000}, Generation: generation}
			if err := v.media.SendOpus(frame); err != nil {
				v.control.Failed("talk", generation)
				return
			}
		}
	}
}
