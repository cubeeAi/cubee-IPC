// 直播副路的本地连接与录像主路各自持有帧队列和背压边界。
package media

import (
	"context"
	"errors"
	"log/slog"
	"net"
	"sync/atomic"
	"time"
)

// VideoQuality 是直播和回放对外使用的画质名称。
// 名称只描述媒体档位，授权由 LiveKit 房间与当前观看者身份共同决定。
// 线上取值固定，外部请求不能指定任意分辨率或码率。
type VideoQuality string

const (
	QualityEconomy  VideoQuality = "economy"
	QualityStandard VideoQuality = "standard"
	QualityHD       VideoQuality = "hd"
	QualityUHD      VideoQuality = "uhd"
)

// VideoProfile 保存名义的尺寸和起测码率。帧率由媒体源提供。
// Kbps 用于配置编码器，不由短窗口实际字节数推断链路吞吐。
type VideoProfile struct {
	Width, Height uint16
	Kbps          uint16
}

// Profile 返回现场硬编与历史转码共用的档位规格。未知模式不会隐式回到标准。
// 该规格表被回放编码和 RTC 反馈共同引用。
func (q VideoQuality) Profile() (VideoProfile, bool) {
	switch q {
	case QualityEconomy:
		return VideoProfile{640, 360, 700}, true
	case QualityStandard:
		return VideoProfile{1280, 720, 2000}, true
	case QualityHD:
		return VideoProfile{1920, 1080, 3500}, true
	case QualityUHD:
		return VideoProfile{2560, 1440, 4000}, true
	default:
		return VideoProfile{}, false
	}
}

// liveModes 的副路档位与 C 的 cubee_live_quality 对齐。
// 协议档位号不会因产品展示文案变更而变化。
// Go 的内部档位名通过此处映射为本地单字节协议。
var liveModes = map[VideoQuality]byte{QualityEconomy: 1, QualityStandard: 2, QualityHD: 3, QualityUHD: 4}

// LiveVideo 持有副路 Unix 连接和有界直播队列，Close 必须由观看工作者调用。
type LiveVideo struct {
	// First 已验证为可恢复 IDR，后续帧由 Frames 提供。
	// 该帧已经脱离 SDK 缓冲，调用者仍须保持 Payload 只读。
	// 后续帧统一沿用同一生产者采集时钟。
	First  Frame
	Frames <-chan Frame
	conn   net.Conn
	done   chan struct{}
	idr    atomic.Bool
}

// OpenLiveVideo 等待独立直播编码器的首个可恢复 IDR，不读取或修改主路格式。
func (p *Process) OpenLiveVideo(ctx context.Context, quality VideoQuality, codec VideoCodec) (*LiveVideo, error) {
	// 固定档位字节的最高位选择 H.265。旧 720p 标准档沿用主路标称帧时长。
	id, ok := liveModes[quality]
	if !ok || codec != CodecH264 && codec != CodecH265 {
		return nil, errors.New("unsupported auxiliary video format")
	}
	if codec == CodecH265 {
		id |= 0x80
	}
	mode, _ := quality.Profile()
	format := VideoFormat{Width: mode.Width, Height: mode.Height, Codec: codec, DurationUS: 1_000_000 / 30}
	main := p.VideoFormat()
	if main.Width == 1280 && main.Height == 720 && quality == QualityStandard {
		format.DurationUS = main.DurationUS
	}
	// 从受信任的主路运行路径派生本机地址，用户数据不能选择文件。
	// 副路频繁重配由对端独占的接受线程串行化。
	conn, err := (&net.Dialer{}).DialContext(ctx, "unix", p.options.SocketPath+".live")
	if err != nil {
		return nil, errors.New("live encoder socket unavailable")
	}
	// 只关闭当前连接以打断首帧读取，避免取消单一观看时停止共用子进程。
	// 准备成功后注销回调，将生命周期交给观看工作者。
	stop := context.AfterFunc(ctx, func() { _ = conn.Close() })
	// 档位写入和完整首帧共用同一绝对期限。
	// 连接成功本身不是已经取得副路编码资源的依据。
	err = conn.SetDeadline(time.Now().Add(2 * time.Second))
	if err == nil {
		err = writeAll(conn, []byte{id})
	}
	// 先应用 512 KiB 的视频预算，完整读取后再解析 NAL。
	// 未携带对应参数集的 IDR 不能用作 RTC 恢复点。
	var first Frame
	if err == nil {
		// 对端首帧适用与直播主路相同的压缩 AU 限制。
		first, err = ReadFrame(conn, 512*1024)
	}
	// 准备取消只影响本次连接。交给调用者后，观看退出通过 Close 停止读取。
	// 取消与回调解绑可能并发，检查两者结果后才启动长期读任务。
	// 关闭路径不会遗留一个成功返回但马上被准备取消关掉的句柄。
	stopped := stop()
	key, _, inspectErr := InspectVideo(first)
	if err != nil || !stopped || ctx.Err() != nil || !key || inspectErr != nil || first.Flags != FlagKeyframe ||
		!validLiveVideoFrame(first, format) {
		_ = conn.Close()
		return nil, errors.New("live encoder did not produce a matching IDR")
	}
	// 副路沿用主路直播的突发余量和压缩字节预算。
	// 只在移交成功后创建读任务，失败不会留下额外 goroutine。
	frames := make(chan Frame, viewerQueueFrames)
	live := &LiveVideo{First: first, Frames: frames, conn: conn, done: make(chan struct{})}
	go live.read(frames, format, first.TimestampUS)
	return live, nil
}

// validLiveVideoFrame 核对本连接静态尺寸和输出节拍，协议字段来自本机硬件后端。
func validLiveVideoFrame(f Frame, format VideoFormat) bool {
	// 名义时长来自板级输出规格，零 PTS 无法作为轨道时钟锚点。
	return VideoCodecForKind(f.Kind) == format.Codec && f.Width == format.Width && f.Height == format.Height &&
		f.DurationUS == format.DurationUS && f.TimestampUS > 0
}

// RequestKeyframe 合并 RTCP 提示，SDK 回调不访问 socket。
// PLI 和 FIR 的高峰合并为一位，由唯一读任务实际写出。
// SDK 迟到回调不接触已经关闭的连接。
func (v *LiveVideo) RequestKeyframe() { v.idr.Store(true) }

// Close 关闭连接以唤醒读取，等待队列关闭后才交接观看资源。
func (v *LiveVideo) Close() {
	// 等待读任务关队列后，观看工作者可以安全交接另一个源。
	// 新的设备连接会在上一副路 SDK 清理之后被 C 端接管。
	_ = v.conn.Close()
	<-v.done
}

// read 用有界队列吸收短暂发送抖动。溢出时从下一个可用 IDR 恢复参考链。
func (v *LiveVideo) read(frames chan Frame, format VideoFormat, last uint64) {
	defer close(v.done)
	defer close(frames)
	defer v.conn.Close()
	// 第一帧已交给调用者，初始参考链有效。
	// 丢帧只改变副路本地恢复状态，主路录制无须参与。
	queue := frameSubscriber{frames: frames}
	var received, dropped, overflows int
	window := time.Now()
	for {
		// 每次写超时限制单次提示占用，设备侧继续限制实际 IDR 请求频率。
		// 成功清除提示位在写之前发生，期间新到的 PLI 会留给下一轮。
		if v.idr.Swap(false) {
			if v.conn.SetWriteDeadline(time.Now().Add(200*time.Millisecond)) != nil || writeAll(v.conn, []byte{0}) != nil {
				return
			}
		}
		// 两秒期限覆盖一次完整帧，而非单次 read。
		// 编码器断流后及时关闭队列，通知观看方进行清理。
		if v.conn.SetReadDeadline(time.Now().Add(2*time.Second)) != nil {
			return
		}
		// 切档会关闭连接，因此 in-band 尺寸变化或 PTS 回退明确视为故障。
		// SDK pack 借用在 C 端已经结束，Go 持有独立的 AU。
		frame, err := ReadFrame(v.conn, 512*1024)
		if err != nil {
			if !errors.Is(err, net.ErrClosed) {
				slog.Warn("live auxiliary socket ended", "width", format.Width, "height", format.Height, "video_codec", format.Codec, "error", err)
			}
			return
		}
		if !validLiveVideoFrame(frame, format) || frame.TimestampUS <= last {
			slog.Warn("live auxiliary frame metadata rejected", "width", format.Width, "height", format.Height, "video_codec", format.Codec,
				"last_pts_us", last, "frame_pts_us", frame.TimestampUS)
			return
		}
		// 每帧重新核对真实 IDR 标志，协议字段不能替代 NAL 验证。
		// 对端故障时不允许混入未验证的恢复帧。
		key, _, err := InspectVideo(frame)
		if err != nil {
			slog.Warn("live auxiliary frame validation failed", "width", format.Width, "height", format.Height, "video_codec", format.Codec,
				"frame_pts_us", frame.TimestampUS, "error", err)
			return
		}
		last = frame.TimestampUS
		frame.ObservedAt = time.Now()
		received++
		if queue.waitingKey && !key {
			dropped++
		} else if !queue.offer(Viewer, frame) {
			overflows++
			dropped += drainFrames(frames)
			// 一帧完整 IDR 自带恢复参数，可以顶替刚失去参考链的队列。
			// 只有它也无法入队或本帧为 P 帧时才向编码器继续请求恢复点。
			queue.waitingKey = !key || !queue.offer(Viewer, frame)
			if queue.waitingKey {
				dropped++
				v.RequestKeyframe()
			}
		} else {
			queue.waitingKey = false
		}
		// 每个窗口最多一条异常统计，只记录帧计数，不在实时路径输出视频数据。
		if frame.ObservedAt.Sub(window) >= 5*time.Second {
			if overflows != 0 {
				slog.Warn("live auxiliary queue overflow", "width", format.Width, "height", format.Height, "video_codec", format.Codec,
					"received", received, "discarded", dropped, "overflows", overflows)
			}
			window, received, dropped, overflows = frame.ObservedAt, 0, 0, 0
		}
	}
}
