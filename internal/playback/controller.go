// 控制循环与读取工作者分离，SDK 回调不能执行 TF 卡或网络操作。
// 代次、序号、幂等结果和状态由单一 Run 循环拥有，不以 goroutine 完成顺序决定意图。
package playback

import (
	"context"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"strings"
	"sync"
	"sync/atomic"
	"time"
	"unicode/utf8"
)

// input 在复制前完成长度及真实发送者门禁，最多排队十六条。
// 消息来源已经由 Request 与冻结的 viewerIdentity 比较。
// 队列中只保存一份最长 4096 字节的独立正文。
// 队列不持有 SDK 缓冲，回调返回后原字节可以立即释放。
// 输入拥塞由外层取消会话，不能再派生并发解析任务。
type input struct{ body []byte }

// output 由唯一发送者交付 SDK，控制可靠发送，进度允许丢弃。
// 可靠报文与进度共用有界发送队列，发送错误终止会话。
// body 已完成 JSON 编码，发送者不再访问状态机成员。
// 读取工作者不得绕过该队列直接发布控制消息。
// 可靠消息满额不能静默丢弃，进度满额则允许合并丢帧。
type output struct {
	body     []byte
	reliable bool
}

// cached 不保存媒体，最终结果在保留期内不能被新操作挤掉。
// hash 只检测同一 reqId 改包，不作为授权凭据使用。
// ack 保留设备原序号与时间，重试不能产生新动作身份。
// final 为零表示动作尚在准备，不能被保留期清理删除。
// 缓存只由控制循环操作，不需要与 SDK 回调共享锁。
type cached struct {
	hash  [32]byte
	ack   []byte
	final time.Time
}

// selection 是已接受的最新播放意图，取消旧任务不修改它。
// id 是逻辑录像身份，物理文件查找仍在读取器内部执行。
// at 表示请求起点，最终状态另返回实际可解码 IDR。
// end 为零时由真实文件事实确定，不能用当前时间猜测。
// play=false 只准备定位信息，不发布轨道或持有文件。
// gap 控制逻辑录像内部缺口，不允许切换其他副本。
type selection struct {
	id      string
	at, end time.Time
	play    bool
	audio   bool
	gap     string
}

// operation 与一个已接纳控制请求绑定，直到其工作者完全清理。
// completed 仅表示最终 ACK 已产生，不代表读取器可以提前复用。
// req 保存原接单信封，最终 ACK 始终关联同一 reqId。
// gen 在接单时固定，其他操作完成后也不能改写它。
// cancel 仅在工作者启动后设置，控制循环不直接关闭读取器。
// done 在目录和轨道清理后关闭，与结果消息投递分开。
// deadline 从接单时开始，不为等待旧任务另加五秒。
// completed 防止首帧成功后又返回失败的重复最终 ACK。
// timedOut 防止超时取消之后的迟到 ready 反转失败结果。
type operation struct {
	// initial 由 MQTT 建会触发，结果通过设备状态发送，未接收 data 请求。
	initial             bool
	acceptedAt          time.Time // 控制循环接纳时的单调时钟，供准备工作者计算排队耗时。
	req                 request
	gen                 uint64
	target              selection
	kind                string
	cancel              context.CancelFunc
	done                chan struct{}
	deadline            time.Time
	completed, timedOut bool
}

// Controller 的运行态仅供 Run 使用；Request 只操作固定输入队列。
// 生命周期由调用者上下文与服务器冻结的 activeUntil 共同约束。
// options 在 New 后不可变，包含 Core 已冻结的身份与范围。
// in 只由 Request 写入，SDK 回调不能访问下列运行态。
// out 只由控制循环写入，网络发送使用独立单工作者。
// results 只包含元数据，不在事件队列复制视频载荷。
// fatal 是单槽故障通知，重复错误不会消耗额外队列。
// started 阻止同一对象同时运行两个状态循环。
// state 是最新设备事实，不能被异步任务直接修改。
// cache 与 watermark 分别承担短期重放和整个会话的乱序门禁。
// active 在清理确认前一直占有唯一读取执行器。
// pending 只保存最新意图，覆盖它必须先最终收口旧请求。
// desired 与实际发送状态分开，准备阶段也能处理下一次拖动。
// lastSeen 只由新有效请求更新，原包重投不能无限续期。
type Controller struct {
	// lastRejectedLog 只由控制循环更新，限制坏包诊断输出频率。
	lastRejectedLog        time.Time
	options                Options
	in                     chan input
	out                    chan output
	results                chan workerEvent
	fatal                  chan error
	started                atomic.Bool
	state                  State
	cache                  map[string]*cached
	watermark, sequence    uint64
	active, pending        *operation
	desired                selection
	lastSeen, lastProgress time.Time
	ctx                    context.Context
	// 首份状态交给可靠 data 通道后开放初始代次。发送者关闭通道，读取者只等待。
	initialPublish chan struct{}
}

// New 不打开文件、不入房，创建后即可安全接纳回调入队。
// 当前执行器只支持真实存储 sd0、通道零，其他资源必须明确拒绝。
// 调用者必须先完成平台授权与回放凭据校验。
// 构造只分配固定队列，不建立网络或触碰介质。
// 首版拒绝非 sd0 或非零通道，避免假装支持其他源。
// 会话身份使用字符数上限，整包仍另受字节预算限制。
// 观看者必须同时包含十进制用户标识与当前会话后缀。
// 数字用户标识按文本处理，避免浮点精度改变真实身份。
// 同一会话可以选其他逻辑录像，但不能修改这里的资源范围。
// 构造失败的对象没有任何后台任务需要回收。
func New(o Options) (*Controller, error) {
	prefix, suffix := "viewer:", ":"+o.SessionID
	if o.Open == nil || o.Transport == nil || o.StorageID != "sd0" || o.Channel != 0 || o.DeviceID == "" || len(o.DeviceID) > 256 || utf8.RuneCountInString(o.SessionID) < 1 || utf8.RuneCountInString(o.SessionID) > 80 || !o.ActiveUntil.After(time.Now()) || len(o.ViewerIdentity) > 256 || !strings.HasPrefix(o.ViewerIdentity, prefix) || !strings.HasSuffix(o.ViewerIdentity, suffix) {
		return nil, errors.New("invalid playback session scope")
	}
	user := strings.TrimSuffix(strings.TrimPrefix(o.ViewerIdentity, prefix), suffix)
	if len(user) < 1 || len(user) > 20 {
		return nil, errors.New("invalid playback viewer identity")
	}
	for _, ch := range user {
		if ch < '0' || ch > '9' {
			return nil, errors.New("invalid playback viewer identity")
		}
	}
	if o.Initial != (InitialPlayback{}) && !o.Initial.Valid() {
		return nil, errors.New("invalid initial playback target")
	}
	return &Controller{options: o, in: make(chan input, 16), out: make(chan output, 32), results: make(chan workerEvent, 4), fatal: make(chan error, 1), cache: make(map[string]*cached), initialPublish: make(chan struct{}),
		state: State{Phase: "idle", Source: "local", StorageID: o.StorageID, Channel: o.Channel, Rate: 1, GapPolicy: "skip"}}, nil
}

// Request 可由 SDK 回调调用；非法来源直接丢弃，不复制或解析正文。
// 合法发送者把输入队列塞满时返回 false，调用方结束观看以收口资源。
// 该方法可以与 Run 并发，唯一写入目标是有界通道。
// 在分配副本前检查来源、topic 及长度，拒绝包不消耗队列。
// 返回 true 也可能是安全丢弃，不表示业务接受。
// 只有可信来源的队列拥塞返回 false，由观看所有者关闭连接。
// 正文所有权通过复制转移，后续解析不依赖 SDK 回调寿命。
func (c *Controller) Request(sender, topic string, body []byte) bool {
	if sender != c.options.ViewerIdentity || topic != Topic || len(body) == 0 || len(body) > MaxPacket {
		return true
	}
	select {
	case c.in <- input{append([]byte(nil), body...)}:
		return true
	default:
		return false
	}
}

// emit 不在状态循环等待网络；可靠队列溢出使会话失败，不无限保留回执。
// 控制循环不能因 reliable 的网络等待停止接收暂停请求。
// 每个输出都必须包含完整、可独立解析的协议 JSON。
// 大于预算通常说明本地编码约束失效，应收口而非截断。
// 可丢进度不重试，可靠 ACK 丢失由原请求幂等重投处理。
// 队列故障通过 fatal 交给 Run，不在此重入资源清理。
func (c *Controller) emit(body []byte, reliable bool) {
	if len(body) > MaxPacket {
		c.fail(errors.New("playback output exceeds packet budget"))
		return
	}
	select {
	case c.out <- output{body, reliable}:
	default:
		if reliable {
			c.fail(errors.New("playback reliable output queue full"))
		}
	}
}

// fail 只投递一次轻量故障，允许发送者或回调通知 Run 收口。
// 故障通知不阻塞当前调用者，也不为每个错误创建协程。
// 重复故障不覆盖已经排队的首个原因。
// 真正断房及等待工作者均由 Run 的统一退出路径完成。
func (c *Controller) fail(err error) {
	select {
	case c.fatal <- err:
	default:
	}
}

// message 统一生成设备序号，旧缓存重发保留原来的整包与序号。
// ACK 自身 reqId 与原操作 ackOf 分开，状态不含 Token 或路径。
// 新 ACK、状态和进度共享设备方向的单调序号。
// ACK 的 reqId 是消息本身编号，ackOf 才是操作关联。
// 序号不允许超出 JavaScript 安全整数，不能截断后继续。
// 信封 ts 使用 Unix 秒，历史时间只在 payload 中使用 ISO。
// 这里不发送 expiresAt，设备响应没有再次接单的含义。
// JSON 编码失败不能返回伪造的成功报文。
func (c *Controller) message(kind, ackOf string, payload any) []byte {
	c.sequence++
	if c.sequence > MaxInteger {
		c.fail(errors.New("playback sequence exhausted"))
		return nil
	}
	packet := map[string]any{"schemaVersion": 1, "topic": Topic, "type": kind, "reqId": fmt.Sprintf("pb-%x", c.sequence), "sessionId": c.options.SessionID, "deviceId": c.options.DeviceID, "source": "device", "target": "viewer", "seq": c.sequence, "ts": float64(time.Now().UnixMicro()) / 1e6, "payload": payload}
	if ackOf != "" {
		packet["ackOf"] = ackOf
	}
	data, err := json.Marshal(packet)
	if err != nil {
		c.fail(errors.New("cannot encode playback result"))
		return nil
	}
	return data
}

// reply 的 generation 标记原操作，附带 state 始终为发送时当前完整快照。
// 状态使用当前值拷贝编码，不保存可变状态指针到缓存。
// 被取代动作的 generation 可能低于附带 state 的代次。
// 客户端仍须按 ackOf 收口动作，不能用动作代次回滚界面。
// 只在 state.get 返回能力，普通 ACK 不扩展成索引查询。
// audio 描述当前设备的回放解码能力；audioAllowed 来自本次平台授权。
// 最终缓存时间从实际结果产生时计，不从请求首次到达时计。
func (c *Controller) reply(r request, ok bool, code string, generation uint64, capabilities bool) {
	payload := map[string]any{"ok": ok, "code": code, "generation": generation, "state": c.state}
	if capabilities {
		payload["capabilities"] = c.capabilities()
	}
	// 入队和真正 SDK 发送分别记录，避免把本地编码当作客户端已经收到。
	c.traceAck(r, ok, code, generation)
	data := c.message("ack", r.ID, payload)
	// 缓存保存同一操作的最新阶段，而不是把 ACCEPTED 与 COMPLETED 当两次动作。
	// 重投读到最新阶段时仍保留当时生成的设备序号。
	if entry := c.cache[r.ID]; entry != nil {
		entry.ack = data
		if code != "ACCEPTED" {
			entry.final = time.Now()
		}
	}
	c.emit(data, true)
}

// capabilities 返回主动状态与查询回执共用的能力和本会话音频授权。
func (c *Controller) capabilities() map[string]any {
	return map[string]any{"video": true, "audio": c.options.OpenAudio != nil, "audioAllowed": c.options.AudioAllowed, "rates": []int{1}, "seekPrecision": "keyframe"}
}

// changed 可靠上报完整实际状态，不依赖客户端高频轮询。
// 此消息是当前设备快照，不需要客户端再对状态做 ACK。
// 发送顺序与其他设备消息统一分配 seq，不能另开计数器。
// 状态中没有文件偏移、路径、JWT 或原始媒体内容。
func (c *Controller) changed() {
	// 完整状态变化记录一次，逐帧进度不刷控制日志。
	c.traceState()
	c.emit(c.message("playback.state", "", map[string]any{"state": c.state}), true)
}

// finish 为尚未最终收口的动作生成恰好一次最终 ACK。
// 已完成 open 在下一次暂停时保持原 COMPLETED，不改为 SUPERSEDED。
// 只有仍未完成的准备动作才需要失败或取代终态。
// 先标记 completed 再编码，避免清理事件重复收口同一操作。
// 此函数不释放资源，读取器仍由 active 对应工作者拥有。
func (c *Controller) finish(o *operation, ok bool, code string) {
	if o == nil || o.completed {
		return
	}
	o.completed = true
	if !o.initial {
		c.reply(o.req, ok, code, o.gen, false)
	}
}

// errPlaybackAuthorizationExpired 是有效期主动结束整个观看时的固定诊断。
var errPlaybackAuthorizationExpired = errors.New("playback authorization expired")

// Run 启动一个发送者和最多一个读取工作者，取消先断房再等待清理。
// 即使底层文件系统调用迟迟未返回，函数也不提前释放设备观看槽。
// 同一对象只可运行一次，关闭后重连必须创建新会话对象。
// 发送者和读取器都使用本次上下文，不依赖全局后台 context。
// 退出先取消，再撤销代次门禁，禁止清理期间继续出帧。
// 断房用于解除 SDK 阻塞，不把 context 取消当成已经清理。
// 只有当前读取器 done 后才返回，让上层继续保留观看槽。
// pending 没有取得资源，不需要等待不存在的工作者。
// activeUntil 在启动时转换为单调计时，心跳不能延长它。
// 存活检查与动作准备预算分开，暂停时仍须收到客户端 ping。
// 超时准备保留 error 状态，迟到成功由 timedOut 过滤。
// 旧任务清理超时则关闭整个会话，不继续处理待选录像。
func (c *Controller) Run(parent context.Context) error {
	if !c.started.CompareAndSwap(false, true) {
		return errors.New("playback controller already used")
	}
	ctx, cancel := context.WithDeadlineCause(parent, c.options.ActiveUntil, errPlaybackAuthorizationExpired)
	c.ctx = ctx
	var sends sync.WaitGroup
	defer func() {
		cancel()
		c.options.Transport.Invalidate(MaxInteger)
		if c.active != nil {
			c.active.cancel()
		}
		_ = c.options.Transport.Close()
		if c.active != nil {
			<-c.active.done
		}
		sends.Wait()
	}()
	if initial := c.options.Initial; initial != (InitialPlayback{}) {
		target, _ := openingSelection(initial.RecordingID, initial.PositionAt)
		c.accept(request{Type: "playback.open"}, target, time.Now(), true)
	}
	// 允许初始读取与入房重叠；收到的控制包和读取结果在就绪前留在有界队列。
	startAfterState := c.options.Ready != nil
	if startAfterState {
		select {
		case <-ctx.Done():
			return context.Cause(ctx)
		case <-c.options.Ready:
		}
		if ctx.Err() != nil {
			return context.Cause(ctx)
		}
		c.traceState()
		c.emit(c.message("playback.state", "", map[string]any{
			"generation": c.state.Generation, "state": c.state, "capabilities": c.capabilities(),
		}), true)
	} else {
		close(c.initialPublish)
	}
	c.lastSeen = time.Now()
	sends.Add(1)
	go func() {
		defer sends.Done()
		for {
			select {
			case <-ctx.Done():
				return
			case p := <-c.out:
				err := c.options.Transport.Send(ctx, p.body, p.reliable)
				// 发送者只读取自己的编码副本，不跨线程读取 actor 状态。
				c.traceOutput(p.body, p.reliable, err)
				if err != nil {
					c.fail(err)
					return
				}
				// 可靠通道完成首份快照的发送后，才解除冷启动媒体发布门禁。
				if startAfterState {
					close(c.initialPublish)
					startAfterState = false
				}
			}
		}
	}()
	tick := time.NewTicker(100 * time.Millisecond)
	defer tick.Stop()
	for {
		select {
		case <-ctx.Done():
			return context.Cause(ctx)
		case err := <-c.fatal:
			return err
		case p := <-c.in:
			c.handle(p.body)
		case e := <-c.results:
			c.workerResult(e)
		case now := <-tick.C:
			if now.Sub(c.lastSeen) > 30*time.Second {
				return errors.New("playback viewer heartbeat expired")
			}
			// 新动作等待旧读取器清理也共用五秒期限，不能不停追加等待预算。
			// 这里通常是旧读取或 SDK 清理未完成，不应把等待时间归到下一次打开。
			// 终止观看后仍会等待真实清理，调用方不能提前释放容量。
			if c.pending != nil && now.After(c.pending.deadline) {
				c.state.Phase, c.state.ErrorCode = "closing", "CLEANUP_TIMEOUT"
				c.finish(c.pending, false, "CLEANUP_TIMEOUT")
				c.pending = nil
				c.changed()
				return errors.New("playback reader cleanup timed out")
			}
			// prepare 超时先撤销目标，底层读取晚返回也不能转成 COMPLETED。
			// active 继续保留到 done，避免 context 超时制造第二个并发读取器。
			if c.active != nil && !c.active.initial && !c.active.completed && now.After(c.active.deadline) {
				c.active.timedOut = true
				c.active.cancel()
				c.state.Phase, c.state.ErrorCode = "error", "PREPARE_TIMEOUT"
				c.finish(c.active, false, "PREPARE_TIMEOUT")
				c.changed()
			}
		}
	}
}

// handle 先验证可信会话，再做幂等、序号和有效期；不会触碰磁盘。
// 所有业务参数检查都在控制循环执行，真正文件解析在 work。
// 只有已经绑定的真实发送者才能把正文排到这里。
// 合法身份仍需核对正文设备、会话、来源和目标，防止串会话。
// 原包重投优先于有效期检查，缓存响应不重新执行过期动作。
// 同 ID 改包不能改写原缓存，正确原包随后仍可重放。
// 新请求序号水位在整个会话保留，缓存过期不恢复执行资格。
// 有效期既限制报文自报时长，也限制相对设备当前时间的未来范围。
// 缓存清理只删除已最终完成且满六十秒的记录。
// 新动作接纳时预留最终整包空间，避免执行后没有地方保存结果。
// null 与缺字段分开拒绝，不把显式空布尔解释成默认许可。
// 只读请求不会启动读取器，也不会递增媒体代次。
// 业务拒绝不改变当前媒体意图，只有接受新意图才取消旧任务。
// 新代次先清空旧 SID，再发送旧请求的最终收口消息。
// 旧 active 取消不等于已经退出，最新意图先放 pending。
// 拖动覆盖 pending 时，也必须为被取代的请求保留最终 ACK。
func (c *Controller) handle(body []byte) {
	var wire struct {
		request
		Payload json.RawMessage `json:"payload"`
	}
	if !utf8.Valid(body) || json.Unmarshal(body, &wire) != nil {
		c.traceRejected("malformed_json", len(body))
		return
	}
	r := wire.request
	r.Payload = wire.Payload
	if r.ID == "" || len(r.ID) > 39 || r.Device != c.options.DeviceID || r.Session != c.options.SessionID || r.Source != "viewer" || r.Target != "device" {
		c.traceRejected(c.bindingDiagnostic(r), len(body))
		return
	}
	// SDK 已验证发送者；此处记录经过会话门禁后的请求关联。
	c.traceInput(r)
	hash := sha256.Sum256(body)
	// 幂等命中不能刷新 lastSeen，否则断开的客户端可用旧包保留房间。
	// 缓存结果携带旧 seq，客户端应完成请求但不得回滚更新的状态。
	if old := c.cache[r.ID]; old != nil {
		if old.hash != hash {
			// 改包不能覆写同一身份的旧结果；失败 ACK 也不加入其缓存。
			data := c.message("ack", r.ID, map[string]any{"ok": false, "code": "BAD_PAYLOAD", "generation": c.state.Generation, "state": c.state})
			c.emit(data, true)
		} else {
			// 原包重投只重发已存结果，单独记录以识别客户端等待超时。
			c.log().Info("playback control replay", "req_id", r.ID, "type", diagnosticType(r.Type))
			c.emit(old.ack, true)
		}
		return
	}
	if r.Schema != 1 || r.Topic != Topic {
		c.reply(r, false, "UNSUPPORTED_VERSION", c.state.Generation, false)
		return
	}
	if r.Seq == 0 || r.Seq > MaxInteger || r.Seq <= c.watermark {
		c.reply(r, false, "STALE_SEQ", c.state.Generation, false)
		return
	}
	c.watermark = r.Seq
	now := time.Now()
	seconds := float64(now.UnixMicro()) / 1e6
	if reason := requestTimeError(r, seconds, float64(c.options.ActiveUntil.UnixMicro())/1e6); reason != "" {
		// 单个 EXPIRED 不能区分真实过期、客户端时钟超前和越过授权；只记录时差与分类。
		c.log().Warn("playback request time rejected", "req_id", r.ID, "reason", reason, "ttl_s", r.Expires-r.TS, "ahead_s", r.TS-seconds, "remaining_s", r.Expires-seconds)
		c.reply(r, false, "EXPIRED", c.state.Generation, false)
		return
	}
	// 为整条最终 ACK 预留完整包预算，保护保留期而不依赖平均小报文。
	for id, entry := range c.cache {
		if !entry.final.IsZero() && now.Sub(entry.final) >= 60*time.Second {
			delete(c.cache, id)
		}
	}
	// 固定预留同时覆盖最长结果和缓存键摘要，保证执行后能保存最终阶段。
	// 字节预算可以先于条数上限触顶，不能为接新动作逐出保护中的结果。
	if len(c.cache) >= 128 || (len(c.cache)+1)*(MaxPacket+128) > 256*1024 {
		c.reply(r, false, "BUSY", c.state.Generation, false)
		return
	}
	c.cache[r.ID] = &cached{hash: hash}
	var p params
	var fields map[string]json.RawMessage
	// 载荷必须为对象；空值、数组和尾随 JSON 不能部分解析后继续。
	// 未知可选字段可以忽略，但不能据此推断存在必填字段。
	if len(r.Payload) == 0 || json.Unmarshal(r.Payload, &p) != nil || json.Unmarshal(r.Payload, &fields) != nil || fields == nil {
		c.reply(r, false, "BAD_PAYLOAD", c.state.Generation, false)
		return
	}
	for _, name := range []string{"expectedGeneration", "recordingId", "positionAt", "endAt", "play", "rate", "audioEnabled", "gapPolicy"} {
		if raw, ok := fields[name]; ok && string(raw) == "null" {
			c.reply(r, false, "BAD_PAYLOAD", c.state.Generation, false)
			return
		}
	}
	// 心跳和状态查询不会触碰卡，暂停期间也能及时响应。
	// 只有新的有效请求续存活，缓存命中在这个分支之前已经返回。
	if r.Type == "playback.state.get" || r.Type == "playback.ping" {
		c.lastSeen = now
		c.reply(r, true, "COMPLETED", c.state.Generation, r.Type == "playback.state.get")
		return
	}
	switch r.Type {
	case "playback.open", "playback.seek", "playback.pause", "playback.resume", "playback.stop":
	default:
		c.reply(r, false, "UNSUPPORTED_TYPE", c.state.Generation, false)
		return
	}
	// 发送序号只约束请求先后，expectedGeneration 另外约束它针对的媒体事实。
	// 两层门禁分别保留，不能用收到较晚的包推断其意图更新。
	if p.Generation == nil || *p.Generation > MaxInteger {
		c.reply(r, false, "BAD_PAYLOAD", c.state.Generation, false)
		return
	}
	// 客户端需要先读取新状态，再以新身份决定是否仍执行拖动。
	// 不能在重投原包时修改 expectedGeneration，否则会改变操作含义。
	if *p.Generation != c.state.Generation {
		c.reply(r, false, "STALE_GENERATION", c.state.Generation, false)
		return
	}
	target, code := c.target(r.Type, p)
	if code != "" {
		c.reply(r, false, code, c.state.Generation, false)
		return
	}
	c.lastSeen = now
	// 已满足的暂停、恢复和停止不重建代次，不重复产生媒体副作用。
	if r.Type == "playback.pause" && c.state.Phase == "paused" || r.Type == "playback.resume" && c.state.Phase == "playing" || r.Type == "playback.stop" && c.state.Phase == "idle" {
		c.reply(r, true, "COMPLETED", c.state.Generation, false)
		return
	}
	// 媒体代次由客户端精确比较，溢出不能回绕后重新承认旧轨道。
	// 拒绝只影响新动作，当前已完成播放事实不会被改写。
	if c.state.Generation == MaxInteger {
		c.reply(r, false, "RESOURCE_LIMIT", c.state.Generation, false)
		return
	}
	c.accept(r, target, now, false)
}

// accept 为控制请求或建会起播分配新代次，同一读取器串行执行选片和替换。
func (c *Controller) accept(r request, target selection, now time.Time, initial bool) {
	c.state.Generation++
	c.options.Transport.Invalidate(c.state.Generation)
	// 任何旧请求的最终 ACK 都不能把旧 SID 标成新的有效代次。
	c.state.Phase = "preparing"
	c.state.VideoTrackSID, c.state.AudioTrackSID = nil, nil
	if c.active != nil {
		c.active.cancel()
	}
	// 最新目标覆盖的是尚未运行的意图，没有需要抢关的文件资源。
	// 旧请求仍须得到最终结果，否则客户端会把被取代误当网络超时。
	oldPending := c.pending
	o := &operation{initial: initial, req: r, gen: c.state.Generation, target: target, kind: r.Type, done: make(chan struct{}), acceptedAt: now, deadline: now.Add(5 * time.Second)}
	c.desired = target
	c.state.Phase, c.state.ErrorCode, c.state.Reason = "preparing", "", ""
	c.state.VideoTrackSID, c.state.AudioTrackSID, c.state.NextAvailableAt = nil, nil, nil
	// 换片清空原窗口与文件音轨事实，不能沿用上一片的已知状态。
	// 读取未完成时 PositionAt 为空，界面不得把请求时间画成已播放游标。
	if r.Type == "playback.open" {
		id := target.id
		c.state.RecordingID = &id
		c.state.RequestedAt, c.state.PositionAt = atPointer(target.at), nil
		c.state.WindowEndAt, c.state.Range, c.state.HasAudio = nil, nil, nil
		c.state.GapPolicy = target.gap
		c.state.AudioEnabled = target.audio
	} else if r.Type == "playback.seek" {
		c.state.RequestedAt = atPointer(target.at)
	}
	// 旧请求的最终回执也附带新意图的完整状态，不能混用旧选片与新代次。
	c.finish(c.active, false, "SUPERSEDED")
	c.finish(oldPending, false, "SUPERSEDED")
	// 建会起播使用主动状态，只有实际收到的 data 请求才需要 ACCEPTED。
	if !initial {
		c.reply(r, true, "ACCEPTED", o.gen, false)
		c.changed()
	}
	c.pending = o
	c.launch()
}

// openingSelection 将冷启动与 data open 的必填参数归一为静音、一倍速起播目标。
func openingSelection(id, at string) (selection, bool) {
	position, err := parseAt(at)
	if length := utf8.RuneCountInString(id); length < 1 || length > 64 || err != nil {
		return selection{}, false
	}
	return selection{id: id, at: position, play: true, gap: "skip"}, true
}

// target 只解析意图，不猜测磁盘是否存在；磁盘失败在受理后的工作者返回。
// 该函数只构造纯值，不能通过访问文件让控制回调阻塞。
// open 的默认选项每次重新建立，不从旧录像继承音频意图。
// 非一倍速或未获授权的历史音频在接单前明确拒绝。
// 目标时间只接受规范 UTC 毫秒，不接受数字型 Unix 时间。
// 窗口结束晚于起点，是否超过录像结束由读取器再验证。
// seek 只改变当前逻辑录像位置，不提供按文件名换片的入口。
// 暂停保存最近成功发送游标，恢复会重新对齐到可解码 IDR。
// 尚未有发送进度时保留原请求位置，不能猜测远端显示帧。
// resume 的适用状态单独约束，不能从失败状态自动继续。
// 返回错误码时不修改 desired，旧播放继续保持既有事实。
func (c *Controller) target(kind string, p params) (selection, string) {
	t := c.desired
	// 停止可以取消仍在准备的打开，不要求先等首帧确认。
	// 真正的资源释放仍需要旧工作者 done，不能只清空 UI 状态。
	if kind == "playback.stop" {
		return selection{}, ""
	}
	if kind == "playback.open" {
		opened, ok := openingSelection(p.RecordingID, p.Position)
		if !ok {
			return t, "BAD_PAYLOAD"
		}
		t = opened
		if p.End != "" {
			end, err := parseAt(p.End)
			if err != nil || !end.After(t.at) {
				return t, "BAD_PAYLOAD"
			}
			t.end = end
		}
		if p.Play != nil {
			t.play = *p.Play
		}
		// 协议保留倍速能力不表示当前板端已经通过非一倍速验证。
		// 只读元数据和既有媒体播放不因这个未支持请求而改变。
		if p.Rate != nil && *p.Rate != 1 {
			return t, "RATE_UNSUPPORTED"
		}
		// 许可不足和执行器未实现分别报告，客户端可主动新开无声请求。
		// 不能静默忽略 true，否则调用方会误认为正在听历史录音。
		if p.Audio != nil && *p.Audio {
			if !c.options.AudioAllowed {
				return t, "AUDIO_NOT_ALLOWED"
			}
			if c.options.OpenAudio == nil {
				return t, "UNSUPPORTED_AUDIO"
			}
			t.audio = true
		}
		// 每次 open 都重建选项，缺省 skip 不是从旧片继承的隐式状态。
		// gapPolicy 只决定后续缺口行为，不能让缺口中的起播请求变合法。
		if p.Gap != "" {
			t.gap = p.Gap
		}
		// 缺口选项受固定枚举约束，不把未知文字当作默认允许。
		// 解析失败不更改当前选择，已有播放保持已确认行为。
		if t.gap != "skip" && t.gap != "stop" {
			return t, "BAD_PAYLOAD"
		}
		return t, ""
	}
	// 没有选片就没有可恢复的历史时间，不能默认打开目录中的最新文件。
	// 选下一段全时录像必须由已有平台索引明确给出 recordingId。
	if t.id == "" {
		return t, "INVALID_STATE"
	}
	switch kind {
	case "playback.seek":
		at, err := parseAt(p.Position)
		if err != nil || p.Play == nil {
			return t, "BAD_PAYLOAD"
		}
		t.at, t.play = at, *p.Play
	case "playback.pause":
		t.play = false
		if c.state.PositionAt != nil {
			t.at, _ = parseAt(*c.state.PositionAt)
		}
	case "playback.resume":
		if c.state.Phase != "paused" && c.state.Phase != "playing" {
			return t, "INVALID_STATE"
		}
		t.play = true
		if c.state.PositionAt != nil {
			t.at, _ = parseAt(*c.state.PositionAt)
		}
	}
	return t, ""
}

// launch 只有在旧读取器已经清理完成后启动最新目标。
// 本方法只由状态循环调用，active 的存在就是并发接纳门禁。
// 取消旧任务不会立即调用这里抢占磁盘或轨道。
// 每个工作者获得独立取消函数，并受整个会话上下文约束。
// pending 移交为 active 后清空，避免一个请求启动两次。
// goroutine 仅承担这一代读取，不会在逐帧路径继续派生任务。
func (c *Controller) launch() {
	// 阻止并发读取的依据是资源所有权，不是当前界面是否显示 playing。
	// 因此旧任务在准备、播放或清理阶段都使用同一门禁。
	if c.active != nil || c.pending == nil {
		return
	}
	o := c.pending
	c.pending = nil
	ctx, cancel := context.WithCancel(c.ctx)
	o.cancel = cancel
	c.active = o
	go c.work(ctx, o)
}

// workerResult 丢弃旧代次的媒体状态，但仍确认其资源完成释放。
// 旧任务返回成功也不能把最新暂停或停止重新变成播放。
// done 先释放唯一执行器的逻辑占用，再决定是否启动最新目标。
// 旧代次正常进度可以丢弃，旧代次清理错误则必须收口会话。
// ready 只是首帧交付 SDK 或暂停定位完成，不是客户端解码完成。
// 停止动作清空整个选片状态，同时保留冻结的存储作用域。
// 文件有音轨的事实与设备是否发送历史音频分别表达。
// 首次实际打开后确定窗口结束，后续 seek 保留该窗口。
// 跨缺口事件不重建代次，同一逻辑录像使用连续的发送时钟。
// 每帧进度只在本地更新，网络上限一秒一条避免放大流量。
// 覆盖区间变化需要完整状态，单纯位置变化只发送进度。
// 迟到的 ready、进度或 EOF 都不能恢复已经超时的新状态。
func (c *Controller) workerResult(e workerEvent) {
	if e.done {
		if c.active == e.op {
			c.active = nil
		}
		// 清理错误即使来自旧代次，也不能被代次过滤掩盖。
		// 先终止最新待处理动作并断房，不在未知资源状态下再打开文件。
		// 清理失效属于资源所有权问题，不受普通代次过期丢弃规则保护。
		// 只有关闭整个传输后才允许由外层重新授权另一次观看。
		if e.err != nil && e.code == "CLEANUP_TIMEOUT" {
			c.state.Phase, c.state.ErrorCode = "closing", "CLEANUP_TIMEOUT"
			c.finish(e.op, false, "CLEANUP_TIMEOUT")
			c.finish(c.pending, false, "CLEANUP_TIMEOUT")
			c.pending = nil
			c.changed()
			c.fail(errors.New("playback media cleanup failed"))
			return
		}
		// 这里只接纳仍有效代次的结束事实，旧 EOF 不能结束刚拖动的新片。
		// 超时失败必须保持失败，不能被迟到的正常结束覆盖。
		if e.op.gen == c.state.Generation && !e.op.timedOut {
			c.state.VideoTrackSID, c.state.AudioTrackSID = nil, nil
			if e.err != nil && !errors.Is(e.err, context.Canceled) {
				c.state.Phase, c.state.ErrorCode = "error", e.code
				if e.code == "NO_AUDIO_TRACK" {
					hasAudio := e.info.HasAudio
					c.state.HasAudio = &hasAudio
				}
				c.finish(e.op, false, e.code)
				c.changed()
			} else if e.reason != "" {
				c.state.Phase, c.state.Reason = "ended", e.reason
				if !e.at.IsZero() {
					c.state.PositionAt = atPointer(e.at)
				}
				c.state.NextAvailableAt = e.next
				c.changed()
			}
		}
		c.launch()
		return
	}
	// 事件投递时可能已经有更新意图；按工作创建时间关联，不能按到达时间接纳。
	// done 已在上面单独处理，丢弃进度不会丢失资源释放信号。
	if e.op.gen != c.state.Generation || e.op.timedOut {
		return
	}
	// ready 来自完成实际恢复点校验的工作者，而非 data 包接收回调。
	// 暂停目标不生成 SID，播放目标必须使用传输器返回的真实 SID。
	if e.ready {
		// 停止只清空选片和媒体状态，当前已授权控制房间仍可打开下一条录像。
		// 房间最终结束由平台 stopPlayback 或会话失效负责。
		if e.op.kind == "playback.stop" {
			c.state = State{Generation: e.op.gen, Phase: "idle", Source: "local", StorageID: c.options.StorageID, Channel: c.options.Channel, Rate: 1, GapPolicy: "skip"}
		} else if e.op.kind == "playback.pause" {
			// 冻结最后实际发送帧的位置，不为暂停重新对齐 IDR。
			// 下一次恢复才重新验证来源并报告真实恢复起点。
			c.state.Phase = "paused"
		} else {
			c.state.Phase = "paused"
			if e.op.target.play {
				c.state.Phase = "playing"
				c.state.VideoTrackSID = &e.sid
				if e.audioSID != "" {
					c.state.AudioTrackSID = &e.audioSID
				}
			}
			c.state.PositionAt, c.state.WindowEndAt = atPointer(e.info.Position), atPointer(e.info.EndAt)
			c.state.Range = rangeValue(e.info.Range)
			audio := e.info.HasAudio
			c.state.HasAudio = &audio
			c.desired.end = e.info.EndAt
		}
		c.finish(e.op, true, "COMPLETED")
		c.changed()
		return
	}
	// 缺口事件只描述时间跳变，不能等价成新增录像或新的检测事件。
	// 同一组兼容轨道继续使用单调 RTP 时钟，客户端保留真实 UTC 缺口。
	if e.gap {
		c.emit(c.message("playback.discontinuity", "", map[string]any{"generation": e.op.gen, "fromAt": stamp(e.from), "toAt": stamp(e.at), "reason": "gap"}), true)
		// 跳转提示不能提前当作下一帧已经发送，实际进度等 Write 成功再提交。
		return
	}
	// 每帧推进内部游标；网络进度最多每秒一条，不保留无界帧事件。
	c.state.PositionAt = atPointer(e.at)
	nextRange := rangeValue(e.coverage)
	// 可播区间变化必须用完整状态描述，不能让客户端把进度跨越理解成连续覆盖。
	// 只比较当前小区间，避免每帧扫描和重发整条录像索引。
	if c.state.Range == nil || *c.state.Range != *nextRange {
		c.state.Range = nextRange
		c.changed()
	}
	// 限制的是网络进度频率，内部暂停游标仍逐帧更新。
	// ACK 与完整状态不受该节流影响，不能为了省流量延迟停止结果。
	if time.Since(c.lastProgress) >= time.Second {
		c.lastProgress = time.Now()
		c.emit(c.message("playback.progress", "", map[string]any{"generation": e.op.gen, "positionAt": stamp(e.at)}), false)
	}
}

// requestTimeError 区分线协议的接单边界。所有错误仍向观看者发送约定的 EXPIRED。
// 时间单位为 Unix 秒；已接单的动作继续使用单调时钟和原有准备期限。
func requestTimeError(r request, now, activeUntil float64) string {
	switch {
	case math.IsNaN(r.TS) || math.IsNaN(r.Expires) || r.TS >= r.Expires:
		return "invalid_interval"
	case r.Expires-r.TS > 10:
		return "ttl_over_limit"
	case r.Expires <= now:
		return "already_expired"
	case r.Expires > activeUntil:
		return "beyond_session"
	case r.Expires > now+10:
		return "ahead_of_device"
	default:
		return ""
	}
}
