// 人工样本只验证本地帧边界和恢复点。解码验证使用独立媒体样本。
package media

import (
	"bytes"
	"testing"
)

// TestVideoCodecsUseSameCIPCHeader 核对两种视频帧经过同一帧头后的完整内容。
// 人工切片只覆盖协议。坏恢复点、未知类型和端点边界均不需要解码器。
func TestVideoCodecsUseSameCIPCHeader(t *testing.T) {
	avc := []byte{0, 0, 1, 0x67, 0x42, 0xe0, 0x1f, 0, 0, 1, 0x68, 0x80, 0, 0, 1, 0x65, 0x80}
	hevc := []byte{0, 0, 0, 1, 0x40, 1, 0x80, 0, 0, 1, 0x42, 1, 0x80, 0, 0, 1, 0x44, 1, 0x80, 0, 0, 0, 1, 0x28, 1, 0x80}
	for _, frame := range []Frame{
		{Kind: H264, Flags: FlagKeyframe, Width: 1280, Height: 720, TimestampUS: 1, DurationUS: 33333, Payload: avc},
		{Kind: H265, Flags: FlagKeyframe, Width: 2560, Height: 1440, TimestampUS: 1, DurationUS: 33333, Payload: hevc},
	} {
		// C 与 Go 约定同一小端帧头。类型号与实际 AU 一起保存。
		var buf bytes.Buffer
		if err := WriteFrame(&buf, frame); err != nil {
			t.Fatal(err)
		}
		if buf.Len() != HeaderSize+len(frame.Payload) || buf.Bytes()[5] != frame.Kind {
			t.Fatal("video type changed the CIPC layout")
		}
		// 从生产读取器取回完整 AU，继而检查实际 NAL 类型。
		got, err := ReadFrame(&buf, 512*1024)
		if err != nil || got.Kind != frame.Kind || got.Width != frame.Width || !bytes.Equal(got.Payload, frame.Payload) {
			t.Fatalf("video frame round trip: kind=%d err=%v", got.Kind, err)
		}
		if key, _, err := InspectVideo(got); err != nil || !key {
			t.Fatalf("keyframe verification: kind=%d err=%v", got.Kind, err)
		}
		// 头部关键帧位损坏时无法建立订阅参考链。
		got.Flags = 0
		if _, _, err := InspectVideo(got); err == nil {
			t.Fatal("unmarked IDR accepted")
		}
	}
	// IDR 还在同一 AU，但 VPS 被删去，不能用上一帧恢复参数代替。
	if _, _, err := InspectVideo(Frame{Kind: H265, Flags: FlagKeyframe, Payload: hevc[7:]}); err == nil {
		t.Fatal("HEVC IDR without VPS accepted")
	}
}

// TestHEVCRejectsMultiplePictures 核对一个本地帧不能提交两张图像。
// 后续切片共享首切片的图像，所以切片头首位为零时允许继续。
func TestHEVCRejectsMultiplePictures(t *testing.T) {
	first := []byte{0, 0, 1, 0x02, 1, 0x80}
	follow := []byte{0, 0, 1, 0x02, 1, 0x40}
	frame := Frame{Kind: H265, Payload: append(first, follow...)}
	if key, _, err := InspectVideo(frame); err != nil || key {
		t.Fatalf("multi-slice P picture failed validation: %v", err)
	}
	frame.Payload = append(frame.Payload, first...)
	if _, _, err := InspectVideo(frame); err == nil {
		t.Fatal("two HEVC pictures accepted in one CIPC frame")
	}
}
