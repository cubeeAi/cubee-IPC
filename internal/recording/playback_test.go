// 本文件在临时目录验证真实分片读取，不触碰 TF、平台或摄像头。
// 人工样本验证协议与事务，ffmpeg 合成样本另验证标准解码兼容性。
package recording

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/bluenviron/mediacommon/v2/pkg/codecs/h264"
	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// playbackFixture 建立一个包含三个可独立定位 GOP 的完成录像。
// 复用现有 Engine 生成索引，不能手写一份恰好迎合读取器的假快照。
// 所有文件都在 testing 临时目录，测试不会打开配置中的块设备。
// 采用生产 Engine 和 Store 的提交过程建立合法索引与摘要。
// 目标分段设为六十秒，三个 GOP 保持同一逻辑录像身份。
// 每个 GOP 有独立 IDR，样本总数可用于发现把分片误当帧的实现。
// UTC 起点截为毫秒，排除无关的显示舍入误差。
// PTS、序号和观察时刻共同递增，不通过修改 mtime 建立时间轴。
// 正常关闭提交最后一个 GOP，未完成文件不参与此测试。
// 返回实际索引中的业务身份，不能用物理文件名替代。
// 测试目录所有权由调用方读取器分别打开和关闭。
// 人工片段只验证封装与事务，真实解码单独使用合成编码器。
func playbackFixture(t *testing.T) (string, Index, time.Time) {
	t.Helper()
	path := t.TempDir()
	options := testOptions()
	options.SegmentSeconds = 60
	store := openTestStore(t, path, options)
	engine := NewEngine(store, func() {})
	start := time.Now().UTC().Truncate(time.Millisecond)
	// 样本间隔与 DurationUS 相同，预期没有人为制造的 UTC 缺口。
	// 每十帧一个同步样本，恢复点可以不依赖读取器算法预先确定。
	// 完整 AU 通过现有 Engine 检查，测试不直接拼接 moof。
	// 最后关闭把第三组尾部提交为可用段，未提交尾部不进入结果。
	for n := 0; n < 30; n++ {
		if err := engine.Push(engineFrame(start, 1000000+uint64(n)*100000, uint64(n+1), n%10 == 0)); err != nil {
			t.Fatal(err)
		}
	}
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}
	dir := newTestDirectory(t, path)
	defer dir.Close()
	var index Index
	if err := dir.Names(func(name string) error {
		if strings.HasSuffix(name, ".idx") {
			var err error
			index, err = readIndex(dir, strings.TrimSuffix(name, ".idx"))
			return err
		}
		return nil
	}); err != nil || index.RecordingID == "" {
		t.Fatalf("fixture index: %v", err)
	}
	return path, index, start
}

// TestPlaybackLogicalSeekAndRemoval 验证业务 ID、IDR 起点、样本数与删除失效。
// 暂停后再打开必须重查媒体，不能使用先前保留的 FD 播放已经覆盖的录像。
// 目标在第二 GOP 中间，实际起点必须回到该 GOP 的同步样本。
// 首帧的实际时间要与 Info.Position 一致。
// 读取到 EOF 的样本总数同时核对分片遍历与单帧拆包。
// 如果把一次 ReadAt 当一帧，二十帧断言会直接失败。
// 读取结束后显式关闭，删除不能被测试自身 FD 保留掩盖。
// 保留独立业务报告而删除媒体与索引，模拟平台仍持有旧记录。
// 重新按业务身份打开必须报告不存在，不能恢复旧内容。
// 物理删除仅针对测试刚生成的受管文件，不递归处理目录。
// 每一次文件操作都检查错误，避免测试前提没有成立。
// 查询成功和真实解码成功在用例间分开表述。
func TestPlaybackLogicalSeekAndRemoval(t *testing.T) {
	path, index, start := playbackFixture(t)
	ctx := context.Background()
	reader, err := openPlayback(ctx, newTestDirectory(t, path), index.RecordingID, start.Add(1500*time.Millisecond), time.Time{})
	if err != nil {
		t.Fatal(err)
	}
	if !reader.Info().Position.Equal(start.Add(time.Second)) {
		t.Fatal("seek did not choose preceding indexed IDR")
	}
	first, err := reader.Next(ctx)
	if err != nil || first.Frame.Flags&media.FlagKeyframe == 0 || !first.At.Equal(reader.Info().Position) {
		t.Fatalf("recovery sample: %v", err)
	}
	// 从第二个 GOP 开始还应有二十帧，不能把 moof/mdat 块当成一帧。
	count := 1
	for {
		_, err = reader.Next(ctx)
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		count++
	}
	// seek 后样本数量独立于编码器分片数量。
	// 这个断言可捕获一次读取块被错误当作整帧、漏样本或重复首帧。
	if count != 20 {
		t.Fatalf("read %d frames, want 20", count)
	}
	if err = reader.Close(); err != nil {
		t.Fatal(err)
	}
	// 窗口结束落在一帧中间，样本展示时长必须精确收敛到窗口边界。
	// 仍从前一个 IDR 解码，但不能把最后一帧的完整时长越界发送。
	// 窗口以 UTC 定义而不是文件字节数，允许结束点落在一帧之内。
	// 第一帧仍从一秒 IDR 开始，尾部则只允许展示到一点五五秒。
	// 因此恢复精度和窗口结束精度分别验证，不能混用一个截断规则。
	// 读取器失败时不能把零时间误认为正确的窗口终点。
	windowEnd := start.Add(1550 * time.Millisecond)
	window, err := openPlayback(ctx, newTestDirectory(t, path), index.RecordingID, start.Add(1500*time.Millisecond), windowEnd)
	if err != nil {
		t.Fatal(err)
	}
	var lastEnd time.Time
	for {
		frame, e := window.Next(ctx)
		if errors.Is(e, io.EOF) {
			break
		}
		if e != nil {
			t.Fatal(e)
		}
		lastEnd = frame.At.Add(time.Duration(frame.Frame.DurationUS) * time.Microsecond)
	}
	if err = window.Close(); err != nil {
		t.Fatal(err)
	}
	// 逐帧累计得到的最后展示结束必须等于明确请求，而不是逻辑文件结束。
	// 这样可以发现 Next 提前 EOF、漏尾帧以及超出窗口三种错误。
	// 不需要真正等待媒体时长就能验证这个容器时间边界。
	if !lastEnd.Equal(windowEnd) {
		t.Fatal("playback sample extended past requested endAt")
	}
	// 保留业务发件箱但删除媒体与索引，复现循环清理后的云端旧索引。
	// 删除前已经释放当前读取器，测试不能靠旧目录对象恢复身份。
	// 保留 event 发件箱用于证明历史业务记录不等于媒体仍在。
	if err = os.Remove(filepath.Join(path, index.ID+".idx")); err != nil {
		t.Fatal(err)
	}
	if err = os.Remove(filepath.Join(path, index.ID+".mp4")); err != nil {
		t.Fatal(err)
	}
	_, err = openPlayback(ctx, newTestDirectory(t, path), index.RecordingID, start, time.Time{})
	if PlaybackCode(err) != "RECORDING_NOT_FOUND" {
		t.Fatalf("deleted recording reopened: %v", err)
	}
}

// TestPlaybackReaderDetectsTombstoneAndChecksum 验证已打开的读取器也会发现淘汰。
// 一个 GOP 缓存允许短时完成当前读取，进入下一组前须重新确认正式索引存在。
// 打开后先把正式索引改为墓碑，匹配生产循环覆盖的第一步。
// 已缓存的当前 GOP 允许有界读完，但不能打开下一组。
// 第二组加载必须发现 idx 不再可见并报告资源失效。
// 没有依靠文件列表刷新来通知读取器，验证的是执行时核对。
// 随后恢复索引，仅用于独立校验损坏数据路径。
// 破坏一个已提交字节，保持索引长度和时间元数据不变。
// 摘要失败必须报告媒体损坏，不能返回空结果隐藏故障。
// 测试结束关闭读取器，损坏文件留给临时目录自动清理。
// 该场景不声称模拟了真实卡控制器或物理掉电行为。
// 墓碑与摘要两类失败分别断言稳定协议错误码。
func TestPlaybackReaderDetectsTombstoneAndChecksum(t *testing.T) {
	path, index, start := playbackFixture(t)
	reader, err := openPlayback(context.Background(), newTestDirectory(t, path), index.RecordingID, start, time.Time{})
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	if err = os.Rename(filepath.Join(path, index.ID+".idx"), filepath.Join(path, index.ID+".deleting")); err != nil {
		t.Fatal(err)
	}
	// 允许缓存中的当前一秒 GOP 完成，符合生产读者的有界保留规则。
	// 第十一帧必须触发新分片可见性检查，不能无限使用旧索引。
	// 只看首帧成功无法覆盖这种播放过程中被循环清除的场景。
	for n := 0; n < 10; n++ {
		if _, err = reader.Next(context.Background()); err != nil {
			t.Fatal(err)
		}
	}
	if _, err = reader.Next(context.Background()); PlaybackCode(err) != "RECORDING_REMOVED" {
		t.Fatalf("tombstone ignored: %v", err)
	}
	// 恢复正式索引，再破坏已提交片段；摘要错误不能被当成空录像或成功。
	if err = os.Rename(filepath.Join(path, index.ID+".deleting"), filepath.Join(path, index.ID+".idx")); err != nil {
		t.Fatal(err)
	}
	// 损坏的是已提交片段而不是初始化，分别覆盖两个摘要边界。
	// 文件长度不变，单纯检查 Stat.Size 无法发现这一类错误。
	// 写完立即关闭，不让测试文件句柄影响后续读取结果。
	file, err := os.OpenFile(filepath.Join(path, index.ID+".mp4"), os.O_WRONLY, 0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = file.WriteAt([]byte{0xff}, int64(index.Fragments[0].Offset)); err != nil {
		t.Fatal(err)
	}
	_ = file.Close()
	_, err = openPlayback(context.Background(), newTestDirectory(t, path), index.RecordingID, start, time.Time{})
	if PlaybackCode(err) != "MEDIA_CORRUPT" {
		t.Fatalf("corrupt fragment accepted: %v", err)
	}
}

// TestPlaybackSyntheticVideoDecodes 用标准编码器生成测试图，不保存用户画面。
// 它验证从 Engine 封装到回放 Annex B 的真实解码；没有 LiveKit 或板端结论。
// 输入来自 lavfi 测试图，没有摄像头或用户历史内容。
// 固定帧率、帧数和关键帧周期，使预期恢复点可以独立计算。
// Baseline 编码和关闭场景切换确保每秒一个可预测 GOP。
// AUD 用于找到完整 AU，不能把整段 stdout 当一帧。
// 单 AU 交给正式 H.264 解析器，避免绕过 NAL 边界约束。
// 所有帧经过生产录像 Engine，而非直接复制编码器输出。
// 打开一点五秒时必须返回一秒恢复点，不能声称逐帧准确。
// 回放输出的后续三十帧重新送入独立标准解码器。
// 解码开启严格错误模式，不能用默认容错的零退出码假装通过。
// 解码目标是 null，不把像素数据写入日志或仓库样例。
// 外部工具不存在时显式跳过，结果不能写成真实解码通过。
// 本测试只证明主机封装与恢复兼容性，不代表板端网络链路。
func TestPlaybackSyntheticVideoDecodes(t *testing.T) {
	ffmpeg, err := exec.LookPath("ffmpeg")
	if err != nil {
		t.Skip("ffmpeg not installed; decode verification unavailable")
	}
	cmd := exec.Command(ffmpeg, "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=10", "-frames:v", "40", "-c:v", "libx264", "-profile:v", "baseline", "-preset", "ultrafast", "-x264-params", "keyint=10:min-keyint=10:scenecut=0:aud=1:repeat-headers=1", "-f", "h264", "pipe:1")
	// 编码输出保留在主机内存，不写用户工作区媒体样例。
	// 编码器失败应直接失败，不能在工具存在时降级成跳过。
	// 预设图像和帧数固定，使测试资源不会随输入无限增加。
	encoded, err := cmd.Output()
	if err != nil {
		t.Fatalf("generate synthetic H264: %v", err)
	}
	// 编码器输出是多帧码流，先按 AUD 找完整 AU，再交给单 AU 解析器。
	// 避免把整段录像当作一个超过 NAL 数量预算的 access unit。
	// 扫描只寻找 Annex B 起始码后的 AUD 类型，NAL 内有防竞争字节。
	// 同时识别三字节与四字节前缀，不依赖进程输出块大小。
	// 四十个边界与指定编码帧数一致才继续封装。
	// 每次移动跳过已识别前缀，防止同一起始码被重复计数。
	var boundaries []int
	for pos := 0; pos+4 < len(encoded); pos++ {
		prefix := 0
		if pos+5 <= len(encoded) && bytes.Equal(encoded[pos:pos+4], []byte{0, 0, 0, 1}) {
			prefix = 4
		} else if bytes.Equal(encoded[pos:pos+3], []byte{0, 0, 1}) {
			prefix = 3
		}
		if prefix > 0 && encoded[pos+prefix]&31 == 9 {
			boundaries = append(boundaries, pos)
			pos += prefix
		}
	}
	// 先验证 fixture 边界再测读取器，避免错误前提制造假成功。
	// 第一段必须从完整 AU 开始，不允许截掉参数或首帧前缀。
	// 失败诊断只记结构，不输出原始 H.264 字节。
	if len(boundaries) != 40 || boundaries[0] != 0 {
		t.Fatal("synthetic encoder did not emit expected AU boundaries")
	}
	boundaries = append(boundaries, len(encoded))
	var units []h264.AnnexB
	for n := 0; n+1 < len(boundaries); n++ {
		var unit h264.AnnexB
		if err = unit.Unmarshal(encoded[boundaries[n]:boundaries[n+1]]); err != nil {
			t.Fatal(err)
		}
		units = append(units, unit)
	}
	path := t.TempDir()
	options := testOptions()
	options.SegmentSeconds = 60
	engine := NewEngine(openTestStore(t, path, options), func() {})
	start := time.Now().UTC().Truncate(time.Millisecond)
	for n, unit := range units {
		data, e := unit.Marshal()
		if e != nil {
			t.Fatal(e)
		}
		key, _, e := media.InspectH264(data)
		if e != nil {
			t.Fatal(e)
		}
		flags := uint16(0)
		if key {
			flags = media.FlagKeyframe
		}
		if e = engine.Push(media.Frame{Kind: media.H264, Flags: flags, TimestampUS: 1000000 + uint64(n)*100000, DurationUS: 100000, Sequence: uint64(n + 1), ObservedAt: start.Add(time.Duration(n) * 100 * time.Millisecond), Payload: data}); e != nil {
			t.Fatal(e)
		}
	}
	if err = engine.Close(); err != nil {
		t.Fatal(err)
	}
	dir := newTestDirectory(t, path)
	var index Index
	if err = dir.Names(func(name string) error {
		if strings.HasSuffix(name, ".idx") {
			i, e := readIndex(dir, strings.TrimSuffix(name, ".idx"))
			index = i
			return e
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	_ = dir.Close()
	for _, mode := range []string{"continuous", "events"} {
		t.Run(mode, func(t *testing.T) {
			recordings, id := path, index.RecordingID // 全时对照组读取编码器最初生成的完整文件。
			if mode == "events" {
				recordings, id = splitEventFixture(t, path, index) // 事件组通过独立 Store 将四个 GOP 写入四个文件。
			}
			checkSyntheticPlayback(t, ffmpeg, recordings, id, start) // 两组都从同一请求时间和同一源画面验证。
		})
	}
}

// checkSyntheticPlayback 对两种存储方式应用相同的逐帧断言与独立解码器。
func checkSyntheticPlayback(t *testing.T, ffmpeg, path, id string, start time.Time) {
	t.Helper()
	// 输入使用索引的稳定业务身份，不能从物理文件顺序挑选最新片。
	// 恢复开始点与前一 GOP 同一逻辑范围，不跨缺口。
	// 目录由测试读取器独占，异常退出仍经 defer 关闭。
	// 该路径不绕过 Init 与每片段摘要校验。
	reader, err := openPlayback(context.Background(), newTestDirectory(t, path), id, start.Add(1500*time.Millisecond), time.Time{})
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	// 这里只累积固定四十帧测试的一小段合成码流。
	// 产品读取器仍只缓存一个 GOP，不能使用此测试缓冲策略。
	// 累积后的标准解码覆盖 SPS/PPS 补齐和 AVCC 转 Annex B。
	// 没有把媒体字节转成可见日志或写入正式配置。
	var recovered bytes.Buffer
	count := 0
	for {
		frame, e := reader.Next(context.Background())
		if errors.Is(e, io.EOF) {
			break
		}
		if e != nil {
			t.Fatal(e)
		}
		_, _ = recovered.Write(frame.Frame.Payload)
		count++
	}
	// 请求一点五秒向下定位一秒，应保留四秒文件中的后三秒。
	// 三十帧断言还会发现解封装错误丢弃了中间增量帧。
	// 恢复时刻与帧数一起约束，不以解码器容错补齐错误时间轴。
	if count != 30 || !reader.Info().Position.Equal(start.Add(time.Second)) {
		t.Fatalf("unexpected synthetic seek or frame count: %d", count)
	}
	decode := exec.Command(ffmpeg, "-v", "error", "-xerror", "-err_detect", "explode", "-f", "h264", "-i", "pipe:0", "-f", "null", "-")
	// 独立解码器接收的是回放输出，不能再次读取编码器原始数据。
	// 否则只证明合成输入有效，无法验证存储解封装与 SPS/PPS 恢复。
	// 所有数据留在测试进程内，默认不会创建可被误提交的录像文件。
	// 标准解码失败与未安装工具分别处理，不把两者混成跳过。
	decode.Stdin = &recovered
	// 独立解码器是与本地 MP4 解析不同的验证来源。
	// 严格错误模式使坏参考链无法仅凭正常退出蒙混过关。
	// 错误输出只包含解码诊断，不包含像素或音频样本。
	if result, e := decode.CombinedOutput(); e != nil {
		t.Fatalf("recovered synthetic video cannot decode: %v (%s)", e, result)
	}
}

// playbackIndexCounter 只统计真正打开的 idx，目录枚举本身不读索引内容。
type playbackIndexCounter struct {
	directory
	opened map[string]int
}

// Open 保留临时目录的其他行为，用实际打开次数验证冷开边界。
func (d *playbackIndexCounter) Open(name string, create bool) (*os.File, error) {
	if strings.HasSuffix(name, ".idx") {
		d.opened[name]++
	}
	return d.directory.Open(name, create)
}

// TestColdContinuousOnlyReadsTimeWindow 证明冷开无需解码远离请求时间的历史索引。
// 缺省 endAt 必须仍按完整全时录像结束时间回放。一次命中也不发布全卡目录。
func TestColdContinuousOnlyReadsTimeWindow(t *testing.T) {
	path, index, start := playbackFixture(t)
	old := fmt.Sprintf("rec-%020d-0000000000000001.idx", index.StartUTCUS-MaxIndexDurationUS-10_000)
	if err := os.WriteFile(filepath.Join(path, old), []byte("corrupt unrelated index"), 0600); err != nil {
		t.Fatal(err)
	}
	dir := &playbackIndexCounter{directory: newTestDirectory(t, path), opened: make(map[string]int)}
	catalog := new(Catalog)
	reader, err := catalog.openPlayback(context.Background(), dir, index.RecordingID, start.Add(1200*time.Millisecond), time.Time{})
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	first, err := reader.Next(context.Background())
	if err != nil || !first.At.Equal(start.Add(time.Second)) || first.Frame.Kind != media.H264 ||
		!reader.Info().EndAt.Equal(time.UnixMilli(index.EndUTCUS/1000)) {
		t.Fatalf("unexpected first frame or end: at=%s kind=%d err=%v", first.At, first.Frame.Kind, err)
	}
	if dir.opened[old] != 0 || dir.opened[index.ID+".idx"] == 0 || catalog.paths != nil {
		t.Fatalf("cold open read unrelated indexes or installed a partial catalog: %v", dir.opened)
	}
}

// TestColdContinuousRejectsOverlappingDuplicate 核对同窗重号仍交给全量冲突检查。
// 两份正式索引指向同一业务 ID 时，冷开不能按枚举顺序任选媒体。
func TestColdContinuousRejectsOverlappingDuplicate(t *testing.T) {
	path, index, start := playbackFixture(t)
	index.ID = index.ID[:len(index.ID)-16] + "0000000000000001"
	raw, err := json.Marshal(index)
	if err != nil {
		t.Fatal(err)
	}
	if err = os.WriteFile(filepath.Join(path, index.ID+".idx"), raw, 0600); err != nil {
		t.Fatal(err)
	}
	r, err := openPlayback(context.Background(), newTestDirectory(t, path), index.RecordingID, start.Add(1200*time.Millisecond), time.Time{})
	if r != nil {
		r.Close()
	}
	if err == nil || PlaybackCode(err) != "MEDIA_CORRUPT" {
		t.Fatalf("overlapping duplicate: %v", err)
	}
}
