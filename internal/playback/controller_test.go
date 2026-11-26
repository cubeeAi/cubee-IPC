// 主机替身验证控制顺序、资源清理和迟到读取，不连接 LiveKit 或板卡。
// 只有真实帧传输与解码另行验收，这里的成功不能替代实板结论。
package playback

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
)

// memoryTransport 为每次发布分配不同 SID，记录真正送达执行器的帧数。
// gen 与产品发送门禁保持同样的原子访问边界。
// starts 记录实际轨道创建次数，不以 ACK 次数推测。
// frames 只计真正经过发送执行器的样本。
// packets 保存已经编码的整包，用于检查重放不改序号。
// 测试没有房间 Token，也不执行真实 UDP 或 WebRTC 连接。
type memoryTransport struct {
	gen atomic.Uint64
	// failStop 只在测试中注入一次清理失败，不改变帧发送本身。
	failStop       atomic.Bool
	mu             sync.Mutex
	starts, frames int
	closed         atomic.Bool
	packets        chan []byte
}

// StartAudio 生成与当前代次绑定的独立音轨 SID，便于核对两种媒体的生命周期。
func (m *memoryTransport) StartAudio(ctx context.Context, g uint64) (string, error) {
	if ctx.Err() != nil || m.gen.Load() != g {
		return "", context.Canceled
	}
	return fmt.Sprintf("TR_audio_%d", g), nil
}

// Invalidate 模拟 RTC 发送门禁，控制取消不会等待网络。
func (m *memoryTransport) Invalidate(g uint64) { m.gen.Store(g) }

// Start 只接收当前代次 IDR，测试不能凭空确认首帧。
// 输入取消或过时代次时必须失败，不增加 starts。
// 只允许关键帧开始，防止状态机在纯增量帧上确认成功。
// 每次成功返回新 SID，客户端可据此隔离旧帧。
// 计数同时受锁保护，测试可在 Run 活跃时读快照。
func (m *memoryTransport) Start(ctx context.Context, g uint64, f media.Frame) (string, error) {
	if ctx.Err() != nil || g != m.gen.Load() || f.Flags&media.FlagKeyframe == 0 {
		return "", context.Canceled
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	m.starts++
	m.frames++
	return fmt.Sprintf("TR_test_%d", m.starts), nil
}

// Write 模拟实际发送成功，迟到代次必须被拒绝。
// 控制取消可以发生在任意发送边界。
// 过时代次不能增加帧数，否则暂停断言将失败。
// 不通过睡眠模拟网络时延，控制测试不依赖外网。
// 错误与成功采用相同资源所有权，不保留载荷。
func (m *memoryTransport) Write(ctx context.Context, g uint64, _ media.Frame) error {
	if ctx.Err() != nil || g != m.gen.Load() {
		return context.Canceled
	}
	m.mu.Lock()
	m.frames++
	m.mu.Unlock()
	return nil
}

// Stop 在此替身中没有网络，实际读取器释放仍由测试单独计数。
func (m *memoryTransport) Stop() error {
	if m.failStop.Swap(false) {
		return errors.New("injected cleanup failure")
	}
	return nil
}

// Send 保留完整编码报文，校验 ACK 重投时包括 seq 在内逐字节相同。
// 记录的是输出副本，不能被后续缓存更新改写。
// 等待输出队列时监听取消，退出不能泄漏发送者。
// 队列容量只用于测试收集，不改变产品控制队列预算。
// 可靠 ACK 与进度共用通道，等待器必须按类型及 ackOf 筛选。
func (m *memoryTransport) Send(ctx context.Context, b []byte, _ bool) error {
	select {
	case m.packets <- append([]byte(nil), b...):
		return nil
	case <-ctx.Done():
		return ctx.Err()
	}
}

// Close 记录完整生命周期已经收口，不拥有真实外部对象。
func (m *memoryTransport) Close() error { m.closed.Store(true); return nil }

// counts 在锁内读取，race 检查不会被测试本身的数据竞争干扰。
func (m *memoryTransport) counts() (int, int) {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.starts, m.frames
}

// memoryReader 提供一段有界可取消样本，时间来自测试预设而非运行耗时。
// info 在创建后不可变，方法由单个工作者顺序调用。
// n 维护人工样本的媒体时间，不依赖测试执行速度。
// closeOnce 保证取消与正常结束不会重复减少活动数。
// 样本只用于控制时序，不声称人工载荷可被标准解码器播放。
type memoryReader struct {
	info recording.PlaybackInfo
	at   time.Time
	n    int
	// firstRead 供并行入房回归确认首个 AU 已读取，默认无需通知。
	firstRead chan struct{}
	closeOnce sync.Once
	onClose   func()
}

// Info 返回值拷贝，不暴露可被测试并发修改的内部状态。
func (r *memoryReader) Info() recording.PlaybackInfo { return r.info }

// Next 首样本为恢复点，后续样本时间递增；总样本数足够覆盖控制操作。
// 首先检查取消，旧目标不会继续产出正常进度。
// 第一帧才带关键帧标记，检验 Start 的首帧完成条件。
// 十毫秒样本用于缩短主机等待，不是板端实际帧率。
// 有限样本数保证异常测试也不会生成无界输入。
func (r *memoryReader) Next(ctx context.Context) (recording.PlaybackFrame, error) {
	if ctx.Err() != nil {
		return recording.PlaybackFrame{}, ctx.Err()
	}
	if r.n >= 1000 {
		return recording.PlaybackFrame{}, io.EOF
	}
	flags := uint16(0)
	if r.n == 0 {
		flags = media.FlagKeyframe
		if r.firstRead != nil {
			close(r.firstRead)
		}
	}
	f := recording.PlaybackFrame{Frame: media.Frame{Kind: media.H264, Flags: flags, DurationUS: 10000, Payload: []byte{1}}, At: r.at.Add(time.Duration(r.n) * 10 * time.Millisecond), Range: r.info.Range}
	// 第一帧携带样本，使有声会话测试实际经过解码与音频发送入口。
	if r.info.HasAudio && r.n == 0 {
		f.Audio = []recording.PlaybackAAC{{At: f.At, Payload: []byte{1}}}
	}
	r.n++
	return f, nil
}

// Close 恰好一次释放活动计数，暂停和取消都必须执行。
func (r *memoryReader) Close() error { r.closeOnce.Do(r.onClose); return nil }

// sourceFactory 记录读取器并发，block 模拟不能立即取消的内核读取。
// active 表示仍未 Close 的读取器，覆盖整个所有权寿命。
// maximum 记录峰值并发，不能只在操作结束时检查零。
// opens 包含准备失败的实际打开尝试，用于检测隐藏重试。
// removed 在暂停后置位，模拟循环覆盖使业务身份失效。
// block 模拟暂不能响应取消的 I/O，不用于产品配置。
type sourceFactory struct {
	base time.Time
	// 音轨事实只由测试文件提供，历史音频许可独立传入控制器。
	audioAllowed, withoutAudio bool
	active, maximum, opens     atomic.Int32
	removed                    atomic.Bool
	block                      chan struct{}
	blockStarted               chan struct{}
}

// open 使用实际请求的 IDR 向下对齐，不能原样返回请求时间冒充精确定位。
// 目标按一秒向下对齐，使测试能区别请求位置与真实恢复点。
// 默认结束范围固定，动作耗时不改变录像窗口。
// 读取器活动计数在成功建立后增加，Close 恰好减少一次。
// 最大并发使用 CAS 保存，避免测试采样漏掉短暂重叠。
// 阻塞只用于指定测试身份，第二目标不能靠改 ID 绕过串行门禁。
// 被删除的副本直接失败，不返回空读取器假装正常结束。
func (f *sourceFactory) open(ctx context.Context, id string, at, end time.Time) (Reader, error) {
	f.opens.Add(1)
	if id == "blocked" && f.block != nil {
		select {
		case f.blockStarted <- struct{}{}:
		default:
		}
		<-f.block
	}
	if f.removed.Load() {
		return nil, &recording.PlaybackError{Code: "RECORDING_NOT_FOUND"}
	}
	position := f.base.Add(at.Sub(f.base).Truncate(time.Second))
	if end.IsZero() {
		end = f.base.Add(20 * time.Second)
	}
	active := f.active.Add(1)
	for old := f.maximum.Load(); active > old && !f.maximum.CompareAndSwap(old, active); old = f.maximum.Load() {
	}
	return &memoryReader{info: recording.PlaybackInfo{RecordingID: id, Position: position, EndAt: end, Range: recording.PlaybackRange{StartAt: f.base, EndAt: end}, HasAudio: !f.withoutAudio}, at: position, onClose: func() { f.active.Add(-1) }}, nil
}

// response 只解析断言需要的字段，保留 raw 检查完整重放字节。
// 只解析控制断言需要的字段，事件和 ACK 都保持完整原包。
// 没有依赖 JSON 对象键的序列化顺序做业务判断。
// raw 仅比较测试报文，不含实际设备鉴权或媒体内容。
type response struct {
	Type    string `json:"type"`
	AckOf   string `json:"ackOf"`
	Payload struct {
		OK           bool                        `json:"ok"`
		Code         string                      `json:"code"`
		Generation   uint64                      `json:"generation"`
		State        State                       `json:"state"`
		Capabilities struct{ Video, Audio bool } `json:"capabilities"`
	} `json:"payload"`
	raw []byte
}

// harness 保存不属于当前等待请求的 ACK，模拟真实请求关联。
// seq 是客户端方向序号，与设备回复 seq 分开。
// waiting 保留其他操作的回执，不能因为当前正在等新操作就丢旧结果。
// done 等待整个控制器退出，不只等待最后一个 ACK。
// source 与 transport 分别证明文件和轨道的实际副作用。
type harness struct {
	t         *testing.T
	control   *Controller
	transport *memoryTransport
	source    *sourceFactory
	seq       uint64
	cancel    context.CancelFunc
	done      chan error
	waiting   []response
}

// newHarness 只在主机启动状态机，所有退出都等待资源计数归零。
// 所有资源使用主机对象，不访问产品私有配置。
// 会话标识与观看者后缀固定，便于识别串会话错误。
// 有效期足够覆盖测试，但清理仍通过显式 cancel 触发。
// 控制器在单个后台运行，测试线程只通过 Request 与输出通信。
// 清理有三秒上限，缺失 done 不能被静默视为测试成功。
// 退出同时检查读取器计数及房间关闭，防止只回 ACK 不释放资源。
func newHarness(t *testing.T, f *sourceFactory, overrides ...func(context.Context, string, time.Time, time.Time) (Reader, error)) *harness {
	t.Helper()
	if f == nil {
		f = &sourceFactory{base: time.Now().UTC().Truncate(time.Second)}
	}
	// 故障回归可替换打开边界，Run、协议与资源清理仍使用完整生产状态机。
	open := f.open
	if len(overrides) > 0 {
		open = overrides[0]
	}
	m := &memoryTransport{packets: make(chan []byte, 256)}
	opts := Options{DeviceID: "fixture", SessionID: "ps-test", ViewerIdentity: "viewer:123:ps-test", StorageID: "sd0", Channel: 0, ActiveUntil: time.Now().Add(time.Minute), Open: open, Transport: m, AudioAllowed: f.audioAllowed}
	if f.audioAllowed {
		opts.OpenAudio = func(context.Context) (AudioEncoder, error) { return &testEncoder{}, nil }
	}
	c, err := New(opts)
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	h := &harness{t: t, control: c, transport: m, source: f, cancel: cancel, done: make(chan error, 1)}
	go func() { h.done <- c.Run(ctx); close(h.done) }()
	t.Cleanup(func() {
		cancel()
		select {
		case <-h.done:
		case <-time.After(3 * time.Second):
			t.Error("playback cleanup did not finish")
		}
		if f.active.Load() != 0 || !m.closed.Load() {
			t.Error("playback leaked reader or room")
		}
	})
	return h
}

// makeRequest 保留真实 Unix 秒与原报文有效期，原包重试不重新生成它。
// 新请求统一使用同一生成时刻创建 ts 与 expiresAt。
// 有效期只有五秒，不能使用无限过期时间让坏门禁不被发现。
// 外层字段按实际线协议编码，避免直接调用内部 target 绕过校验。
// 原包由调用方保存，重投不重算时间或重新分配序号。
func makeRequest(t *testing.T, id, kind string, seq uint64, payload any) []byte {
	t.Helper()
	now := float64(time.Now().UnixMicro()) / 1e6
	b, err := json.Marshal(map[string]any{"schemaVersion": 1, "topic": Topic, "type": kind, "reqId": id, "sessionId": "ps-test", "deviceId": "fixture", "source": "viewer", "target": "device", "seq": seq, "ts": now, "expiresAt": now + 5, "payload": payload})
	if err != nil {
		t.Fatal(err)
	}
	return b
}

// send 为新意图分配新序号；返回原包供重复和改包测试使用。
// 只为新意图增加客户端序号，原包重投不走此方法。
// ID 与序号关联但不是媒体 generation，两者不能混算。
// 可信队列满额在此视为意外失败，不能悄悄遗漏测试请求。
// 输出的原包可用于逐字节检查幂等结果。
func (h *harness) send(kind string, payload any) (string, []byte) {
	h.t.Helper()
	h.seq++
	id := fmt.Sprintf("req-%d", h.seq)
	raw := makeRequest(h.t, id, kind, h.seq, payload)
	if !h.control.Request("viewer:123:ps-test", Topic, raw) {
		h.t.Fatal("unexpected input overflow")
	}
	return id, raw
}

// ack 只按 ackOf 关联，不用状态事件的到达次序判断请求完成。
// 等待期间可能先收到状态、进度或旧操作的最终回执。
// 只把 type=ack 的消息纳入关联，不拿状态事件替代完成。
// 先查已收集回执，允许新请求 ACK 先于旧请求结束到达。
// 定时器限制整个等待，不为每条无关消息重新计时。
// 失败日志只记关联信息，避免把整包字节数组灌进日志。
// 等待器不会根据更高的 generation 抛弃旧操作的业务结果。
func (h *harness) ack(id, code string) response {
	h.t.Helper()
	timer := time.NewTimer(2 * time.Second)
	defer timer.Stop()
	for {
		for n, r := range h.waiting {
			if r.AckOf == id && r.Payload.Code == code {
				h.waiting = append(h.waiting[:n], h.waiting[n+1:]...)
				return r
			}
		}
		select {
		case raw := <-h.transport.packets:
			var r response
			if err := json.Unmarshal(raw, &r); err != nil {
				h.t.Fatal(err)
			}
			r.raw = raw
			if r.Type == "ack" {
				h.waiting = append(h.waiting, r)
			}
		case <-timer.C:
			h.t.Fatalf("missing %s for %s; queued ACK count: %d", code, id, len(h.waiting))
			return response{}
		}
	}
}

// openPayload 使用已有业务索引身份和 UTC 时间，不包含物理路径。
// 初始偏移来自测试索引时间轴，最终位置由读取器自己决定。
// recordingId 是不透明业务字符串，不含文件路径。
// play 明确指定，分别覆盖播放打开与暂停定位。
// 期望代次必须来自上一个确认状态，不能由客户端直接增加。
func (h *harness) openPayload(g uint64, id string, offset time.Duration, play bool) map[string]any {
	return map[string]any{"expectedGeneration": g, "recordingId": id, "positionAt": stamp(h.source.base.Add(offset)), "play": play}
}

// TestPlayPauseSeekResume 验证播放、暂停拖动、恢复与新 SID 的完整控制闭环。
// 先查询能力再打开录像，不能从任意视频轨道推断已支持。
// 打开请求落在 GOP 中间，断言实际位置确实回到前一个 IDR。
// 暂停的完成不仅检查状态，还检查目录所有权已经释放。
// 暂停后一段时间的发送计数必须保持不变。
// 拖动保持暂停时，只做定位验证，不新增视频轨道。
// 恢复必须取得新 SID，旧 SID 不能重新附着到新代次。
// 原包重投比较整条 ACK，包含设备原 seq 和时间戳。
// 过时 expectedGeneration 必须拒绝，且当前播放不受影响。
// 最后停止清空选片，文件活动数归零但控制房间继续运行。
// 峰值读取器数始终为一，防止正常最终结果掩盖瞬时并发。
func TestPlayPauseSeekResume(t *testing.T) {
	h := newHarness(t, nil)
	id, _ := h.send("playback.state.get", map[string]any{})
	state := h.ack(id, "COMPLETED")
	if !state.Payload.Capabilities.Video || state.Payload.Capabilities.Audio || state.Payload.State.Phase != "idle" {
		t.Fatal("incorrect capability or idle state")
	}
	id, _ = h.send("playback.open", h.openPayload(0, "recording", 1500*time.Millisecond, true))
	opened := h.ack(id, "COMPLETED")
	if opened.Payload.Generation != 1 || opened.Payload.State.Phase != "playing" || opened.Payload.State.VideoTrackSID == nil || *opened.Payload.State.PositionAt != stamp(h.source.base.Add(time.Second)) {
		t.Fatalf("open: %+v", opened.Payload)
	}
	firstSID := *opened.Payload.State.VideoTrackSID
	id, _ = h.send("playback.pause", map[string]any{"expectedGeneration": 1})
	paused := h.ack(id, "COMPLETED")
	if paused.Payload.Generation != 2 || paused.Payload.State.Phase != "paused" || paused.Payload.State.VideoTrackSID != nil || h.source.active.Load() != 0 {
		t.Fatal("pause retained playback resources")
	}
	_, frames := h.transport.counts()
	time.Sleep(25 * time.Millisecond)
	_, after := h.transport.counts()
	// 暂停已经确认以后再观察发送计数，覆盖清理迟到继续写帧的错误。
	// 计数读取受锁保护，差异不能归因于测试数据竞争。
	if after != frames {
		t.Fatal("pause continued sending frames")
	}
	id, _ = h.send("playback.seek", map[string]any{"expectedGeneration": 2, "positionAt": stamp(h.source.base.Add(3600 * time.Millisecond)), "play": false})
	seek := h.ack(id, "COMPLETED")
	starts, _ := h.transport.counts()
	// 拖动保持暂停时只改变保存的可解码位置。
	// 这个完成既不能复用旧轨道，也不能创建一个等待观看者的隐式播放。
	if seek.Payload.Generation != 3 || seek.Payload.State.Phase != "paused" || *seek.Payload.State.PositionAt != stamp(h.source.base.Add(3*time.Second)) || starts != 1 || h.source.active.Load() != 0 {
		t.Fatal("paused seek started video or failed to align IDR")
	}
	id, raw := h.send("playback.resume", map[string]any{"expectedGeneration": 3})
	resumed := h.ack(id, "COMPLETED")
	if resumed.Payload.Generation != 4 || resumed.Payload.State.VideoTrackSID == nil || *resumed.Payload.State.VideoTrackSID == firstSID {
		t.Fatal("resume reused obsolete track")
	}
	// 重投必须重放完整原 ACK，不能创建第二个媒体任务或推进 generation。
	h.control.Request("viewer:123:ps-test", Topic, raw)
	replayed := h.ack(id, "COMPLETED")
	// 只比较 code 无法发现重投偷偷分配新设备序号或新的业务阶段。
	// 逐字节相等约束时间、轨道绑定和结果身份都没有被改写。
	if string(resumed.raw) != string(replayed.raw) {
		t.Fatal("duplicate did not replay exact cached ACK")
	}
	starts, _ = h.transport.counts()
	// 第一次播放与恢复各发布一次，暂停定位不发布。
	// 峰值单读取器同时检查，防止先重叠再释放的实现通过最终计数。
	if starts != 2 || h.source.maximum.Load() != 1 {
		t.Fatal("multiple concurrent readers or duplicate publication")
	}
	id, _ = h.send("playback.seek", map[string]any{"expectedGeneration": 1, "positionAt": stamp(h.source.base), "play": true})
	h.ack(id, "STALE_GENERATION")
	id, _ = h.send("playback.stop", map[string]any{"expectedGeneration": 4})
	stopped := h.ack(id, "COMPLETED")
	// 停止完成后清空选片，下一次 resume 必须明确失败。
	// 控制房间没有被测试取消，仍可承接新的录像选择。
	if stopped.Payload.Generation != 5 || stopped.Payload.State.Phase != "idle" || stopped.Payload.State.RecordingID != nil || h.source.active.Load() != 0 {
		t.Fatal("stop did not clear selection")
	}
}

// TestLatestSeekWaitsForOldReader 验证取消无法立即中断的旧读取不会复活。
// 两次新拖动只保留最新目标，旧文件读取结束前不启动第二个读取器。
// 第一个打开故意卡在不能即时取消的磁盘阶段。
// 第二次与第三次定位都在旧读取返回前发出。
// 两条被取代操作必须分别得到 SUPERSEDED。
// 释放阻塞前只允许一次 Open，证明没有抢开第二读取器。
// 释放后只执行最后的暂停目标，不能恢复最初播放。
// 最后目标保持 paused，轨道创建次数必须为零。
// 测试清理会主动解除模拟阻塞，避免失败时永久挂住测试进程。
// 完成后仍检查读取器峰值并发，覆盖极短资源重叠。
func TestLatestSeekWaitsForOldReader(t *testing.T) {
	f := &sourceFactory{base: time.Now().UTC().Truncate(time.Second), block: make(chan struct{}), blockStarted: make(chan struct{}, 1)}
	h := newHarness(t, f)
	var release sync.Once
	t.Cleanup(func() { release.Do(func() { close(f.block) }) })
	first, _ := h.send("playback.open", h.openPayload(0, "blocked", time.Second, true))
	h.ack(first, "ACCEPTED")
	select {
	case <-f.blockStarted:
	case <-time.After(time.Second):
		t.Fatal("blocked reader did not start")
	}
	second, _ := h.send("playback.seek", map[string]any{"expectedGeneration": 1, "positionAt": stamp(f.base.Add(2 * time.Second)), "play": true})
	h.ack(second, "ACCEPTED")
	third, _ := h.send("playback.seek", map[string]any{"expectedGeneration": 2, "positionAt": stamp(f.base.Add(3 * time.Second)), "play": false})
	h.ack(third, "ACCEPTED")
	h.ack(first, "SUPERSEDED")
	h.ack(second, "SUPERSEDED")
	// 原 I/O 仍被阻塞，任何新增 Open 都说明取消被误认为清理完成。
	// 测试在解除阻塞前观察，因此不依赖短暂并发恰好被采样到。
	if f.opens.Load() != 1 {
		t.Fatal("new reader started before old cleanup")
	}
	release.Do(func() { close(f.block) })
	final := h.ack(third, "COMPLETED")
	starts, _ := h.transport.counts()
	if final.Payload.Generation != 3 || final.Payload.State.Phase != "paused" || starts != 0 || f.maximum.Load() > 1 || f.opens.Load() != 2 {
		t.Fatal("stale open published after latest paused seek")
	}
}

// TestPausedRecordingRemoval 验证暂停不能用缓存绕过循环删除。
// 先以暂停状态打开真实作用域，不创建视频轨道。
// 暂停完成后源被标记为已删除，模拟卡上循环淘汰。
// 恢复必须重新调用 Open，不得重用旧缓存或 FD。
// 失败应体现为已选片失效，而非新录像播放成功。
// 错误状态的 SID 必须为空，避免客户端显示旧画面。
// 用例退出仍等待控制器释放全部对象。
func TestPausedRecordingRemoval(t *testing.T) {
	h := newHarness(t, nil)
	id, _ := h.send("playback.open", h.openPayload(0, "recording", time.Second, false))
	h.ack(id, "COMPLETED")
	h.source.removed.Store(true)
	id, _ = h.send("playback.resume", map[string]any{"expectedGeneration": 1})
	r := h.ack(id, "RECORDING_REMOVED")
	if r.Payload.State.Phase != "error" || r.Payload.State.VideoTrackSID != nil {
		t.Fatal("deleted paused recording resumed")
	}
}

// TestProtocolRejectsWrongIdentityAndChangedRetry 验证数据不能靠自报身份授权。
// 原 reqId 改包拒绝后，合法原包仍重放其原最终结果。
// 第一条包正文自称正确观看者，但 SDK 来源身份是其他用户。
// 拒绝身份时必须没有磁盘打开，不能只在发布阶段拦截。
// 随后正常暂停打开建立可重放的最终结果。
// 同 reqId 改位置与播放意图应拒绝，不能替换原缓存。
// 再发原包仍必须得到同一结果，防止错误 ACK 污染幂等记录。
// 未授权音频与不支持倍速各自返回明确错误。
// seek 的 null 布尔不能被当成默认继续播放。
// 全部拒绝路径都不能增加源打开次数。
func TestProtocolRejectsWrongIdentityAndChangedRetry(t *testing.T) {
	h := newHarness(t, nil)
	raw := makeRequest(t, "unauthorized", "playback.open", 1, h.openPayload(0, "recording", time.Second, true))
	h.control.Request("viewer:999:ps-test", Topic, raw)
	if h.source.opens.Load() != 0 {
		t.Fatal("unauthorized viewer opened recording")
	}
	id, raw := h.send("playback.open", h.openPayload(0, "recording", time.Second, false))
	original := h.ack(id, "COMPLETED")
	var changed map[string]any
	_ = json.Unmarshal(raw, &changed)
	changed["payload"] = h.openPayload(0, "recording", 2*time.Second, true)
	modified, _ := json.Marshal(changed)
	h.control.Request("viewer:123:ps-test", Topic, modified)
	h.ack(id, "BAD_PAYLOAD")
	h.control.Request("viewer:123:ps-test", Topic, raw)
	// 改包拒绝使用独立错误响应，不能覆盖受保护的原缓存。
	// 重放原包仍成功证明错误路径没有污染幂等事实。
	if replay := h.ack(id, "COMPLETED"); string(replay.raw) != string(original.raw) {
		t.Fatal("changed retry replaced original result")
	}
	id, _ = h.send("playback.open", map[string]any{"expectedGeneration": 1, "recordingId": "recording", "positionAt": stamp(h.source.base), "audioEnabled": true})
	h.ack(id, "AUDIO_NOT_ALLOWED")
	id, _ = h.send("playback.open", map[string]any{"expectedGeneration": 1, "recordingId": "recording", "positionAt": stamp(h.source.base), "rate": 2})
	h.ack(id, "RATE_UNSUPPORTED")
	id, _ = h.send("playback.seek", map[string]any{"expectedGeneration": 1, "positionAt": stamp(h.source.base), "play": nil})
	h.ack(id, "BAD_PAYLOAD")
	// 未支持选项必须在磁盘执行前被拒绝。
	// 错误参数不得导致额外读取、录像引用或轨道创建。
	if h.source.opens.Load() != 1 {
		t.Fatal("rejected control caused disk reads")
	}
}

// TestResultBudgetKeepsSequenceWatermark 验证缓存饱和不淘汰保护中的结果。
// 缓存到期后旧序号仍不能重新获得执行资格。
// 本用例只执行纯状态查询，不启动 Run 或工作者。
// 每次消费输出，避免把测试自己的队列积压误判成缓存限制。
// 超过结果容量后必须出现 BUSY，而不是提前淘汰六十秒内结果。
// 首条缓存存在性证明保护期没有因新请求被破坏。
// 随后显式推进缓存保留时间，模拟到期可回收状态。
// 原请求再次到达只能被序号水位拒绝。
// 测试没有依赖缓存恰好可容纳多少条平均长度报文。
// 所有路径的磁盘打开计数应保持为零。
func TestResultBudgetKeepsSequenceWatermark(t *testing.T) {
	f := &sourceFactory{base: time.Now().UTC().Truncate(time.Second)}
	c, err := New(Options{DeviceID: "fixture", SessionID: "ps-test", ViewerIdentity: "viewer:123:ps-test", StorageID: "sd0", ActiveUntil: time.Now().Add(time.Minute), Open: f.open, Transport: &memoryTransport{}})
	if err != nil {
		t.Fatal(err)
	}
	first := makeRequest(t, "budget-1", "playback.state.get", 1, map[string]any{})
	busy := false
	for n := 1; n <= 80; n++ {
		b := makeRequest(t, fmt.Sprintf("budget-%d", n), "playback.state.get", uint64(n), map[string]any{})
		c.handle(b)
		packet := <-c.out
		var r response
		_ = json.Unmarshal(packet.body, &r)
		busy = busy || r.Payload.Code == "BUSY"
	}
	// 容量上限不以平均 ACK 长度估算，任一预算触顶都要拒绝。
	// 在保护期内仍能找到最初结果，说明没有以淘汰旧事实换取接纳。
	if !busy || len(c.cache) > 128 || c.cache["budget-1"] == nil {
		t.Fatal("result budget or retention not enforced")
	}
	for _, entry := range c.cache {
		// 模拟保留期结束只调整测试时钟事实，不修改发送者序号水位。
		// 这样旧请求再次到达时必须经全会话门禁拒绝。
		entry.final = time.Now().Add(-61 * time.Second)
	}
	c.handle(makeRequest(t, "fresh", "playback.state.get", 81, map[string]any{}))
	<-c.out
	c.handle(first)
	var r response
	_ = json.Unmarshal((<-c.out).body, &r)
	// 缓存删除只影响能否重放原结果，不能恢复执行旧动作的资格。
	// 此时没有读取器打开，用副作用计数约束安全边界。
	if r.Payload.Code != "STALE_SEQ" || f.opens.Load() != 0 {
		t.Fatal("cache eviction revived stale request")
	}
}

// TestNewRejectsUnboundScope 验证不同通道或未绑定身份不能静默播放通道零。
// 此测试不依赖 Token 内容猜权限，也不创建网络连接。
// 测试构造阶段就拒绝非十进制用户身份。
// 不能因为房间后缀正确就授予任意 viewer 前缀控制权。
// 输入无有效授权对象时不会创建发送者或媒体协程。
// 这里只验证作用域结构，JWT 签名不由设备模拟。
func TestNewRejectsUnboundScope(t *testing.T) {
	_, err := New(Options{DeviceID: "fixture", SessionID: "ps-test", ViewerIdentity: "viewer:abc:ps-test", StorageID: "sd0", ActiveUntil: time.Now().Add(time.Minute), Open: func(context.Context, string, time.Time, time.Time) (Reader, error) { return nil, errors.New("unused") }, Transport: &memoryTransport{}})
	if err == nil {
		t.Fatal("non-decimal viewer identity accepted")
	}
}

// TestPauseKeepsSentCursorWithoutReopening 验证普通暂停不会向 IDR 回退。
// 让设备先发送多个增量帧，避免首帧暂停恰好掩盖时间轴错误。
// 读取当前状态后暂停，暂停游标只能保持或略向前，不能回到 GOP 起点。
// 暂停本身不得再次 Open，来源已删除也不影响停止发送的能力。
// 下一次 resume 才重新验证来源并向下对齐可解码 IDR。
// 此场景还约束游标使用最后发送帧起点，避免落入 GOP 尾部缺口。
// 普通暂停是撤销发送，不应变成可能因卡故障失败的新一次定位。
// 测试在取状态之后标记删除，专门区分停止资源与重新验证资源。
// 暂停返回后观察到的游标可以略晚于查询快照，但不得早于它。
// 最后一帧的起点属于可播范围，样本结束边界可能恰好位于缺口。
// 这同时覆盖 UI 冻结位置与下一次恢复起点两个不同需求。
// 读取器计数约束可发现表面状态正确但后台重新打开的实现。
func TestPauseKeepsSentCursorWithoutReopening(t *testing.T) {
	h := newHarness(t, nil)
	id, _ := h.send("playback.open", h.openPayload(0, "recording", 1500*time.Millisecond, true))
	h.ack(id, "COMPLETED")
	deadline := time.Now().Add(time.Second)
	for {
		_, frames := h.transport.counts()
		if frames >= 6 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("test stream did not advance")
		}
		time.Sleep(5 * time.Millisecond)
	}
	id, _ = h.send("playback.state.get", map[string]any{})
	before := h.ack(id, "COMPLETED")
	cursor, err := parseAt(*before.Payload.State.PositionAt)
	if err != nil || !cursor.After(h.source.base.Add(time.Second)) {
		t.Fatal("test did not reach an incremental frame")
	}
	// 现在模拟来源失效，停止已有发送仍然必须成功，不应重新打开文件。
	h.source.removed.Store(true)
	id, _ = h.send("playback.pause", map[string]any{"expectedGeneration": 1})
	paused := h.ack(id, "COMPLETED")
	actual, err := parseAt(*paused.Payload.State.PositionAt)
	if err != nil || actual.Before(cursor) || h.source.opens.Load() != 1 || paused.Payload.State.Phase != "paused" {
		t.Fatal("pause rewound cursor or reopened storage")
	}
	// 恢复再次验证，不能因为暂停已经成功就继续使用旧缓存。
	id, _ = h.send("playback.resume", map[string]any{"expectedGeneration": 2})
	h.ack(id, "RECORDING_REMOVED")
}

// TestOldCleanupFailureCannotLaunchNewReader 验证代次过滤不隐藏旧清理错误。
// 已播放旧轨道后请求新定位，再模拟旧轨道取消发布失败。
// 此时新定位不能继续打开文件，整个控制会话必须退出。
// 错误只用于测试资源边界，不注入真实 SDK 或硬件故障。
// 清理失败发生在已最终确认的旧 open，不应改写其历史成功 ACK。
// 新的 seek 则没有获得可用读取器，必须失败并释放控制房间。
// 不能因为旧动作已过时代次就忽略取消发布的实际错误。
// 等待整个 Run 返回后再断言资源，避免只看中间 error 状态。
// 读源打开次数保持一是本用例的关键副作用约束。
// 测试结束仍经过统一 harness 清理，不吞掉未结束后台。
func TestOldCleanupFailureCannotLaunchNewReader(t *testing.T) {
	h := newHarness(t, nil)
	id, _ := h.send("playback.open", h.openPayload(0, "recording", time.Second, true))
	h.ack(id, "COMPLETED")
	h.transport.failStop.Store(true)
	h.send("playback.seek", map[string]any{"expectedGeneration": 1, "positionAt": stamp(h.source.base.Add(3 * time.Second)), "play": true})
	select {
	case err := <-h.done:
		if err == nil {
			t.Fatal("cleanup failure did not fail session")
		}
	case <-time.After(time.Second):
		t.Fatal("cleanup failure did not close session")
	}
	// done 与所有工作者退出建立同步，直接查看最终状态不会产生数据竞争。
	if h.source.opens.Load() != 1 || h.source.active.Load() != 0 || h.control.state.Phase != "closing" {
		t.Fatal("new reader started after failed cleanup")
	}
}
