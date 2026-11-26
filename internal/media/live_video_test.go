package media

import (
	"context"
	"fmt"
	"io"
	"net"
	"path/filepath"
	"testing"
	"time"
)

// TestAuxVideoKeepsBurstAndUsesRecoveryIDR 模拟短时发送暂停及进一步超限。
// 前四个增量 AU 应原序交付。队列溢出时，正好到达的有效 IDR 可以立即恢复参考链。
func TestAuxVideoKeepsBurstAndUsesRecoveryIDR(t *testing.T) {
	reader, writer := net.Pipe()
	defer writer.Close()
	frames := make(chan Frame, viewerQueueFrames)
	video := &LiveVideo{conn: reader, done: make(chan struct{})}
	go video.read(frames, VideoFormat{Width: 640, Height: 360, Codec: CodecH264, DurationUS: 33333}, 1)
	defer video.Close()

	var sequence uint64
	// 人工 AU 只复现边界和排队顺序；写端期限让错误的 PLI 等待能快速暴露。
	write := func(key bool) uint64 {
		sequence++
		frame := Frame{Kind: H264, Width: 640, Height: 360, TimestampUS: 1 + sequence*33333, DurationUS: 33333,
			Payload: []byte{0, 0, 1, 0x41, 0x80}}
		if key {
			frame.Flags = FlagKeyframe
			frame.Payload = []byte{0, 0, 0, 1, 0x67, 0x42, 0xe0, 0x1f, 0, 0, 1, 0x68, 0xab, 0, 0, 1, 0x65, 0xab}
		}
		if err := writer.SetWriteDeadline(time.Now().Add(time.Second)); err != nil {
			t.Fatal(err)
		}
		if err := WriteFrame(writer, frame); err != nil {
			t.Fatal(err)
		}
		return frame.TimestampUS
	}
	read := func(want uint64) {
		select {
		case frame, ok := <-frames:
			if !ok || frame.TimestampUS != want {
				t.Fatalf("wanted PTS %d, got %d (open %t)", want, frame.TimestampUS, ok)
			}
		case <-time.After(time.Second):
			t.Fatalf("timed out waiting for PTS %d", want)
		}
	}
	var burst [viewerQueueFrames]uint64
	for i := range burst {
		burst[i] = write(false)
	}
	for _, point := range burst {
		read(point)
	}
	for range burst {
		write(false)
	}
	key := write(true)
	successor := write(false)
	read(key)
	read(successor)
}

// TestViewerQueueCapsUHDBursts 验证多个大 AU 可以排队，字节上限先于槽位上限生效。
func TestViewerQueueCapsUHDBursts(t *testing.T) {
	queue := frameSubscriber{frames: make(chan Frame, viewerQueueFrames)}
	maxAU := Frame{Payload: make([]byte, 512*1024)}
	for range 4 {
		if !queue.offer(Viewer, maxAU) {
			t.Fatal("viewer discarded a UHD burst within the byte budget")
		}
	}
	if queue.offer(Viewer, Frame{Payload: []byte{1}}) {
		t.Fatal("viewer allowed payload beyond two MiB")
	}
	<-queue.frames
	if !queue.offer(Viewer, maxAU) {
		t.Fatal("viewer did not reclaim payload quota after dequeue")
	}
}

// TestAuxVideoCodecRequest 通过真实 Unix socket 检查档位和编码请求字节。
// 1440p H.264 回退必须打开副路，720p 标准档应保留 15 fps 的旧节拍。
// 对端只提供协议合法的人工首帧，不模拟硬编资源或回执。
func TestAuxVideoCodecRequest(t *testing.T) {
	for _, test := range []struct {
		name      string
		quality   VideoQuality
		main, aux VideoFormat
		request   byte
	}{
		{"uhd-avc", QualityUHD,
			VideoFormat{Width: 2560, Height: 1440, Codec: CodecH265, DurationUS: 33333},
			VideoFormat{Width: 2560, Height: 1440, Codec: CodecH264, DurationUS: 33333}, 4},
		{"hd-hevc", QualityHD,
			VideoFormat{Width: 2560, Height: 1440, Codec: CodecH265, DurationUS: 33333},
			VideoFormat{Width: 1920, Height: 1080, Codec: CodecH265, DurationUS: 33333}, 0x83},
		{"720p15-avc", QualityStandard,
			VideoFormat{Width: 1280, Height: 720, Codec: CodecH265, DurationUS: 66666},
			VideoFormat{Width: 1280, Height: 720, Codec: CodecH264, DurationUS: 66666}, 2},
	} {
		t.Run(test.name, func(t *testing.T) {
			// 每个用例独占 Unix 路径，模拟 C 识别首字节后才创建编码器。
			socket := filepath.Join(t.TempDir(), "video")
			listener, err := net.Listen("unix", socket+".live")
			if err != nil {
				t.Fatal(err)
			}
			defer listener.Close()
			result := make(chan error, 1)
			go func() {
				conn, err := listener.Accept()
				if err != nil {
					result <- err
					return
				}
				defer conn.Close()
				if err := conn.SetDeadline(time.Now().Add(time.Second)); err != nil {
					result <- err
					return
				}
				var request [1]byte
				if _, err = io.ReadFull(conn, request[:]); err != nil {
					result <- err
					return
				}
				if request[0] != test.request {
					result <- fmt.Errorf("aux request byte = %02x, want %02x", request[0], test.request)
					return
				}
				// 只有请求值匹配时才用对端配置封装完整 IDR。
				f := Frame{Kind: H264, Flags: FlagKeyframe, Width: test.aux.Width, Height: test.aux.Height,
					DurationUS: test.aux.DurationUS, TimestampUS: 1,
					Payload: []byte{0, 0, 1, 0x67, 0x42, 0xe0, 0x1f, 0, 0, 1, 0x68, 0x80, 0, 0, 1, 0x65, 0x80}}
				if test.aux.Codec == CodecH265 {
					f.Kind = H265
					f.Payload = []byte{0, 0, 1, 0x40, 1, 0x80, 0, 0, 1, 0x42, 1, 0x80, 0, 0, 1, 0x44, 1, 0x80, 0, 0, 1, 0x26, 1, 0x80}
				}
				result <- WriteFrame(conn, f)
			}()
			// 摄像头格式与请求规格各自验证，防止 Go 将录像编码错用为副路编码。
			p := &Process{options: ProcessOptions{SocketPath: socket}, format: test.main}
			ctx, cancel := context.WithTimeout(context.Background(), time.Second)
			defer cancel()
			video, err := p.OpenLiveVideo(ctx, test.quality, test.aux.Codec)
			if err != nil {
				t.Fatal(err)
			}
			defer video.Close()
			if err = <-result; err != nil || !validLiveVideoFrame(video.First, test.aux) {
				t.Fatalf("aux video refused expected format: %v", err)
			}
		})
	}
}
