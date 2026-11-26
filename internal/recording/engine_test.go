// 本文件用人工 Annex B AU 验证采集时间映射、参考链恢复和回看索引。
// 所有载荷为容器测试输入，不作为真实视频画质或事件检测结论。
// 参考链测试同时检查 UTC 覆盖和实际文件分片，避免单看状态位。
// 正常文件切分不会制造事件或改变全时模式选择。
// 回放定位命中必须返回真实 IDR 范围，不允许落入缺口时找最近文件冒充成功。
// 分页测试跨越多页，游标变化和 ID 去重共同约束完整性。
// 取消错误与合法空结果要明确区分，命令行才能返回正确退出状态。
// 故障输入只在本地临时目录中运行，不会开启传感器、音频或网络服务。
// 协议的事件枚举为复数 events，拒绝拼写错误和组合枚举。
// 主机时间只用于选取合法 UTC 起点，受控 PTS 间隔决定每个样本范围。
// 大幅 UTC 跳变单独建文件，但不改写之前已经提交的历史时间。
// 帧元数据的 Sequence 与 ObservedAt 不参与 C 线协议序列化。
// 真实解码兼容性必须由实际 Baseline 码流确认，不能从人工 IDR 推断。
// 测试关闭路径会提交有效最后 GOP，空或陈旧输入则不应产生覆盖。
package recording

import (
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// engineFrame 将固定参数集和人工切片组织为完整 AU。
// ObservedAt 对应 PTS 的相对时间，排除磁盘耗时对时间轴的影响。
func engineFrame(now time.Time, pts, sequence uint64, key bool) media.Frame {
	// 人工非 IDR 使用最小片段结构，供 InspectH264 校验类型。
	// 关键帧的参数集来自固定许可样例，仅用于建立有效 avcC。
	// 帧长度不模拟真实码率，也不能据此估算板端占用。
	payload := []byte{0, 0, 0, 1, 0x41, 0x80}
	if key {
		payload = []byte{0, 0, 0, 1, 0x67, 0x42, 0xc0, 0x28, 0xd9, 0, 0x78, 2, 0x27, 0xe5, 0x84, 0, 0, 3, 0, 4, 0, 0, 3, 0, 0xf0, 0x3c, 0x60, 0xc9, 0x20, 0, 0, 0, 1, 0x68, 0xce, 0x3c, 0x80, 0, 0, 0, 1, 0x65, 0x88, 0x84}
	}
	flags := uint16(0)
	if key {
		flags = media.FlagKeyframe
	}
	// Sequence 是 Go 分发元数据，用来精确模拟队列丢帧。
	// ObservedAt 根据 PTS 推进，避免快速执行测试被误判为真实 UTC 跳变。
	// 整个构造不经过硬件或网络，不扩大生产帧协议。
	return media.Frame{Kind: media.H264, Flags: flags, TimestampUS: pts, DurationUS: 100000, Sequence: sequence, ObservedAt: now.Add(time.Duration(pts-1000000) * time.Microsecond), Payload: payload}
}

// TestEngineIndexesGapsAndClockChanges 验证丢帧和 NTP 跳变产生独立区间。
// 每个新文件从实际 IDR 恢复，旧文件索引不能吞掉真实空白。
// 定位读取已经生成的分片偏移，不需要遍历媒体文件。
func TestEngineIndexesGapsAndClockChanges(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	// 延长分段目标，确保三个文件分别由输入异常触发而非正常轮转。
	// 请求关键帧计数用于检查错误后确实进入独立恢复状态。
	options.SegmentSeconds = 60
	store := openTestStore(t, path, options)
	requested := 0
	engine := NewEngine(store, func() { requested++ })
	now := time.Now()
	// 先建立连续两个 GOP，再用时间和序号同时跳跃模拟实际丢帧。
	// 丢失区间不能通过填充时长变成已录像覆盖。
	// 跳跃后的 IDR 提供新的合法恢复点，不借用丢失参考链。
	frames := []media.Frame{
		engineFrame(now, 1000000, 1, true),
		engineFrame(now, 1100000, 2, false),
		engineFrame(now, 1200000, 3, true),
		engineFrame(now, 2000000, 9, true),
	}
	for _, frame := range frames {
		if err := engine.Push(frame); err != nil {
			t.Fatal(err)
		}
	}
	// 单调 PTS 继续增加而接收 UTC 突增十秒，模拟 NTP 显著校时。
	// 非关键帧到来只能结束旧文件，下一 IDR 才能重建 UTC 锚点。
	// 该变化必须反映为新的独立时间范围。
	shifted := engineFrame(now, 2100000, 10, false)
	shifted.ObservedAt = shifted.ObservedAt.Add(10 * time.Second)
	if err := engine.Push(shifted); err != nil {
		t.Fatal(err)
	}
	resumed := engineFrame(now, 2200000, 11, true)
	resumed.ObservedAt = resumed.ObservedAt.Add(10 * time.Second)
	if err := engine.Push(resumed); err != nil {
		t.Fatal(err)
	}
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}
	// 关闭会提交最后 GOP，随后从真实文件目录查询，不直接检查 Engine 内存。
	// 三条结果分别对应连续输入、丢帧后恢复和校时后恢复。
	dir := newTestDirectory(t, path)
	defer dir.Close()
	page, err := query(context.Background(), dir, now.UnixMicro()-1, now.Add(time.Minute).UnixMicro(), 128, "")
	if err != nil || len(page.Clips) != 3 || requested < 2 {
		t.Fatal(page, requested, err)
	}
	// 定位应指向第一个完整 IDR 分片，不能按目标帧序号估算字节偏移。
	// 空白时间必须返回失败，以免未来时间轴错误显示为连续录像。
	location, err := locate(context.Background(), dir, now.UnixMicro()+150000)
	if err != nil || location.ID != page.Clips[0].ID || location.Fragment.StartUS != 0 {
		t.Fatal(location, err)
	}
	if _, err = locate(context.Background(), dir, now.UnixMicro()+600000); err == nil {
		t.Fatal("gap became recorded coverage")
	}
	// 校时后起点必须反映十秒变化，不能沿旧锚点继续生成看似连续的 UTC。
	// 这同时检查墙上时间变化不会逆向改写已提交第一段。
	if page.Clips[2].StartUTCUS-now.UnixMicro() < 10000000 {
		t.Fatal("clock change not reflected")
	}
	// 每条实际文件重新解析初始化和分片，验证状态分割没有生成坏容器。
	// 摘要一致只验证容器字节完整，不能替代真实编码画面的解码验收。
	for _, clip := range page.Clips {
		index, err := readIndex(dir, clip.ID)
		if err != nil {
			t.Fatal(err)
		}
		file, err := openIndexedMedia(dir, index)
		if err != nil {
			t.Fatal(err)
		}
		if err = verifyCommitted(file, index); err != nil {
			file.Close()
			t.Fatal(err)
		}
		file.Close()
	}
}

// TestQueryPaginationAndCancellation 保证目录顺序不影响按时间分页。
// 下一页游标稳定，取消查询明确返回，不能当作空录像成功。
// 定位在现有时间范围外时必须报告缺口。
func TestQueryPaginationAndCancellation(t *testing.T) {
	path := t.TempDir()
	options := testOptions()
	store := openTestStore(t, path, options)
	begin := time.Now().UnixMicro()
	init := testInit(t)
	// 写五段不同起点，用两条每页制造多页结果，最后一页必然不足整页。
	// 这样能覆盖游标推进、下一页标记和最终停止三个边界。
	for n := 0; n < 5; n++ {
		if err := store.WriteGOP(init, uint64(n+1)*1000000, begin+int64(n)*1000000, testSamples(128)); err != nil {
			t.Fatal(err)
		}
	}
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	dir := newTestDirectory(t, path)
	defer dir.Close()
	// 用跨页集合检测重复 ID，不能只靠累计条数判断完整性。
	// 稳定游标要与目录自然顺序无关，且每一页都沿用相同 UTC 范围。
	seen := map[string]bool{}
	cursor := ""
	// 每次查询重新扫描目录，模拟真实独立 CLI/客户端请求。
	// 下一页标记仅在还有结果时出现，不能让调用方陷入空页死循环。
	for {
		page, err := query(context.Background(), dir, begin, begin+6000000, 2, cursor)
		if err != nil {
			t.Fatal(err)
		}
		if len(page.Clips) > 2 {
			t.Fatal("page exceeded requested limit")
		}
		// 同一个 ID 再出现说明严格大于游标或排序边界有误。
		// 单页上限检查防止为了找下一页而返回额外候选。
		for _, clip := range page.Clips {
			if seen[clip.ID] {
				t.Fatal("duplicate page result")
			}
			seen[clip.ID] = true
		}
		if page.NextCursor == "" {
			break
		}
		// 游标严格递增是有限终止的必要条件，不依赖测试设置迭代次数上限。
		// 错误实现不能一直返回相同页面但仍把测试条数凑够。
		if page.NextCursor <= cursor {
			t.Fatal("cursor did not advance")
		}
		cursor = page.NextCursor
	}
	// 最终恰好五个不同 ID 才能证明没有漏页或重复页。
	// 每页大小合规本身不足以说明整体查询完整。
	if len(seen) != 5 {
		t.Fatal("pagination lost recordings", len(seen))
	}
	// 已取消上下文在扫描前立即报错，不能返回看似正常的空列表。
	// 无录像时刻的定位另外失败，区分取消、缺口和成功覆盖。
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	if _, err := query(ctx, dir, begin, begin+6000000, 2, ""); err == nil {
		t.Fatal("canceled query succeeded")
	}
	// 目标在末段之后但仍位于查询合法 UTC 范围内，应得到明确无覆盖。
	// 不能以最近文件名或目录末项替代真实时间命中。
	if _, err := locate(context.Background(), dir, begin+5500000); err == nil {
		t.Fatal("seek outside footage succeeded")
	}
}

// TestIndexRejectsUnsafeOffsets 在任何媒体分配前拒绝越界和不相符边界。
// 破坏的是索引副本，不修改正常文件以造成级联故障。
func TestIndexRejectsUnsafeOffsets(t *testing.T) {
	path := t.TempDir()
	store := openTestStore(t, path, testOptions())
	if err := store.WriteGOP(testInit(t), 1000000, time.Now().UnixMicro(), testSamples(128)); err != nil {
		t.Fatal(err)
	}
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	// 读取正常生成的快照作为基线，避免人工构造漏掉其他必要字段。
	// 只改变单个片段偏移，使测试错误原因可归属于范围验证。
	dir := newTestDirectory(t, path)
	defer dir.Close()
	index, err := readIndex(dir, store.index.ID)
	if err != nil {
		t.Fatal(err)
	}
	// 最大无符号值可能在转换到 ReadAt 的 int64 后变成负数。
	// 校验必须在分配或读取媒体之前拒绝它，不能依赖系统调用最后报错。
	// JSON 序列化仍可能成功，因此仅“可解析”不能代表安全索引。
	// 把合法副本的偏移改成 uint64 最大值，验证在任何 ReadAt 或分配之前拒绝。
	// 正常文件保持原样，故障不会污染其他用例或造成真实媒体丢失。
	// 边界检查不能依赖主机 int 位宽，ARMv7 同样必须安全失败。
	index.Fragments[0].Offset = ^uint64(0)
	if err = index.Validate(index.ID); err == nil {
		t.Fatal("accepted unsafe fragment offset")
	}
	// 超限值仍是合法 JSON 数字，序列化成功不能作为索引验证依据。
	// 独立调用 Validate 保证错误来自协议约束，而不是 JSON 解析器偶然失败。
	data, _ := json.Marshal(index)
	if err = os.WriteFile(filepath.Join(path, index.ID+".idx"), data, 0600); err != nil {
		t.Fatal(err)
	}
	if _, err = query(context.Background(), dir, MinUTCUS, MaxUTCUS, 128, ""); err == nil {
		t.Fatal("query hid corrupt index")
	}
}

// TestModesAreExclusiveAndStaleInputWaitsForKey 核对不合法的枚举拼写。
// 已超时的排队帧不能变成当前录像，也不能无限保留到磁盘恢复。
// 关闭录像与模式选择是独立概念，不接受同时启用两个模式。
func TestModesAreExclusiveAndStaleInputWaitsForKey(t *testing.T) {
	// 协议只接受复数 events，单数 event 不是有效的设置。
	// 组合字符串和空模式也不能静默回退为 continuous。
	// 实际窗口写入由事件引擎测试覆盖。
	for _, mode := range []string{"event", "continuous,event", "both", ""} {
		options := testOptions()
		options.Mode = mode
		if err := options.Validate(); err == nil {
			t.Fatal("accepted unsupported or combined recording mode")
		}
	}
	path := t.TempDir()
	store := openTestStore(t, path, testOptions())
	requests := 0
	engine := NewEngine(store, func() { requests++ })
	// 接收打点超过采集队列的消费时限。
	// 即使内容是合法 IDR，也不能把陈旧队列当作此刻实时采集。
	frame := engineFrame(time.Now().Add(-media.RecorderMaxQueueAge-time.Second), 1000000, 1, true)
	if err := engine.Push(frame); err != nil {
		t.Fatal(err)
	}
	// 拒绝后必须清空本地 GOP 并请求下一恢复点，不能持续等待旧参考链。
	// 没有任何有效样本时关闭不应生成可回看片段。
	if requests != 1 || !engine.waiting || len(engine.samples) != 0 {
		t.Fatal("stale frame retained")
	}
	// 陈旧输入没有建立有效样本，正常收口应只释放资源而不制造可播放事实。
	// 后续新 IDR 的接入由普通恢复状态机处理，不能复用该旧载荷。
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}
}
