// 覆盖回归区分本地 GOP 寻址和平台可播区间，不能把二者逐条等同。
// 所有输入由测试生成，文件只存在临时目录，不使用用户画面或板端设备。
package recording

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// reportCoverageFixture 仅构造报告所需元数据，不冒充可解码媒体。
// 每个两秒 GOP 的样本时长少二十微秒，复现实板十五帧取整。
// extraGap 只在中间边界追加，用于区分量化尾差与真实缺口。
// phase 改变 UTC 微秒尾数，同一录像不能因碰巧跨毫秒边界而分裂。
// 元数据只服务报告测试，因此不填与容器读取无关的字节摘要。
// 真正的文件边界验证由下方 Engine 构造的用例承担。
// 起点固定在可支持的 UTC 范围内，不使用文件修改时间推算。
// 每个片段仍从自己的 IDR 时间开始，不提前移动下一段媒体。
// 终点少二十微秒来自样本时长求和，不能按理想两秒长度补写。
// 插入的额外缺口同时平移后面所有片段，保持单调时间。
// 片段总起止来自末片真实边界，不按输入片段数直接生成外层 endAt。
// 函数不生成冻结报告，调用者可分别验证新旧两种编码算法。
// 数组长度保留全部 GOP，合并操作只能作用于报告范围。
func reportCoverageFixture(parts int, extraGap, phase int64) Index {
	index := Index{RecordingID: "rec-22222222222222222222222222222222", StartUTCUS: 1794942418265000 + phase, Complete: true}
	for n := 0; n < parts; n++ {
		shift := int64(0)
		if n >= parts/2 {
			shift = extraGap
		}
		first := int64(n)*2000000 + shift
		index.Fragments = append(index.Fragments, Fragment{StartUS: uint64(first), EndUS: uint64(first + 1999980)})
	}
	index.EndUTCUS = index.StartUTCUS + int64(index.Fragments[len(index.Fragments)-1].EndUS)
	return index
}

// TestContinuousReportsMergeGOPRounding 验证一分钟和十分钟各只报一个覆盖。
// 三种微秒尾数包含跨毫秒边界的情况，不能依赖实际卡当前的 UTC 相位。
// GOP 数仍分别为三十和三百，合并不能删改寻址元数据。
// 断言完整窗口与一个分包，防止仅隐藏部分 ranges 或漏掉尾部。
// 一分钟和十分钟共用真实观察到的边界差，区别仅在 GOP 数量。
// 三百个 GOP 在旧算法下需要十个报告包，这里要求合并后仍只有一个。
// 先合并再分包是关键，不能对分包后的结果各自局部拼接。
// 跨 UTC 毫秒边界的尾差也必须合并，避免只修复某一相位。
// 每个子测试都重新构造元数据，不复用上一次修改后的切片。
// JSON 通过正式事件结构解码，完整外层分包字段也参与检查。
// 唯一范围必须同时保留真实起点和尾点，不能只取第一组 GOP。
// 报告构造不具备修改索引的权限，最后检查输入分片数量。
// 这些断言不涉及平台状态，不能据此宣称历史服务器记录已被更新。
// 旧消息保留行为由独立兼容测试覆盖，不能用本测试默认重发。
func TestContinuousReportsMergeGOPRounding(t *testing.T) {
	for _, parts := range []int{30, 300} {
		for _, phase := range []int64{0, 105, 999} {
			t.Run(fmt.Sprintf("gops-%d-phase-%d", parts, phase), func(t *testing.T) {
				index := reportCoverageFixture(parts, 0, phase)
				packets, err := buildReports(index, time.Now().UnixMilli())
				if err != nil || len(packets) != 1 {
					t.Fatalf("expected one report: %v, packets=%d", err, len(packets))
				}
				var event indexEvent
				if err = json.Unmarshal(packets[0], &event); err != nil {
					t.Fatal(err)
				}
				ranges := event.Params.Media[0].Ranges
				// 公共总起止与唯一来源区间一致，分包序号保持零起点。
				if len(ranges) != 1 || event.Params.Part != 0 || event.Params.Count != 1 ||
					ranges[0].Start != utcMillis(index.StartUTCUS) || ranges[0].End != utcMillis(index.EndUTCUS) {
					t.Fatalf("continuous video fragmented into %d ranges", len(ranges))
				}
				if len(index.Fragments) != parts {
					t.Fatal("report generation changed local GOP index")
				}
			})
		}
	}
}

// TestCoverageKeepsMillisecondGaps 验证阈值严格小于一毫秒。
// 原有二十微秒加额外九百七十九微秒仍不拆区间。
// 再多一微秒便达到正式协议精度，必须保留独立覆盖。
// 大缺口同样保留，不能为了把十分钟压成一条而吞掉中断。
// 阈值案例把实板尾差计入总缺口，不能只看额外插入的时长。
// 九百七十九微秒加二十微秒为九百九十九，仍低于协议精度。
// 九百八十微秒加二十微秒恰好一毫秒，边界必须单独验证。
// 大缺口的期望相同，排除只在接近阈值时才保留空白的实现。
// 缺口只出现于中间边界，因此期望为两段而不是全部 GOP 数。
// 其余相邻 GOP 的取整尾差仍应正常合并。
// 范围使用规范 UTC 文本，固定格式下可以直接核对先后顺序。
// 真正拆开的两段必须不相接，不能只返回两份重叠范围。
// 单个报告包仍容纳这两段，分包机制不应成为结果差异来源。
func TestCoverageKeepsMillisecondGaps(t *testing.T) {
	for _, tc := range []struct {
		name  string
		extra int64
		want  int
	}{
		{"rounding", 0, 1}, {"below-millisecond", 979, 1}, {"one-millisecond", 980, 2}, {"one-second", 1000000, 2},
	} {
		t.Run(tc.name, func(t *testing.T) {
			index := reportCoverageFixture(30, tc.extra, 105)
			packets, err := buildReports(index, time.Now().UnixMilli())
			if err != nil || len(packets) != 1 {
				t.Fatal("unexpected report failure", err)
			}
			var event indexEvent
			if err = json.Unmarshal(packets[0], &event); err != nil {
				t.Fatal(err)
			}
			ranges := event.Params.Media[0].Ranges
			if len(ranges) != tc.want {
				t.Fatalf("got %d ranges, want %d", len(ranges), tc.want)
			}
			// 真实缺口必须仍表现为前段结束早于后段开始。
			if tc.want == 2 && ranges[0].End >= ranges[1].Start {
				t.Fatal("real coverage gap was filled")
			}
		})
	}
}

// roundedVideoFixture 用正式 Engine 写入十五帧率的微秒时间戳。
// 编码样本复用既有人工 AU，测试只验证封装与读取，不声称图像解码。
// 时间戳按整数除法分配，样本时长使用实板的六万六千六百六十六微秒。
// 序号连续，二十微秒 GOP 尾差不能误触发输入丢帧分支。
// extraGap 仅插在第二 GOP 前，后续 PTS 同步平移。
// 每次 IDR 相隔三十帧，与真实两秒恢复点一致。
// 正常 Close 提交完成快照，读取端必须再经过正式索引校验。
// 返回索引按起点排序，测试不依赖文件系统枚举顺序。
// 仅这组构造器创建媒体文件，路径来自测试框架分配的临时目录。
// 存储预算沿用现有测试配置，无法访问产品配置中的块设备。
// 片长参数在 OpenStore 前接受生产 Options.Validate 校验。
// 输入包含实际 SPS/PPS 形式的 IDR 与依赖帧，不能把每个 NAL 当帧。
// 时间戳采用乘法后除法，六万六千六百六十六和六万六千六百六十七交替。
// 样本名义时长保持截断值，重现容器尾点比采集 PTS 少二十微秒。
// 序号按一递增，使真正的缺帧检测与本用例的精度问题分开。
// 观察时间由同一个 PTS 增量构造，不把快速推送当作 UTC 漂移。
// 后续人工观察时间可以在未来，避免为长片测试等待十五分钟。
// 这只是测试时间映射，不是设备可接受任意平台时间的配置入口。
// 正常关闭后再打开目录读取，确保断言使用正式落盘索引。
// 读取仍校验报告冻结格式，算法变化不能掩盖索引不可恢复。
// 目录只借给当前枚举，所有打开的文件由 readIndex 自行关闭。
// 枚举结果为空直接失败，不能把没有数据的测试记为通过。
func roundedVideoFixture(t *testing.T, frames, seconds int, extraGap uint64) (string, []Index, time.Time) {
	t.Helper()
	path := t.TempDir()
	options := testOptions()
	options.SegmentSeconds = seconds
	store := openTestStore(t, path, options)
	engine := NewEngine(store, func() {})
	start := time.Now().UTC().Truncate(time.Millisecond).Add(105 * time.Microsecond)
	for n := 0; n < frames; n++ {
		pts := uint64(1000000) + uint64(n)*1000000/15
		if n >= 30 {
			pts += extraGap
		}
		frame := engineFrame(start, pts, uint64(n+1), n%30 == 0)
		frame.DurationUS = 1000000 / 15
		if err := engine.Push(frame); err != nil {
			t.Fatal(err)
		}
	}
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}
	dir := newTestDirectory(t, path)
	defer dir.Close()
	var indexes []Index
	if err := dir.Names(func(name string) error {
		if !strings.HasSuffix(name, ".idx") {
			return nil
		}
		index, err := readIndex(dir, strings.TrimSuffix(name, ".idx"))
		if err == nil {
			indexes = append(indexes, index)
		}
		return err
	}); err != nil {
		t.Fatal(err)
	}
	sort.Slice(indexes, func(i, j int) bool { return indexes[i].StartUTCUS < indexes[j].StartUTCUS })
	if len(indexes) == 0 {
		t.Fatal("fixture produced no completed indexes")
	}
	return path, indexes, start
}

// TestPlaybackCoverageMatchesReports 验证真实解封装的范围与上报一致。
// 两种输入分别要求一个连续范围与一个真实缺口，不只检查辅助函数。
// 全片遍历确保第二、第三 GOP 也使用相同的范围归并规则。
// 连续输入不能让 gapPolicy 在每次 IDR 时误认为发生录像中断。
// 真实一毫秒缺口则必须在第二个范围显现，保留后续跳过或停止语义。
// 读取器通过本地业务 recordingId 查找，测试不传入媒体文件名绕过寻址。
// 请求起点来自已经提交的首个 IDR，避免人为缺口影响初始选片。
// 最终 EOF 必须来自实际读穿文件，不能用错误当成正常结束。
// 每个返回帧都计数，遗漏或重复 GOP 都会影响总数。
// 范围起点作为分组身份，读取器跨真实缺口时必须发生变化。
// 连续用例要求九十帧属于同一组，等同于跨两次 IDR 后仍可连续观看。
// 缺口用例仍要求九十帧，合并修正不能通过丢弃后半段掩盖问题。
// 上报结果与读取结果各自解码检查，客户端不能收到互相矛盾的事实。
// 读取器由子测试独占，关闭不会停止写入器或占用硬件通道。
// 这些人工 AU 只支持协议结构检查，严格图像解码另有标准合成测试。
func TestPlaybackCoverageMatchesReports(t *testing.T) {
	for _, tc := range []struct {
		name  string
		extra uint64
		want  int
	}{
		{"continuous", 0, 1}, {"real-gap", 980, 2},
	} {
		t.Run(tc.name, func(t *testing.T) {
			path, indexes, start := roundedVideoFixture(t, 90, 60, tc.extra)
			index := indexes[0]
			reader, err := openPlayback(context.Background(), newTestDirectory(t, path), index.RecordingID, start, time.Time{})
			if err != nil {
				t.Fatal(err)
			}
			defer reader.Close()
			seen := map[string]bool{}
			count := 0
			for {
				frame, nextErr := reader.Next(context.Background())
				if nextErr == io.EOF {
					break
				}
				if nextErr != nil {
					t.Fatal(nextErr)
				}
				seen[frame.Range.StartAt.Format(time.RFC3339Nano)] = true
				count++
			}
			// 每个完整 AU 都应保留，合并范围不是删除媒体帧或重写时长。
			if count != 90 || len(seen) != tc.want {
				t.Fatalf("frames=%d ranges=%d", count, len(seen))
			}
			var event indexEvent
			if err = json.Unmarshal(index.Reports[0], &event); err != nil {
				t.Fatal(err)
			}
			if len(event.Params.Media[0].Ranges) != tc.want {
				t.Fatal("report and playback coverage differ")
			}
		})
	}
}

// TestLegacyFrozenCoverageRemainsReadable 验证旧报告不因算法升级变成损坏。
// 先通过生产 Engine 创建真实文件，再替换为旧算法冻结的索引格式。
// 两种报告使用同一业务身份，不能用新内容重发旧 messageId。
// 读取后逐字比较索引，确保兼容验证没有悄悄写回磁盘。
// 媒体读取仍校验初始化和 GOP 摘要，不能用兼容旧包绕过容器检查。
// 旧格式由曾经使用的精确微秒合并算法生成，内容必须区别于新格式。
// 同一逻辑录像保持相同外部身份，兼容不能通过另造 ID 实现。
// 替换操作仅用于构造测试历史，产品恢复路径没有这种写权限。
// 人工历史索引继续引用原有媒体文件与原始摘要。
// Open 后读取首帧，排除仅解析 JSON 成功但实际不可播放的情况。
// Close 返回之后再读取索引字节，确认没有延迟的兼容回写。
// 旧报告的分包数量也参与重建校验，不能只匹配第一包。
// 变造测试复制原始缓冲，防止改动被测对象同时污染比较基准。
// 将旧包模式改成另一枚举必须失败，避免兼容变成忽略全部字段。
// 生产发件箱仍沿用原始冻结消息，平台幂等身份不因本次修复改变。
func TestLegacyFrozenCoverageRemainsReadable(t *testing.T) {
	path, indexes, start := roundedVideoFixture(t, 15*70, 600, 0)
	index := indexes[0]
	legacy, err := buildReportsWithPrecision(index, index.ReportedAt, false)
	if err != nil {
		t.Fatal(err)
	}
	if len(legacy) != 2 || len(index.Reports) != 1 || bytes.Equal(legacy[0], index.Reports[0]) {
		t.Fatal("legacy fixture did not reproduce split coverage")
	}
	index.Reports = legacy
	before, err := json.Marshal(index)
	if err != nil {
		t.Fatal(err)
	}
	indexPath := filepath.Join(path, index.ID+".idx")
	if err = os.WriteFile(indexPath, before, 0600); err != nil {
		t.Fatal(err)
	}
	reader, err := openPlayback(context.Background(), newTestDirectory(t, path), index.RecordingID, start, time.Time{})
	if err != nil {
		t.Fatal("old frozen index rejected", err)
	}
	if _, err = reader.Next(context.Background()); err != nil {
		t.Fatal(err)
	}
	if err = reader.Close(); err != nil {
		t.Fatal(err)
	}
	after, err := os.ReadFile(indexPath)
	if err != nil || !bytes.Equal(before, after) {
		t.Fatal("compatibility read rewrote frozen index")
	}
	// 兼容仅接受可重建的两种格式，修改旧包内容仍须明确拒绝。
	index.Reports[0] = bytes.Replace(append([]byte(nil), legacy[0]...), []byte("continuous"), []byte("events"), 1)
	if validateReports(index) == nil {
		t.Fatal("tampered legacy report accepted")
	}
}

// TestLongRecordingRotationAndLateSeek 验证默认十分钟和最大十五分钟。
// 快速生成目标时长加两秒的人工输入，不等待对应墙钟时间。
// 两秒 IDR 分别产生三百和四百五十条寻址记录，都在五百一十二条预算内。
// 第六百秒或第九百秒的新 IDR 必须开启下一文件。
// 旧两分钟索引上限不能让较长片段完成时失败。
// 每个完成长片仍只上报一个连续可播范围。
// 末分钟定位分别经过本地 CLI 查找和远程回放读取。
// 测试只生成很小的人工样本，不代表真实码率或磁盘吞吐验收。
// 文件字节保护与容量水位仍独立生效，目标片长不是硬性保留时长。
// 每个子测试独占临时目录，不会共享缓存或历史录像身份。
// 使用正式 Validate 读回索引，不能仅检查内存中的轮转计数。
// 观察时刻与 PTS 保持线性映射，测试不会触发人为的时钟跳变。
// 即使目标已增大，单次读取仍只需要目标所在的一组 GOP。
// 从较晚时间打开必须返回不晚于目标的真实 IDR，而非虚构目标帧。
// 两种目标都断言物理文件数，防止分片数量上限提前截短文件。
// 首片完成后第二片仍可提交，验证轮转状态没有停留在关闭状态。
func TestLongRecordingRotationAndLateSeek(t *testing.T) {
	for _, seconds := range []int{600, 900} {
		t.Run(fmt.Sprintf("seconds-%d", seconds), func(t *testing.T) {
			path, indexes, start := roundedVideoFixture(t, 15*(seconds+2), seconds, 0)
			if len(indexes) != 2 {
				t.Fatalf("long target produced %d files", len(indexes))
			}
			first := indexes[0]
			if len(first.Fragments) != seconds/2 || indexes[1].StartUTCUS-first.StartUTCUS != int64(seconds)*1000000 {
				t.Fatal("long target rotated before the expected IDR")
			}
			var event indexEvent
			if err := json.Unmarshal(first.Reports[0], &event); err != nil {
				t.Fatal(err)
			}
			if len(event.Params.Media[0].Ranges) != 1 {
				t.Fatal("long clip exposed per-GOP ranges")
			}
			// 两个索引入口分别验证，避免只检查六百或九百能通过参数校验。
			target := start.Add(time.Duration(seconds-30)*time.Second + 500*time.Millisecond)
			dir := newTestDirectory(t, path)
			location, err := locate(context.Background(), dir, target.UnixMicro())
			if closed := dir.Close(); err != nil || closed != nil || location.ID != first.ID {
				t.Fatal("late seek failed", err, closed)
			}
			reader, err := openPlayback(context.Background(), newTestDirectory(t, path), first.RecordingID, target, time.Time{})
			if err != nil {
				t.Fatal(err)
			}
			defer reader.Close()
			frame, err := reader.Next(context.Background())
			if err != nil || frame.Frame.Kind != media.H264 || frame.Frame.Flags&media.FlagKeyframe == 0 || frame.At.After(target) {
				t.Fatal("late playback did not return a recovery IDR", err)
			}
		})
	}
}
