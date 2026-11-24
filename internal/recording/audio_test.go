// ADTS 头中采样率索引、声道与块数分别构造。
// 包长需要与实际字节数一致，不能用缓冲容量代替。
// 人工 AAC 内容仅供容器组织，不宣称能播放为真实声音。
// 人工 H.264 帧来自既有许可样例与测试构造。
// 视频 PTS 和音频 PTS 使用相同受控单调起点。
// UTC 锚点独立于快速运行测试时的磁盘耗时。
// 音频先入队，验证视频 GOP 能提取对应区间。
// 封装后关闭写入器，再从磁盘重新读取索引。
// 恢复校验读取实际 fMP4 初始化与分片。
// 轨道标记必须与容器里真实存在的 AAC 轨道一致。
// 音频缺口不能通过任意时长样本被隐藏。
// 错误采样率不能被默认为本期固定配置。
// 测试只使用私有临时目录，不进入真实 TF 准备流程。
// 真实编码器时延和音视频同步仍需板端录制验证。
// 录音轨回归使用人工 AAC 载荷，只验证公开帧头、时钟与容器边界。
// 人工载荷不可当作真实声音解码验收，真实 AAC 仍需板端检查。
package recording

import (
	"context"
	"io"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/bluenviron/mediacommon/v2/pkg/formats/fmp4"
	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// testAAC 构造单帧 AAC-LC/16kHz/mono ADTS 头。
// 包内音频是人工数据，不能用于声学质量结论。
func testAAC(pts uint64) media.AudioFrame {
	p := []byte{0xff, 0xf1, 0x60, 0x40, 0x01, 0x5f, 0xfc, 0, 0, 0}
	size := len(p)
	p[3] = (p[3] & 0xfc) | byte(size>>11)
	p[4] = byte(size >> 3)
	p[5] = byte(size<<5) | 0x1f
	return media.AudioFrame{Frame: media.Frame{Kind: media.AudioAAC, TimestampUS: pts, DurationUS: 64000, Payload: p}, Generation: 1}
}

// TestAACValidationAndAVRecovery 验证多轨初始化和持久恢复仍核对每条轨道。
// 双轨分片在重新读取时仍须覆盖真实 GOP。
func TestAACValidationAndAVRecovery(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	options.Audio = true
	store := openTestStore(t, path, options)
	engine := NewEngine(store, nil)
	for pts := uint64(1000000); pts < 2300000; pts += 64000 {
		if err := engine.PushAudio(testAAC(pts)); err != nil {
			t.Fatal(err)
		}
	}
	now := time.Now()
	for _, frame := range []media.Frame{engineFrame(now, 1000000, 1, true), engineFrame(now, 1100000, 2, false), engineFrame(now, 1200000, 3, true)} {
		if err := engine.Push(frame); err != nil {
			t.Fatal(err)
		}
	}
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}
	entries, err := filepath.Glob(filepath.Join(path, "*.idx"))
	if err != nil || len(entries) == 0 {
		t.Fatal("missing AV index", err)
	}
	index, err := readIndexFile(entries[0])
	if err != nil {
		t.Fatal(err)
	}
	if !index.Audio {
		t.Fatal("AAC track flag missing")
	}
	file, err := os.Open(filepath.Join(path, index.ID+".mp4"))
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	if err = verifyCommitted(file, index); err != nil {
		t.Fatal(err)
	}
	// 时间戳断裂不能被忽略或补出静音。
	other := NewEngine(nil, nil)
	if err = other.PushAudio(testAAC(1000000)); err != nil {
		t.Fatal(err)
	}
	if err = other.PushAudio(testAAC(1200000)); err != nil || len(other.audioSamples) != 1 || other.audioSamples[0].pts != 1200000 {
		t.Fatalf("AAC did not resume from the real sample after the gap: %v", err)
	}
	malformed := testAAC(1064000)
	malformed.Payload[2] = 0
	if other.PushAudio(malformed) == nil {
		t.Fatal("unsupported AAC format accepted")
	}
}

// readIndexFile 通过正式解码器核对实际磁盘快照，不只观察内存状态。
func readIndexFile(path string) (Index, error) {
	file, err := os.Open(path)
	if err != nil {
		return Index{}, err
	}
	defer file.Close()
	return decodeIndex(file, filepath.Base(path[:len(path)-4]))
}

// TestAACAtVideoBoundaries 让一个包从关键帧前十微秒开始，覆盖相邻两个 GOP。
// 麦克风就绪前保持视频覆盖，之后分片的 AAC 时钟须首尾相接。
func TestAACAtVideoBoundaries(t *testing.T) {
	options := testOptions()
	options.Audio = true
	path := t.TempDir()
	store := openTestStore(t, path, options)
	engine := NewEngine(store, nil)
	now := time.Now()
	// 这批合成 AAC 连续。第一个包远晚于首个视频帧，下一 IDR 能覆盖。
	const start = uint64(1200000)
	const firstAudio = start + 8000
	for pts := firstAudio; pts < start+700000; pts += 64000 {
		if err := engine.PushAudio(testAAC(pts)); err != nil {
			t.Fatal(err)
		}
	}
	for i, pts := range []uint64{1000000, 1100000, start, start + 100000, start + 200010, start + 300010, start + 400000} {
		// start+200000 恰是一个 AAC 首样本；它应写入第二个有效 IDR 之前的分片。
		if err := engine.Push(engineFrame(now, pts, uint64(i+1), i%2 == 0)); err != nil {
			t.Fatal(err)
		}
	}
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}
	entries, err := filepath.Glob(filepath.Join(path, "*.idx"))
	if err != nil || len(entries) != 1 {
		t.Fatalf("expected one recording, got %v: %v", entries, err)
	}
	index, err := readIndexFile(entries[0])
	if err != nil || index.CaptureStartUS != 1000000 || len(index.Fragments) != 4 || !index.Fragments[0].VideoOnly {
		t.Fatalf("unexpected recording boundaries: %+v, %v", index, err)
	}
	file, err := os.Open(filepath.Join(path, index.ID+".mp4"))
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	// 同时走断电恢复使用的容器校验，确保时间轴能被既有读者重新打开。
	if err := verifyCommitted(file, index); err != nil {
		t.Fatal(err)
	}
	// 读回已经封装的 trun 和 tfdt；只有逐轨检查才能发现边界处漏了一个包。
	nextTick := (firstAudio - index.CaptureStartUS) * 16000 / 1000000
	for i, fragment := range index.Fragments {
		if i > 0 && fragment.StartUS != index.Fragments[i-1].EndUS {
			t.Fatal("gap between continuous video fragments", fragment)
		}
		data := make([]byte, fragment.Length)
		if _, err := file.ReadAt(data, int64(fragment.Offset)); err != nil {
			t.Fatal(err)
		}
		var parts fmp4.Parts
		if err := parts.Unmarshal(data); err != nil {
			t.Fatal(err)
		}
		if i == 0 {
			if len(parts) != 1 || len(parts[0].Tracks) != 1 {
				t.Fatal("video before microphone readiness must not contain synthetic AAC")
			}
			continue
		}
		if fragment.VideoOnly || len(parts) != 1 || len(parts[0].Tracks) != 2 {
			t.Fatal("missing recorded audio or video")
		}
		audio := parts[0].Tracks[1]
		if audio.ID != 2 || audio.BaseTime != nextTick || len(audio.Samples) == 0 {
			t.Fatalf("fragment %d: audio starts at %d, expected %d", i, audio.BaseTime, nextTick)
		}
		nextTick += uint64(len(audio.Samples)) * 1024
	}
}

// TestAACShortGOPAndGapDoNotInterruptVideo 覆盖跨 GOP 的 AAC、真实丢包及继续回放。
func TestAACShortGOPAndGapDoNotInterruptVideo(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	options.Audio = true
	engine := NewEngine(openTestStore(t, path, options), nil)
	start := time.Now().Truncate(time.Millisecond)
	for i, pts := range []uint64{1000000, 1033333, 1066667, 1100000, 1133333} {
		if i == 0 || i == 4 {
			aacPTS := uint64(1000000)
			if i == 4 {
				aacPTS = 1128000 // 跳过中间一个 64 ms 包，恢复点仍用真实 PTS。
			}
			if err := engine.PushAudio(testAAC(aacPTS)); err != nil {
				t.Fatal(err)
			}
		}
		frame := engineFrame(start, pts, uint64(i+1), true)
		frame.DurationUS = 33333
		if err := engine.Push(frame); err != nil {
			t.Fatal(err)
		}
	}
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}
	entries, err := filepath.Glob(filepath.Join(path, "*.idx"))
	if err != nil || len(entries) != 1 {
		t.Fatalf("recording split at an AAC boundary: %v, %v", entries, err)
	}
	index, err := readIndexFile(entries[0])
	if err != nil || len(index.Fragments) != 5 || !index.Fragments[1].VideoOnly || !index.Fragments[2].VideoOnly {
		t.Fatalf("unexpected audio and video fragment boundaries: %v", err)
	}
	reader, err := openPlayback(t.Context(), newTestDirectory(t, path), index.RecordingID, time.UnixMicro(index.StartUTCUS), time.Time{})
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	var frames int
	var audioOffsets []time.Duration
	for {
		frame, err := reader.Next(t.Context())
		if err == io.EOF {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		frames++
		for _, sample := range frame.Audio {
			audioOffsets = append(audioOffsets, sample.At.Sub(time.UnixMicro(index.StartUTCUS)))
		}
	}
	if frames != 5 || len(audioOffsets) != 2 || audioOffsets[0] != 0 || audioOffsets[1] != 128*time.Millisecond {
		t.Fatalf("lost video or altered audio timing: %d frames, AAC offsets %v", frames, audioOffsets)
	}
}

// TestRecordingAudioSurvivesStart 验证启动请求结束后，共享采集引用仍然有效。
// 通过 Unix socket 返回本地协议 ACK，覆盖音频引用寿命和控制请求各自的上下文。
func TestRecordingAudioSurvivesStart(t *testing.T) {
	path := filepath.Join(t.TempDir(), "audio.sock")
	listener, err := net.Listen("unix", path)
	if err != nil {
		t.Fatal(err)
	}
	defer listener.Close()

	// 模拟媒体服务查询能力、开启和关闭采集的应答，不操作真实声卡。
	go func() {
		conn, err := listener.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		for {
			frame, err := media.ReadFrame(conn, 65540)
			if err != nil || frame.Kind != media.AudioControl || len(frame.Payload) != 12 {
				return
			}
			reply := make([]byte, 16)
			copy(reply[:10], frame.Payload[:10])
			reply[10] = 15
			if err := media.WriteFrame(conn, media.Frame{Kind: media.AudioStatus, Payload: reply}); err != nil {
				return
			}
		}
	}()

	life, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	hub := media.NewSharedAudio(life, func(ctx context.Context) (*media.Audio, error) {
		return media.DialAudio(ctx, path)
	})
	runner := new(Runner)
	job := new(recordJob)
	audio, err := runner.openRecordingAudio(life, job, hub.Open)
	if err != nil {
		t.Fatal(err)
	}
	defer audio.Close()
	if job.audio != audio {
		t.Fatal("audio reference not assigned to recording job")
	}
	select {
	case <-audio.Done():
		t.Fatal("successful start canceled the recording audio reference")
	default:
	}
}
