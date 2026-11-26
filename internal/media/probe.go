package media

import (
	"context"
	"errors"
	"os"
	"time"
)

// ProbeResult 汇总本次真实采集诊断的计数与编码配置。
// 只保留统计，不保存帧载荷或将媒体写入磁盘。
type ProbeResult struct {
	// 完整帧、关键帧与实际载荷字节分别累计。
	Frames, Keyframes, Bytes int
	// Codec 和 H.264 Profile 来自已校验的真实恢复帧。
	Codec   VideoCodec
	Profile string
}

// Probe verifies actual child capture, Unix framing, timestamps and a requested
// fresh IDR without contacting MQTT or retaining media.
// Probe 验证真实子进程、完整帧传输及主动关键帧请求。
// 诊断总预算 15 秒，消费 30 帧并在中途再请求一次 IDR。
// 退出时使用独立五秒预算停止摄像头，清理失败也作为诊断错误。
// 本路径不访问 MQTT、LiveKit 或其他平台服务。
func Probe(ctx context.Context, executable, board, socket string) (result ProbeResult, err error) {
	camera, err := NewProcess(ctx, ProcessOptions{Executable: executable, BoardConfig: board, SocketPath: socket, Diagnostics: os.Stderr})
	if err != nil {
		return result, err
	}
	// 清理错误不能覆盖先前的采集故障。
	// 没有其他错误时，停止失败同样使诊断不能报告通过。
	defer func() {
		stop, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if stopped := camera.Stop(stop); err == nil {
			err = stopped
		}
	}()
	// 诊断使用统一总预算，不对每帧重新计时。
	bounded, cancel := context.WithTimeout(ctx, 15*time.Second)
	defer cancel()
	// 进程已运行仍须经过真实帧就绪验证。
	if err = camera.Start(bounded); err != nil {
		return result, err
	}
	// Start 已经等待可恢复的首个 IDR，通过后再读取实际编码 profile。
	format := camera.VideoFormat()
	result.Codec, result.Profile = format.Codec, format.Profile
	frames, detach, err := camera.Subscribe()
	if err != nil {
		return result, err
	}
	// 停止消费前释放唯一订阅名额。
	defer detach()
	// 计数以完整帧为单位，通道关闭不能当作正常采集完成。
	// 父上下文取消和总时限都能打断收帧。
	for result.Frames < 30 {
		select {
		// 超时或取消都结束收帧，不继续凑统计。
		case <-bounded.Done():
			return result, bounded.Err()
		case frame, ok := <-frames:
			if !ok {
				return result, errors.New("camera stream ended during probe")
			}
			// 仅完整收到的帧计入数量。
			result.Frames++
			// 字节数来自实际编码载荷，不是理论码率。
			result.Bytes += len(frame.Payload)
			// 关键帧标志此前已由媒体进程校验。
			if frame.Flags&FlagKeyframe != 0 {
				result.Keyframes++
			}
			// 在已有连续采集后主动请求新 IDR，验证控制方向也可到达 C 层。
			if result.Frames == 15 {
				// 只提交请求，实际硬件调用由 C 采集线程处理。
				camera.RequestKeyframe()
			}
		}
	}
	// 至少需要起始与后续关键帧，单个启动 IDR 不足以通过请求检查。
	if result.Keyframes < 2 {
		return result, errors.New("requested IDR did not reach Go")
	}
	// 计数条件与资源清理均成功才报告通过。
	return result, nil
}
