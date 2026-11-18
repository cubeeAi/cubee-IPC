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
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"os"
	"path/filepath"
	"testing"
	"time"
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
// 关闭前覆盖完整 GOP，防止把缺失尾音当作完整提交。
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
	if other.PushAudio(testAAC(1200000)) == nil {
		t.Fatal("AAC discontinuity accepted")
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
