package playback

import (
	"context"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"time"
)

// timedOpus 保存一个完整包及首采样的历史时刻。视频窗末尾跨界的包留到下一帧发送。
type timedOpus struct {
	at     time.Time
	packet []byte
}

// audioOutput 由单一代次的读取工作者独占。PCM 余数保存在对应的 C 进程。
type audioOutput struct {
	open           func(context.Context) (AudioEncoder, error)
	encoder        AudioEncoder
	next, expected time.Time
	pending        []timedOpus
}

// reset 丢弃缺口或旧代次的采样余数，恢复后用新 AAC 的实际起点重新锚定。
func (a *audioOutput) reset() {
	if a.encoder != nil {
		a.encoder.Close()
		a.encoder = nil
	}
	a.next, a.expected = time.Time{}, time.Time{}
	a.pending = nil
}

// add 按真实 AAC 采样点给 Opus 包打时间戳，避免把每 64 ms 的应答当成同时采集。
// 每个视频窗最多一个有界 GOP，跨窗仅保留尚未到发送时刻的几个包。
func (a *audioOutput) add(ctx context.Context, samples []recording.PlaybackAAC) error {
	for _, s := range samples {
		if err := ctx.Err(); err != nil {
			return err
		}
		// 每个 GOP 的 tfdt 独立向下取整，连续轨允许一个采样点的误差。
		// 真正的时间跳变重新开始编码，不能把不连续的 PCM 拼成同一包。
		if !a.expected.IsZero() && s.At.Sub(a.expected).Abs() > 63*time.Microsecond {
			if a.encoder != nil {
				a.encoder.Close()
				a.encoder = nil
			}
		}
		if a.encoder == nil {
			var err error
			a.encoder, err = a.open(ctx)
			if err != nil {
				return err
			}
			a.next = s.At
		}
		packets, err := a.encoder.Decode(s.Payload)
		if err != nil {
			return err
		}
		for _, p := range packets {
			a.pending = append(a.pending, timedOpus{at: a.next, packet: p})
			a.next = a.next.Add(20 * time.Millisecond)
		}
		a.expected = s.At.Add(64 * time.Millisecond)
	}
	return nil
}

// send 将这一视频窗内到期的音频映射到共享单调时钟。排他窗口末尾舍弃不足 20 ms 的尾包。
// origin 属于本次媒体代次，elapsed 是当前视频帧对应的传输偏移，二者与视频定速共用。
func (a *audioOutput) send(ctx context.Context, t Transport, g uint64, f recording.PlaybackFrame, origin time.Time, elapsed time.Duration, end time.Time) error {
	until := f.At.Add(time.Duration(f.Frame.DurationUS) * time.Microsecond)
	for len(a.pending) > 0 && a.pending[0].at.Before(until) {
		p := a.pending[0]
		a.pending = a.pending[1:]
		if p.at.Add(20 * time.Millisecond).After(end) {
			continue
		}
		offset := max(elapsed+p.at.Sub(f.At), 0)
		if err := waitUntil(ctx, origin.Add(offset)); err != nil {
			return err
		}
		if err := t.Write(ctx, g, media.Frame{Kind: media.AudioUp, TimestampUS: uint64(offset.Microseconds()) + 1, DurationUS: 20000, Payload: p.packet}); err != nil {
			return err
		}
	}
	return nil
}

// waitUntil 同时监听播放取消，暂停不需要等样本全部输出。
func waitUntil(ctx context.Context, at time.Time) error {
	wait := time.Until(at)
	if wait <= 0 {
		return ctx.Err()
	}
	timer := time.NewTimer(wait)
	defer timer.Stop()
	select {
	case <-ctx.Done():
		return ctx.Err()
	case <-timer.C:
		return nil
	}
}
