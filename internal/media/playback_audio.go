package media

import (
	"context"
	"encoding/binary"
	"errors"
	"io"
	"os"
	"os/exec"
	"time"
)

// PlaybackEncoder 独占一个只处理历史音频的 C 子进程。两个匿名管道均有读写期限，
// 不用设备媒体 socket，不给缓存写盘，取消观看可以中断正在进行的解码。
type PlaybackEncoder struct {
	cmd     *exec.Cmd
	cancel  context.CancelFunc
	in, out *os.File
}

// NewPlaybackEncoder 从受信任的本机媒体配置启动固定子命令。ctx 属于整次播放代次。
func NewPlaybackEncoder(ctx context.Context, path string) (*PlaybackEncoder, error) {
	child, cancel := context.WithCancel(ctx)
	cmd := exec.CommandContext(child, path, "--playback-audio")
	in, err := cmd.StdinPipe()
	if err != nil {
		cancel()
		return nil, err
	}
	out, err := cmd.StdoutPipe()
	if err != nil {
		cancel()
		_ = in.Close()
		return nil, err
	}
	if err = cmd.Start(); err != nil {
		cancel()
		_ = in.Close()
		_ = out.Close()
		return nil, err
	}
	return &PlaybackEncoder{cmd: cmd, cancel: cancel, in: in.(*os.File), out: out.(*os.File)}, nil
}

// Decode 提交一个合法大小的 raw AAC 包。每包 1024 点，加上余数只可能产生 3 或 4 包。
// 帧数和长度均先校验后分配，子进程异常退出或超时直接向工作者返回失败。
func (p *PlaybackEncoder) Decode(raw []byte) ([][]byte, error) {
	if len(raw) == 0 || len(raw) > 768 {
		return nil, errors.New("invalid playback AAC length")
	}
	until := time.Now().Add(time.Second)
	if err := p.in.SetWriteDeadline(until); err != nil {
		return nil, err
	}
	if err := p.out.SetReadDeadline(until); err != nil {
		return nil, err
	}
	var size [2]byte
	binary.BigEndian.PutUint16(size[:], uint16(len(raw)))
	if _, err := p.in.Write(size[:]); err != nil {
		return nil, err
	}
	if _, err := p.in.Write(raw); err != nil {
		return nil, err
	}
	if _, err := io.ReadFull(p.out, size[:1]); err != nil {
		return nil, err
	}
	count := int(size[0])
	if count != 3 && count != 4 {
		return nil, errors.New("invalid playback Opus packet count")
	}
	out := make([][]byte, count)
	for i := range out {
		if _, err := io.ReadFull(p.out, size[:]); err != nil {
			return nil, err
		}
		n := binary.BigEndian.Uint16(size[:])
		if n == 0 || n > 1275 {
			return nil, errors.New("invalid playback Opus size")
		}
		out[i] = make([]byte, n)
		if _, err := io.ReadFull(p.out, out[i]); err != nil {
			return nil, err
		}
	}
	return out, nil
}

// Close 在等待子进程前关闭管道并取消，暂停与拖动均不遗留解码器或采样余数。
func (p *PlaybackEncoder) Close() {
	p.cancel()
	_ = p.in.Close()
	_ = p.out.Close()
	_ = p.cmd.Wait()
}
