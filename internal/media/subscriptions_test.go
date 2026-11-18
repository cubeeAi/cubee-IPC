// 共享采集的主机回归使用显式测试子进程和人工协议帧。
// 测试只证明引用、并发和队列策略，不代表海思硬件或真实录像通过。
// Recorder 的固定四槽仅吸收有限磁盘抖动，不增加采集线程等待时间。
// 溢出清空的是本角色参考链，Viewer 的队列和观看授权保持独立。
// 关闭订阅会丢弃已排队旧帧，许可撤销后不能借排队内容继续取新媒体。
package media

import (
	"context"
	"net"
	"os"
	"os/signal"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// TestIndependentConsumers 验证慢录像消费者只影响自己的参考链。
// 两位消费者接收同一完整 AU，读取方不得修改共享载荷。
// 直播每轮取帧，录像故意积压以触发队列溢出。
// 溢出后录像必须等待新 IDR，直播仍能收到增量帧。
// 退订使用具体对象身份，旧退订不能关闭替代订阅。
func TestIndependentConsumers(t *testing.T) {
	// 无子进程的分发测试只启用状态位，不伪造 SDK 运行状态。
	// 不调用 Start，因此不会接管任何真实采集通道。
	p := &Process{active: true, idr: make(chan struct{}, 1)}
	viewer, stopViewer, err := p.subscribe(Viewer)
	if err != nil {
		t.Fatal(err)
	}
	recorder, stopRecorder, err := p.subscribe(Recorder)
	if err != nil {
		t.Fatal(err)
	}
	defer stopRecorder()
	// 相同角色或未知角色必须拒绝，容量不能随调用次数增长。
	if _, _, err := p.subscribe(Recorder); err == nil {
		t.Fatal("duplicate recorder")
	}
	// 内部订阅接口也限制角色，防止绕过 Acquire 的固定容量。
	if _, _, err := p.subscribe(Consumer(255)); err == nil {
		t.Fatal("unknown consumer")
	}
	// 调用与生产读取者相同的锁边界，发送不得等待消费者。
	// 时间戳序列仅用来识别每条队列实际交付的帧。
	publish := func(value uint64, key bool) {
		p.mu.Lock()
		p.dispatchLocked(Frame{TimestampUS: value, Payload: []byte{1}}, key)
		p.mu.Unlock()
	}
	// 初始 IDR 同时建立两条解码参考链，只有直播马上读取。
	// 首个关键帧故意留在录像队列，建立后续慢写压力。
	// 直播取走自己的帧不会从录像队列移除同一 AU。
	publish(1, true)
	<-viewer
	// 第二帧只能进入已被取空的直播队列。
	// 录像队列满时触发独立丢弃与恢复门禁。
	for value := uint64(2); value <= 5; value++ {
		publish(value, false)
		if (<-viewer).TimestampUS != value {
			t.Fatal("viewer delayed by recorder")
		}
	}
	publish(6, false)
	if (<-viewer).TimestampUS != 6 {
		t.Fatal("viewer delayed by recorder")
	}
	// 录像积压已被清空，不能向其继续输出依赖旧帧的增量帧。
	if len(recorder) != 0 {
		t.Fatal("recorder retained broken reference")
	}
	// 再次提供增量帧，验证恢复门禁不是只丢弃一次。
	// 直播继续交付，证明恢复状态没有被两个角色共享。
	publish(7, false)
	<-viewer
	if len(recorder) != 0 {
		t.Fatal("recorder resumed before IDR")
	}
	// 新关键帧恢复录像，不需要重新启动唯一采集进程。
	// 关键帧必须能解除等待状态，避免慢消费者永久停滞。
	// 另一消费者也能照常获得此恢复帧。
	publish(8, true)
	if (<-recorder).TimestampUS != 8 {
		t.Fatal("recorder did not recover")
	}
	<-viewer
	// 先结束旧订阅，再用同一固定角色创建新对象。
	// 后面的重复停止将模拟迟到的旧观看清理。
	stopViewer()
	replacement, stopReplacement, err := p.subscribe(Viewer)
	if err != nil {
		t.Fatal(err)
	}
	defer stopReplacement()
	stopViewer()
	// 旧 detach 再次调用后，替代订阅仍应可读。
	publish(9, true)
	if frame, ok := <-replacement; !ok || frame.TimestampUS != 9 {
		t.Fatal("old detach closed replacement")
	}
}

// TestCaptureReferencesExerciseOneChild 用实际 Unix socket 和子进程核对引用寿命。
// 子进程仅发送测试帧，不加载 SDK、不连接服务、不生成真实媒体结论。
// Recorder 与 Viewer 同时存在时进程号必须相同。
// 观看释放后录像继续；强制停止撤销全部引用。
// 新轮次启动后，旧引用的迟到释放必须保持无效。
func TestCaptureReferencesExerciseOneChild(t *testing.T) {
	// 全部真实进程交互受总预算约束，避免 CI 失败时无限等待。
	// 取消后仍由单独的清理上下文等待子进程退出。
	ctx, cancel := context.WithTimeout(context.Background(), 12*time.Second)
	defer cancel()
	// 使用短前缀避免长测试名使 Unix socket 路径超出生产 100 字节上限。
	// 临时目录仍位于开发环境的独立缓存或系统临时目录。
	root, err := os.MkdirTemp("", "cbr-")
	if err != nil {
		t.Fatal(err)
	}
	// 测试只拥有这一临时树；结束时释放包装脚本和 socket 残留。
	t.Cleanup(func() { _ = os.RemoveAll(root) })
	binary, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	helper := filepath.Join(root, "capture-helper")
	// 命令中的唯一动态路径按 POSIX 单引号转义。
	// 板级参数仅用于符合生产入口，不被测试子进程解释为硬件配置。
	quote := func(value string) string { return "'" + strings.ReplaceAll(value, "'", "'\"'\"'") + "'" }
	script := "#!/bin/sh\nexec " + quote(binary) + " -test.run='^TestCaptureChildHelper$' -- \"$2\"\n"
	if err := os.WriteFile(helper, []byte(script), 0700); err != nil {
		t.Fatal(err)
	}
	// 本地服务只在测试目录监听，诊断输出不接收真实音视频。
	// 生产的参数校验、首帧等待与退出流程完整参与测试。
	p, err := NewProcess(ctx, ProcessOptions{Executable: helper, BoardConfig: filepath.Join(root, "board"), SocketPath: filepath.Join(root, "capture.sock")})
	if err != nil {
		t.Fatal(err)
	}
	// 即使断言失败也收口子进程，避免测试留下采集所有权。
	defer func() {
		stop, done := context.WithTimeout(context.Background(), 5*time.Second)
		defer done()
		_ = p.Stop(stop)
	}()
	// 第一位消费者模拟无人观看时的持续录像引用。
	// Acquire 成功必须已经经过实际 Unix 取帧与 IDR 校验。
	recorder, err := p.Acquire(ctx, Recorder)
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err := readTestFrame(ctx, recorder.Frames); err != nil {
		t.Fatal(err)
	}
	// 第二位消费者只增加引用，不能创建第二个采集进程。
	// 这是录像期间新进入直播的主要回归场景。
	viewer, err := p.Acquire(ctx, Viewer)
	if err != nil {
		t.Fatal(err)
	}
	p.mu.Lock()
	// 记录进程身份时持相同状态锁，保持与退出任务的同步边界。
	firstPID := p.command.Process.Pid
	p.mu.Unlock()
	// 退出观看后仍有录像引用，不能执行整条采集链的停止。
	// 下面还会读取录像帧，避免只检查一个过期运行标志。
	if err := viewer.Release(ctx); err != nil || !p.Running() {
		t.Fatal("viewer stopped recording", err)
	}
	// 录像仍收到帧，同时进程号保持最初的唯一所有者。
	if _, _, err := readTestFrame(ctx, recorder.Frames); err != nil {
		t.Fatal(err)
	}
	p.mu.Lock()
	currentPID := p.command.Process.Pid
	p.mu.Unlock()
	// 进程身份比较补充了 Running 检查，排除停机后偷偷重启的错误实现。
	if currentPID != firstPID {
		t.Fatal("capture process replaced during shared use")
	}
	// 重复角色即使在相同进程上请求也必须拒绝，不能无限保留引用。
	if _, err := p.Acquire(ctx, Recorder); err == nil {
		t.Fatal("duplicate acquisition accepted")
	}
	// 显式全局停止用于模拟隐私关闭或设备整体退出。
	// 它必须撤销所有旧引用，并让下轮能重新独占获取资源。
	if err := p.Stop(ctx); err != nil {
		t.Fatal(err)
	}
	// 强制停机后创建新轮次，旧引用不再拥有任何停止权限。
	replacement, err := p.Acquire(ctx, Recorder)
	if err != nil {
		t.Fatal(err)
	}
	// 旧引用再次释放不得触碰新轮次的同角色订阅或进程。
	if err := recorder.Release(ctx); err != nil || !p.Running() {
		t.Fatal("old lease stopped replacement", err)
	}
	// 最后一位新消费者退出必须完成真正的 Wait 与资源回收。
	// 不能只把 Running 标志改成 false 而留下子进程。
	if err := replacement.Release(ctx); err != nil || p.Running() {
		t.Fatal("last lease left child running", err)
	}
}

// readTestFrame 给测试读帧提供与生产上下文一致的退出路径。
// 关闭通道与时间耗尽分别报告，避免失败测试无限等待。
func readTestFrame(ctx context.Context, frames <-chan Frame) (Frame, bool, error) {
	// 读帧与总超时竞争，任何失败都返回给调用测试。
	// 关闭通道不是一个合法的零值 H.264 帧。
	select {
	case frame, ok := <-frames:
		if !ok {
			return Frame{}, false, context.Canceled
		}
		return frame, true, nil
	case <-ctx.Done():
		return Frame{}, false, ctx.Err()
	}
}

// TestCaptureChildHelper 仅在测试包装脚本指定的子进程中启动。
// Unix 服务模拟完整 AU 边界；全部载荷都是人工构造的解析输入。
// 正常测试调用直接返回，绝不访问板卡 MPP 或生产 socket。
// SIGTERM、父连接关闭和写入错误都结束唯一生成循环。
// 使用标准库监听器自动清理本次临时 socket。
func TestCaptureChildHelper(t *testing.T) {
	if len(os.Args) < 4 || os.Args[1] != "-test.run=^TestCaptureChildHelper$" {
		return
	}
	// 包装脚本只向子进程传递本次私有 socket 路径。
	// 父环境中的平台密钥没有加入媒体子进程环境。
	socket := os.Args[len(os.Args)-1]
	ctx, cancel := signal.NotifyContext(context.Background(), syscall.SIGTERM, syscall.SIGINT)
	defer cancel()
	// 使用真实流式 Unix socket，覆盖半包聚合与生命周期配对。
	// 每个测试目录独立，不能连接生产媒体 socket。
	listener, err := net.Listen("unix", socket)
	if err != nil {
		t.Fatal(err)
	}
	defer listener.Close()
	// 主控建立连接后开始发送测试帧，监听器只接纳一个消费者。
	// 接纳失败直接结束测试，不创建替代帧来源。
	connection, err := listener.Accept()
	if err != nil {
		t.Fatal(err)
	}
	defer connection.Close()
	// 控制读取只有一个任务，不需要在测试生成器内实现 SDK 操作。
	// 连接在返回时关闭，解除该任务的阻塞。
	// 控制读取失败通过单一完成信号通知生成循环。
	// 生成循环不等待第二个客户端或尝试自动重连。
	done := make(chan struct{})
	go func() {
		defer close(done)
		for {
			if _, err := ReadFrame(connection, 1024); err != nil {
				return
			}
		}
	}()
	// 有界节拍让父进程有机会运行控制与退订，避免忙循环。
	// 测试节拍不作为真实板卡帧率或性能结论。
	ticker := time.NewTicker(20 * time.Millisecond)
	defer ticker.Stop()
	// 构造最小解析样例，SPS/PPS 与 IDR 同处一个 AU。
	// 该输入不能用来证明真实解码画质或录像可播放。
	payload := []byte{0, 0, 0, 1, 0x67, 0x42, 0xe0, 0x1f, 0x80, 0, 0, 1, 0x68, 0x80, 0, 0, 0, 1, 0x65, 0x80}
	var timestamp uint64
	for {
		select {
		// SIGTERM 走正常返回，父进程应观察到干净退出码。
		case <-ctx.Done():
			return
			// 父连接关闭后结束生产者，避免测试子进程等待不可达的读取端。
		case <-done:
			return
		case <-ticker.C:
			// 单调时间戳、完整关键帧和固定尺寸满足现有帧读取合同。
			timestamp += 20000
			// 写失败直接返回，临时连接不通过无限重试拖延父进程清理。
			if err := WriteFrame(connection, Frame{Kind: H264, Flags: FlagKeyframe, TimestampUS: timestamp, DurationUS: 20000, Width: 1280, Height: 720, Payload: payload}); err != nil {
				return
			}
		}
	}
}
