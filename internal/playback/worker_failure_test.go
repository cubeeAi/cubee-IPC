// 回放准备失败回归覆盖真实崩溃使用的类型化空指针。
// 不使用 recover 隐藏 panic，旧实现会在同步 work 调用中真实失败。
// 所有媒体和传输均为内存对象，不访问 TF 卡、平台或摄像头。
package playback

import (
	"context"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"io"
	"sync/atomic"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/recording"
)

// failureTransport 复用已有完整接口，只增加清理次数观察。
// Stop 即使在没有创建轨道时也必须幂等完成，不能阻断 done 通知。
// 计数使用原子值，后续全状态机测试可以同时运行控制与读取协程。
type failureTransport struct {
	*memoryTransport
	stops atomic.Int32
}

// Stop 记录读取工作者收口，不创建或访问真实 RTC 对象。
// 清理次数用于区分正常失败结果和资源尚未释放的提前返回。
func (t *failureTransport) Stop() error { t.stops.Add(1); return nil }

// firstFrameTimeout 已成功打开，但首帧在准备期限内始终未完成。
// 与 Open 失败不同，这个对象已移交工作者，必须恰好关闭一次。
// Info 复用内存读取器，Next 不生成虚假恢复帧来跳过超时分支。
type firstFrameTimeout struct{ memoryReader }

// Next 等待真实上下文截止，不用任意 sleep 猜测超时发生。
// 返回的错误身份保持 DeadlineExceeded，便于核对协议分类。
func (r *firstFrameTimeout) Next(ctx context.Context) (recording.PlaybackFrame, error) {
	<-ctx.Done()
	return recording.PlaybackFrame{}, ctx.Err()
}

// TestWorkerFailureOwnershipAndTimeout 验证失败打开不取得所有权。
// 第一项复现板卡路径：nil *recording.PlaybackReader 装入 Reader 接口。
// 第二项覆盖非超时错误，不能只修截止分支而保留相同崩溃入口。
// 第三项确认成功打开后的首帧超时仍释放真实句柄，不因修复遗漏清理。
// 同步调用生产 work，使 defer 中的 panic 直接成为回归失败。
// 每个案例使用独立控制器和结果队列，不依赖前一案例的资源状态。
func TestWorkerFailureOwnershipAndTimeout(t *testing.T) {
	removed := &recording.PlaybackError{Code: "RECORDING_NOT_FOUND"}
	for _, name := range []string{"typed-nil-timeout", "typed-nil-removed", "first-frame-timeout"} {
		t.Run(name, func(t *testing.T) {
			// closed 只统计成功工厂交出的对象；失败工厂没有资源可移交。
			// 使用真实读取器指针类型，避免一个普通 nil 接口掩盖 Go 装箱语义。
			var closed atomic.Int32
			factory := func(ctx context.Context, _ string, _, _ time.Time) (Reader, error) {
				var absent *recording.PlaybackReader
				if name == "typed-nil-removed" {
					return absent, removed
				}
				if name == "typed-nil-timeout" {
					<-ctx.Done()
					return absent, ctx.Err()
				}
				return &firstFrameTimeout{memoryReader: memoryReader{onClose: func() { closed.Add(1) }}}, nil
			}
			// 工作者的会话上下文仍有效，准备期限只约束这一次打开。
			// results 为固定单槽，done 必须在清理之后才发布。
			transport := &failureTransport{memoryTransport: &memoryTransport{}}
			// 会话通知使用独立存活上下文，准备超时不能吞掉清理完成事件。
			// 工厂的截止来自 operation，覆盖打开和首帧的统一预算。
			control := &Controller{ctx: context.Background(), options: Options{Open: factory, Transport: transport}, results: make(chan workerEvent, 1)}
			operation := &operation{kind: "playback.open", target: selection{id: "recording", play: true}, deadline: time.Now().Add(15 * time.Millisecond), done: make(chan struct{})}
			// 不启动控制器轮询定时器，证明截止分类不依赖它先发 PREPARE_TIMEOUT。
			// 旧 defer 的 nil Close 在此会直接 panic，不会被假传输拦截。
			control.work(context.Background(), operation)
			// 不能只观察错误 ACK；这里核对资源收口信号和最终工作事件。
			// 缺少 done 会让后续回放永远占用同一个执行器槽位。
			select {
			case <-operation.done:
			default:
				t.Fatal("worker did not close done")
			}
			var event workerEvent
			select {
			case event = <-control.results:
			default:
				t.Fatal("worker did not report failure")
			}
			wanted := "PREPARE_TIMEOUT"
			if name == "typed-nil-removed" {
				wanted = "RECORDING_NOT_FOUND"
			}
			if !event.done || event.ready || event.code != wanted || event.err == nil {
				t.Fatalf("wrong failure result: %+v", event)
			}
			// 截止先从文件层返回时也应是 PREPARE_TIMEOUT，不能依赖控制器定时器抢先。
			// 有效句柄已经移交后才要求 Close，其余案例不能清理类型化 nil。
			wantClose := int32(0)
			if name == "first-frame-timeout" {
				wantClose = 1
			}
			// Stop 次数只描述清理调用，失败打开阶段不应创建任何媒体轨道。
			// 有效对象的 Close 计数另行检查，避免两种资源责任互相替代。
			if closed.Load() != wantClose || transport.stops.Load() != 1 {
				t.Fatal("failure cleanup ownership mismatch")
			}
			if wanted == "PREPARE_TIMEOUT" && !errors.Is(event.err, context.DeadlineExceeded) {
				t.Fatal("deadline identity lost")
			}
		})
	}
}

// TestRepeatedFailedOpenKeepsPlaybackControllerAlive 验证多次失败后仍可正常播放。
// 每次失败都通过实际 Request、worker、结果处理和 ACK 编码路径。
// 交替模拟打开超时和已删除录像，都返回板端读取器的类型化空指针。
// 请求代次逐次递增，失败不能终止整个观看控制循环或丢掉清理完成事实。
// 最后一条合法打开和停止证明执行器可重新取得，不能只靠状态查询通过。
// 本测试不代替平台鉴权或真实网络复验，专门限制设备内失败隔离行为。
func TestRepeatedFailedOpenKeepsPlaybackControllerAlive(t *testing.T) {
	source := &sourceFactory{base: time.Now().UTC().Truncate(time.Second)}
	// 工厂只在失败路径返回类型化 nil，正常路径继续使用已有资源计数器。
	// 错误的半成品资源由工厂负责，不能转移到工作者统一清理中。
	factory := func(ctx context.Context, id string, at, end time.Time) (Reader, error) {
		var absent *recording.PlaybackReader
		if id == "timeout" {
			return absent, context.DeadlineExceeded
		}
		if id == "removed" {
			return absent, &recording.PlaybackError{Code: "RECORDING_NOT_FOUND"}
		}
		return source.open(ctx, id, at, end)
	}
	// 工厂不会访问真实分区，重复故障仅影响当前播放动作的业务结果。
	// harness 仍检查整个会话退出后目录计数为零和传输已关闭。
	h := newHarness(t, source, factory)
	// 十二个连续失败超过用户报告的几次切换，仍不允许创建无效媒体轨道。
	// 失败后的 expectedGeneration 使用真实已接单代次，而非固定重发零值。
	for n := uint64(0); n < 12; n++ {
		id, code := "timeout", "PREPARE_TIMEOUT"
		if n%2 != 0 {
			id, code = "removed", "RECORDING_NOT_FOUND"
		}
		request, _ := h.send("playback.open", h.openPayload(n, id, 0, true))
		h.ack(request, code)
	}
	// 真实成功分支应只打开一次、并发一份，不能残留前面失败的执行器。
	// 只有成功得到首帧的请求才允许回 COMPLETED。
	request, _ := h.send("playback.open", h.openPayload(12, "recording", time.Second, true))
	completed := h.ack(request, "COMPLETED")
	if completed.Payload.State.Phase != "playing" || source.opens.Load() != 1 || source.maximum.Load() != 1 {
		t.Fatal("failed opens poisoned later playback")
	}
	// 明确停止后再次核对活动数，防止仅控制循环存活但文件或轨道泄漏。
	// harness 的根清理仍会等待完整 Run 退出，不把发送取消信号当作已收口。
	request, _ = h.send("playback.stop", map[string]any{"expectedGeneration": 13})
	h.ack(request, "COMPLETED")
	if source.active.Load() != 0 {
		t.Fatal("reader remained active after stop")
	}
}

// roundedReader 用生产读取器的时间形态模拟一个完整 GOP 加下一枚 IDR。
// 前三十帧按 66666 微秒递进，下一组从真实采集时间重新锚定。
type roundedReader struct {
	memoryReader               // 沿用既有关闭回调和观看信息。
	gap          time.Duration // 跨 GOP 的正差值独立于单帧 DurationUS。
}

// Next 只合成测试元数据，传输替身计数，不产生硬件或网络流量。
func (r *roundedReader) Next(context.Context) (recording.PlaybackFrame, error) {
	n := r.n
	if n == 31 { // 第 31 帧是第二组 IDR，随后直接返回窗口尾部。
		return recording.PlaybackFrame{}, io.EOF
	}
	r.n++
	at := r.at.Add(time.Duration(n) * 66666 * time.Microsecond) // 组内样本来自容器的累计展示时长。
	flags := uint16(0)
	if n%30 == 0 { // 只有 GOP 首帧标出同步点。
		flags = media.FlagKeyframe
	}
	if n == 30 { // 分片的采集时间从新的 tfdt 重新起算。
		at = at.Add(r.gap)
	}
	return recording.PlaybackFrame{At: at, Range: r.info.Range, Frame: media.Frame{Kind: media.H264, Flags: flags, DurationUS: 66666}}, nil
}

// TestWorkerGapPrecision 执行实际播放工作者，观察发送帧数、最终原因和可靠缺口事件。
// 同一时钟下分别核对亚毫秒尾差、恰好一毫秒边界，覆盖 stop 和 skip 两个分支。
func TestWorkerGapPrecision(t *testing.T) {
	for _, tc := range []struct {
		name, policy string
		delta        time.Duration // 尾差在微秒尺度设置，避免毫秒截断掩盖问题。
		frames, gaps int           // 同时验收实际发出的帧和可靠事件。
		reason       string
	}{
		{"rounded-stop", "stop", 20 * time.Microsecond, 31, 0, "window_end"}, // 原代码在这一组会少交付第二个 IDR。
		{"rounded-skip", "skip", 20 * time.Microsecond, 31, 0, "window_end"}, // 默认跳过策略也不得误报不连续。
		{"gap-stop", "stop", time.Millisecond, 30, 0, "gap"},                 // 恰好一毫秒即为协议可表示的缺口。
		{"gap-skip", "skip", time.Millisecond, 31, 1, "window_end"},          // 保留真实跨越事件，同时继续交付第二组。
	} {
		t.Run(tc.name, func(t *testing.T) {
			t.Parallel() // 每个策略独占自己的运输和状态通道。
			start := time.Now().UTC()
			end := start.Add(31*66666*time.Microsecond + tc.delta) // 窗口终点包括最后一帧的实际展示时长。
			info := recording.PlaybackInfo{Position: start, EndAt: end, Range: recording.PlaybackRange{StartAt: start, EndAt: end}}
			reader := &roundedReader{memoryReader: memoryReader{at: start, info: info, onClose: func() {}}, gap: tc.delta}
			tr := &memoryTransport{}
			tr.Invalidate(1) // 与本次操作的代次配对，排除过期代次丢弃的影响。
			open := func(context.Context, string, time.Time, time.Time) (Reader, error) { return reader, nil }
			c := &Controller{
				ctx: t.Context(), options: Options{Open: open, Transport: tr},
				results: make(chan workerEvent, 64), // 容纳每个样本的位置通知以及最终状态。
			}
			op := &operation{
				kind: "playback.open", gen: 1, target: selection{play: true, gap: tc.policy},
				deadline: time.Now().Add(5 * time.Second), done: make(chan struct{}),
			}
			c.work(t.Context(), op) // 执行真实等待与发送循环，测试覆盖读者之上的缺口判断。
			close(c.results)        // 同步工作者已返回，最后的完成事件已入队。
			gaps, reason := 0, ""
			for event := range c.results {
				if event.gap {
					gaps++
				}
				if event.done { // 最终原因也必须区分正常窗口结束与缺口停止。
					if event.err != nil {
						t.Fatal(event.err)
					}
					reason = event.reason
				}
			}
			_, frames := tr.counts() // 计数来自传输替身已接受的样本，包含首枚 IDR。
			if frames != tc.frames || gaps != tc.gaps || reason != tc.reason {
				t.Fatalf("frames=%d gaps=%d reason=%s", frames, gaps, reason)
			}
		})
	}
}

// TestRequestTimeLimits 固定接单时钟，对照超前、已过期、过长和越过授权四种独立原因。
func TestRequestTimeLimits(t *testing.T) {
	for _, tc := range []struct {
		ts, end, session float64 // 最后一个参数是服务端授权上限，独立于请求自身的 TTL。
		want             string
	}{
		{100, 110, 300, ""}, {99.5, 109.5, 300, ""}, {100.25, 110.25, 300, "ahead_of_device"},
		{90, 100, 300, "already_expired"}, {100, 110.001, 300, "ttl_over_limit"}, {100, 109, 108, "beyond_session"},
		{100, 100, 300, "invalid_interval"}, // 两个端点相等时没有合法接单区间。
	} {
		if got := requestTimeError(request{TS: tc.ts, Expires: tc.end}, 100, tc.session); got != tc.want {
			t.Errorf("interval %+v: %s", tc, got)
		}
	}
}
