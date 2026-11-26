// 共享采集的主机回归使用显式测试子进程和人工协议帧。
// 测试只证明引用、并发和队列策略，不代表海思硬件或真实录像通过。
// Recorder 的有界帧数和字节预算吸收有限磁盘抖动，不增加采集线程等待时间。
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
	// 15 fps 下六帧覆盖本次 TF 停顿，再填到帧数上限。
	// 每次同步取走直播帧，让消费者共享 AU 时的进度差能确定重现。
	for n := uint64(2); n <= recorderQueueFrames; n++ {
		publish(n, false)
		if (<-viewer).TimestampUS != n || len(recorder) != int(n) {
			t.Fatal("bounded recorder did not absorb the burst independently")
		}
	}
	// 此处字节占用仅八字节，清空只能由帧数上限触发。
	publish(recorderQueueFrames+1, false)
	<-viewer
	if len(recorder) != 0 {
		t.Fatal("frame overflow retained broken references")
	}
	// 普通 P 帧仍依赖已丢弃的参考帧，不能作为空队列的新起点。
	publish(recorderQueueFrames+2, false)
	<-viewer
	if len(recorder) != 0 {
		t.Fatal("recorder resumed before IDR")
	}
	// 同一个 IDR 恢复录像，持续消费的直播通道也收到它。
	publish(recorderQueueFrames+3, true)
	if f := <-recorder; f.TimestampUS != recorderQueueFrames+3 {
		t.Fatal("missing recovery IDR")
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
	publish(recorderQueueFrames+4, true)
	if frame, ok := <-replacement; !ok || frame.TimestampUS != recorderQueueFrames+4 {
		t.Fatal("old detach closed replacement")
	}
}

// TestSwitchingViewerSourceKeepsRecorderRunning 检查选择直播副路不会清空主路录像队列。
// 使用真实订阅逻辑注入固定帧，共用同一主路时钟但单独核对两条参考链。
// 观察真实分发对象的容量和恢复模式，避免只检查成功调用接口。
// 假帧用于观察 PTS 顺序，不代表真实编码器出帧。
func TestSwitchingViewerSourceKeepsRecorderRunning(t *testing.T) {
	p := &Process{active: true, idr: make(chan struct{}, 1), owners: make(map[Consumer]*Lease)}
	viewer, stopViewer, err := p.subscribe(Viewer)
	if err != nil {
		t.Fatal(err)
	}
	defer stopViewer()
	recorder, stopRecorder, err := p.subscribe(Recorder)
	if err != nil {
		t.Fatal(err)
	}
	defer stopRecorder()
	// 用真实固定 Viewer 角色，不让测试直接修改分发器状态替代公开切换入口。
	lease := &Lease{Frames: viewer, process: p, consumer: Viewer}
	// 绑定当前所有者身份，复用产品的拒绝旧 Lease 判断。
	// 内存进程中没有实际子程序，唯一用途是复现生产所有权检查顺序。
	p.owners[Viewer] = lease
	publish := func(n uint64, key bool) {
		p.mu.Lock()
		p.dispatchLocked(Frame{TimestampUS: n, Payload: []byte{1}}, key)
		p.mu.Unlock()
	}
	publish(1, true)
	// 标准直播用副路时，不应因无人读取主路 Viewer 槽而打断录像 GOP。
	// 先模拟新观看选择副路，录像仍是同一进程的独立消费者。
	lease.SelectPrimaryVideo(false)
	// 排空初始订阅留下的 IDR 请求，本次断言只关注切档产生的效果。
	<-p.idr
	// 连续增量帧按原录像参考链输入，不专门构造一个与切档同步的 IDR。
	publish(2, false)
	// 连续两个主路 P 帧会填满旧的一槽 Viewer，因此可捕获禁用门禁遗漏。
	publish(3, false)
	// 禁用的用户槽不存视频，真正录像队列仍含全部相邻样本。
	if len(viewer) != 0 || len(recorder) != 3 || len(p.idr) != 0 {
		t.Fatal("disabled viewer retained master frames or disrupted recording")
	}
	// 切回主路必须等新 IDR。已排入录像的帧依旧按原时间顺序交付。
	// 重新选原始 UHD 状态下的视频源。必须正确触发新的 IDR 提示。
	lease.SelectPrimaryVideo(true)
	// 即使主路正在健康录像，也不能让新观看从已存在的 P 链开始。
	publish(4, false)
	// 主路切回来时必须请求真实的首帧恢复点，不能依据录像仍健康来猜。
	if len(viewer) != 0 || len(p.idr) != 1 {
		t.Fatal("master viewer resumed without a keyframe boundary")
	}
	// 第一个可复用 IDR 同时交付两个角色，继续验证录像顺序。
	publish(5, true)
	// 确认新观看接收的是切回之后录入的首个可恢复点。
	if len(viewer) != 1 || (<-viewer).TimestampUS != 5 || len(recorder) != 5 {
		t.Fatal("master source switch lost a recording frame")
	}
	// 按队列中的实际帧顺序检查没有被换轨清掉任何录像样本。
	for want := uint64(1); want <= 5; want++ {
		// 检查完整顺序，避免先前清空又补发同数目的新帧误通过。
		if (<-recorder).TimestampUS != want {
			t.Fatal("recorder time order changed")
		}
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

// TestRecorderByteBudget 核对半空队列的实际载荷预算、消费后释放的额度及溢出诊断。
// 构造固定大小的合法上限载荷，共享同一切片，让主机回归不依赖硬件或真实视频。
func TestRecorderByteBudget(t *testing.T) {
	p := &Process{active: true, idr: make(chan struct{}, 1)}
	frames, stop, err := p.subscribe(Recorder)
	if err != nil {
		t.Fatal(err)
	}
	defer stop()
	// 本测试只走分发接口，帧头解析与单帧大小检查由采集协议测试覆盖。
	// 关键帧布尔值使用上游已判定的结果，载荷内容不会进入解码器。
	// 构造不同长度的 AU，裁剪同一缓冲即可隔离队列记账逻辑。
	payload := make([]byte, 512*1024)
	// 生产侧先取得分发锁。此处用序号同时编码观察时间，便于断言诊断所指的输入。
	push := func(seq uint64, size int, key bool) {
		p.mu.Lock()
		defer p.mu.Unlock()
		p.dispatchLocked(Frame{Sequence: seq, ObservedAt: time.UnixMicro(int64(seq)), Payload: payload[:size]}, key)
	}
	// 写满原有的 2 MiB 后取走两帧，重新填满。队列元素数仍低于八槽。
	for i := uint64(1); i <= 4; i++ {
		push(i, len(payload), i == 1)
	}
	<-frames
	<-frames
	push(5, len(payload), false)
	push(6, len(payload), false)
	if len(frames) != 4 {
		t.Fatal("dequeued bytes stayed charged")
	}
	// 满 2 MiB 时多一个字节也须清队。后续普通帧不得覆盖首次无法入队的序号。
	push(7, 1, false)
	push(8, 1, false)
	if len(frames) != 0 {
		t.Fatal("byte overflow retained incomplete chain")
	}
	push(9, 1, true)
	frame := <-frames
	if frame.RecorderOverflowSequence != 7 || frame.RecorderOverflowAtUS != 7 {
		t.Fatalf("missing overflow evidence: %+v", frame)
	}
	// 恢复后的下一个普通帧用于检查诊断已消费，避免把同一停顿重复算到下一段。
	push(10, 1, false)
	if f := <-frames; f.RecorderOverflowSequence != 0 {
		t.Fatal("overflow evidence repeated")
	}
	// 大小交错时，排队的是最近入队、尚未被读取的那一段。
	// 特意将短帧放在队首，保留的大帧和已出队的短帧有明显不同的字节数。
	push(11, 1, true)
	push(12, len(payload), false)
	push(13, len(payload), false)
	push(14, len(payload), false)
	if head := <-frames; head.Sequence != 11 {
		t.Fatal("unexpected mixed-size queue head")
	}
	// 读走一个字节后仅有三个大帧，第四个大帧应恰好达到上界。
	// 验证既没有将已出队的短帧继续计费，也没有提前判定溢出。
	push(15, len(payload), false)
	if len(frames) != 4 {
		t.Fatal("could not fill exactly to byte limit after short dequeue")
	}
	// 若误把历史长度按最老在先累加，将漏算一个大帧；这枚 IDR 会错误地排在旧参考链尾部。
	// 正确路径应在同一次分发中清空旧链，再将这枚 IDR 交给录像消费者。
	push(16, 1, true)
	if len(frames) != 1 {
		t.Fatal("over-budget IDR did not replace the old chain")
	}
	if recovered := <-frames; recovered.Sequence != 16 || recovered.RecorderOverflowSequence != 16 || recovered.RecorderOverflowAtUS != 16 {
		t.Fatal("byte-overflow IDR lost its source identity")
	}
	// 清队后长度历史仍含有大帧；只有仍排队的帧可以占用下一轮预算。
	// 接近上限的三枚大帧夹着三枚小帧，模拟一次持续六帧的消费者停顿。
	// 这里使用不同序号，逐个验证参考链在停顿后仍按采集顺序交付。
	for seq := uint64(17); seq <= 22; seq++ {
		size := 1
		if seq%2 == 0 {
			size = len(payload)
		}
		push(seq, size, false)
	}
	// 先看队深以免失败时阻塞测试，同时区分拒绝入队与恢复后顺序错误。
	if len(frames) != 6 {
		t.Fatal("stale byte history rejected a six-frame burst")
	}
	// 已交付的恢复事件只属于序号 16；继续交付不应再次宣布丢帧。
	for seq := uint64(17); seq <= 22; seq++ {
		if frame := <-frames; frame.Sequence != seq || frame.RecorderOverflowAtUS != 0 {
			t.Fatal("burst order or recovery evidence changed")
		}
	}
}
