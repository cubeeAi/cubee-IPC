// 本文件使用本机测试输入验证协议与生命周期边界。
// 测试替身不代表真实硬件或平台已经通过验收。
package rtc

import (
	"bytes"
	"context"
	"errors"
	"io"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	lksdk "github.com/livekit/server-sdk-go/v2"
	"github.com/pion/interceptor"
	"github.com/pion/rtp"
	"github.com/pion/webrtc/v4"
	sample "github.com/pion/webrtc/v4/pkg/media"
)

// TestCanceledJoinDoesNotStartNetwork 验证入房前取消。
// 凭据满足本地格式检查，但上下文已经取消。
// Join 必须返回 context.Canceled。
// room 仍为空，证明未创建网络房间。
// 该测试不连接真实 LiveKit。
func TestCanceledJoinDoesNotStartNetwork(t *testing.T) {
	c, err := New(Options{})
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	// 先取消再调用 Join。
	// 返回值和房间未创建同时检查。
	// 避免仅返回取消错误但后台仍联网。
	cancel()
	err = c.Join(ctx, cubee.SessionCredentials{LiveKitURL: "wss://fixture.invalid", Token: "fictional", Identity: "device:fixture", Room: "fixture", ExpiresAt: time.Now().Add(time.Minute).UTC().Format(time.RFC3339)})
	if !errors.Is(err, context.Canceled) || c.(*client).room != nil {
		t.Fatal("canceled join started a room")
	}
}

// TestStartVideoRequiresAuthenticatedRoom 验证分开入房和发布后，未入房的客户端不能启动轨道。
func TestStartVideoRequiresAuthenticatedRoom(t *testing.T) {
	c, err := New(Options{})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	format := media.VideoFormat{Codec: media.CodecH264, Profile: "42001f", Width: 1280, Height: 720}
	if err := c.StartVideo(context.Background(), format); !errors.Is(err, ErrDisconnected) {
		t.Fatalf("StartVideo without join: %v", err)
	}
	if c.VideoSID() != "" || c.(*client).startingVideo {
		t.Fatal("StartVideo changed publication state before join")
	}
}

// rtpCapture 充当已协商的本地轨道与写端。按包记录边界，避免开启真实网络。
type rtpCapture struct {
	codec   webrtc.RTPCodecParameters
	sizes   []int
	markers []bool
}

// CodecParameters 返回本次假定已与接收端商定的唯一编码。
func (c *rtpCapture) CodecParameters() []webrtc.RTPCodecParameters {
	return []webrtc.RTPCodecParameters{c.codec}
}

// 数据路径只需要唯一身份和写端；测试关闭所有 RTP 扩展、重传与 FEC。
func (*rtpCapture) ID() string                                             { return "test-video" }
func (*rtpCapture) SSRC() webrtc.SSRC                                      { return 1 }
func (*rtpCapture) SSRCRetransmission() webrtc.SSRC                        { return 0 }
func (*rtpCapture) SSRCForwardErrorCorrection() webrtc.SSRC                { return 0 }
func (*rtpCapture) HeaderExtensions() []webrtc.RTPHeaderExtensionParameter { return nil }
func (c *rtpCapture) WriteStream() webrtc.TrackLocalWriter                 { return c }

// RTCPReader 以 EOF 结束 SDK 读取任务，模拟本地绑定时没有接收端反馈。
func (*rtpCapture) RTCPReader() interceptor.RTCPReader {
	return interceptor.RTCPReaderFunc(func([]byte, interceptor.Attributes) (int, interceptor.Attributes, error) {
		return 0, nil, io.EOF
	})
}

// WriteRTP 在写端只保存负载长度和 marker，不保存压缩图像字节。
func (c *rtpCapture) WriteRTP(h *rtp.Header, p []byte) (int, error) {
	c.sizes = append(c.sizes, len(p))
	c.markers = append(c.markers, h.Marker)
	return len(p), nil
}

// Write 拒绝未分包的路径，预编码样本应经过 SDK packetizer。
func (*rtpCapture) Write([]byte) (int, error) { return 0, errors.New("expected RTP packets") }

// TestVideoCapabilitiesPublishRTP 用已固定版本 LiveKit SDK 进行真实 RTP 分包。
// 对照两种视频能力，检查大于 MTU 的单个 AU 被分为多个包且只有尾包带 marker。
func TestVideoCapabilitiesPublishRTP(t *testing.T) {
	for _, test := range []struct {
		format media.VideoFormat
		mime   string
		nal    []byte
	}{
		{media.VideoFormat{Codec: media.CodecH264, Profile: "42001f"}, webrtc.MimeTypeH264, []byte{0x41}},
		{media.VideoFormat{Codec: media.CodecH265}, webrtc.MimeTypeH265, []byte{0x02, 1}},
	} {
		t.Run(string(test.format.Codec), func(t *testing.T) {
			capability, err := videoCapability(test.format)
			if err != nil || capability.MimeType != test.mime || capability.ClockRate != 90000 {
				t.Fatalf("invalid %s RTP capability: %+v %v", test.mime, capability, err)
			}
			track, err := lksdk.NewLocalSampleTrack(capability)
			if err != nil {
				t.Fatal(err)
			}
			defer track.Close()
			capture := &rtpCapture{codec: webrtc.RTPCodecParameters{RTPCodecCapability: capability, PayloadType: 116}}
			if _, err = track.Bind(capture); err != nil {
				t.Fatal(err)
			}
			defer track.Unbind(capture)
			// 人工增量切片足够触发分片，无须解码或将样本落盘。
			payload := append([]byte{0, 0, 0, 1}, test.nal...)
			payload = append(payload, bytes.Repeat([]byte{0x80}, 2800)...)
			if err = track.WriteSample(sample.Sample{Data: payload, Duration: time.Second / 30, PacketTimestamp: 1}, nil); err != nil {
				t.Fatal(err)
			}
			if len(capture.sizes) < 2 {
				t.Fatal("large AU was not fragmented by SDK")
			}
			for i, size := range capture.sizes {
				if size < 1 || size >= 1500 || capture.markers[i] != (i == len(capture.sizes)-1) {
					t.Fatalf("unexpected RTP packet size or marker: packet=%d size=%d", i, size)
				}
			}
		})
	}
}
