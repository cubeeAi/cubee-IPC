package rtc

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"strconv"
	"strings"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/livekit/protocol/livekit"
)

// MQTT schemaVersion、WebRTC schemaVersion 和设备能力值均保持原整数 1。
// 导出控制主题与回放、直播隔离，由独立的房间及消息类型限定允许操作。
// 阶段和消息名不进入本机持久日志。恢复必须使用 Core 签发的新会话。
// 文件大小在准备阶段才确定。清单和已保存记录先在固定内存预算内暂存。
const (
	// ExportTimeLayout 是连接期限与录像区间的定长 UTC 毫秒格式。
	ExportTimeLayout  = "2006-01-02T15:04:05.000Z"
	exportMaxItems    = 200       // 准备和恢复共用的清单长度上限。
	exportMaxFile     = 128 << 20 // 对应存储读取者现有单文件预算。
	exportTotalBudget = 1 << 30   // 同时包含本次新保存及已验证的恢复记录。
	exportMaxReplies  = 512       // 每条最多保存一份 1024 字节请求及其同界限的 ACK。
	exportPrepare     = "recording.export.prepare"
	exportStart       = "recording.export.start"
	exportCredit      = "recording.export.credit"
	exportSaved       = "recording.export.saved"
	exportCancel      = "recording.export.cancel"
	exportProgress    = "recording.export.progress"
	exportFailed      = "recording.export.failed"
)

// ValidExportSelection 拒绝无界清单和非标准摘要。可信 MQTT 输入与 RTC 提交采用同一约束。
// 清单摘要固定十六进制表示，非标准大小写不做隐式归一化。
// 哈希比对只代表与可信命令中的承诺一致，房间身份仍由调用者独立校验。
func ValidExportSelection(count int, digest string) bool {
	if count < 1 || count > exportMaxItems || len(digest) != 2*sha256.Size || strings.ToLower(digest) != digest {
		return false
	}
	// 声明的长度已固定，解码不从平台输入推导可变缓冲大小。
	var bytes [sha256.Size]byte
	_, err := hex.Decode(bytes[:], []byte(digest))
	return err == nil
}

// exportSelectionItem 区分 Core 授权范围和浏览器的本地保存事实，后者不参与摘要。
// saved 仅代表 Web C 已关闭相同授权范围的文件，并核对原目录。
// 它可以使该项跳过读盘，不能让浏览器访问额外录像，也不改变 Core 的范围。
type exportSelectionItem struct {
	RecordingExportItem
	saved uint64 // 缺少本地保存记录时为零。
}

// exportPageItem 保留严格的字段类型，指针用于检查必须显式提供的可用范围版本。
// 将线字段与已校验的内部结构分离，明确处理缺少版本字段而非把缺省当作版本 0。
// 范围边界统一解析成 UTC 时间，后续重新编码摘要仍采用固定三个毫秒位。
type exportPageItem struct {
	ID       string  `json:"recordingId"`
	Start    string  `json:"startAt"`
	End      string  `json:"endAt"`
	Revision *uint64 `json:"availabilityRevision"`
	Saved    *uint64 `json:"savedBytes"`
}

// checked 核对文件名所用的业务 ID、精确时间与可安全编码的整数。
func (w exportPageItem) checked() (exportSelectionItem, bool) {
	// 准备页只能提供已声明的小字段，故验证失败没有磁盘或 SDK 副作用。
	var item exportSelectionItem
	if len(w.ID) < 1 || len(w.ID) > 64 {
		return item, false
	}
	// 文件名由逻辑 ID 派生。此处排除路径字符，即使内部源查询另有校验。
	for i := range len(w.ID) {
		c := w.ID[i]
		if !(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '-' || c == '_') {
			return item, false
		}
	}
	// Core 的半开区间必须有正时长。协议整数范围保留 JavaScript 可以精确表示的值。
	// 这里不根据录像 ID 或用户时区推断缺失的日期，固件的本地读取层另验索引范围。
	start, startErr := time.Parse(ExportTimeLayout, w.Start)
	end, endErr := time.Parse(ExportTimeLayout, w.End)
	if startErr != nil || endErr != nil || !end.After(start) || w.Revision == nil || *w.Revision > audio.MaxSequence {
		return item, false
	}
	item.RecordingExportItem = RecordingExportItem{ID: w.ID, Start: start, End: end, Revision: *w.Revision}
	// 缺少 savedBytes 需要实际发送。存在时必须有正长度，并计入本次总预算。
	// 浏览器负责本地文件事实，设备仍不允许因跳过记录放大申请清单。
	if w.Saved != nil {
		if *w.Saved == 0 || *w.Saved > exportMaxFile {
			return item, false
		}
		item.saved = *w.Saved
	}
	return item, true
}

// exportRequest 携带已验证信封与原始包，用于按原始字节识别请求重投。
// 缓存使用原始字节判定重试，JSON 键顺序、有效期、payload 或时间变化均是另一份内容。
// 单一会话只有一个实际浏览器身份，SDK 入口验证之后可按该会话的 reqId 直接索引。
type exportRequest struct {
	wire audio.ControlEnvelope // 已绑定到本机控制主题和角色。
	body string                // 用于比较是否逐字节重投。
}

// exportReply 缓存请求已确认的原包，重放时保留 ACK 的身份、序号和时间。
// ACK 拥有自己的身份和序号，不使用原请求编号冒充设备发送顺序。
// 保护时间记录在本地单调时钟上，协议时间只用于接单过期检查。
type exportReply struct {
	request     string    // 原请求正文，缓存生命周期内不变。
	ack         []byte    // 可直接重放的设备 ACK。
	completedAt time.Time // 用本地单调时钟计算最小保护期限。
}

// exportSession 由房间工作者独占。文件工作者只能读固定选片并更新单文件窗口。
// 文件工作者在发布 Trailer 和释放本地源之后，才通过 fileDone 交付读取结果。
// 房间线程拥有输入水位、回复缓存和所有阶段跳转；SDK 回调不能直接修改它们。
// 接纳 prepare 仅暂存授权候选条目。未确认 start 前没有文件工作者。
// next 是清单游标，savedCount 既含恢复记录也含本次写盘确认，二者不能互为替代。
// 当 fileDone 为空且 file 非空时，当前段已经发送完并等待 Web C 保存确认。
// done 到来前若已收到保存请求，则保留一份 pendingSave 等待真实释放结果。
// 终态允许重放原 ACK 和幂等取消，任何旧回授都不能再次打开文件。
type exportSession struct {
	settings RecordingExportSettings // 来自可信 MQTT 的授权范围及实际受众。
	open     exportOpen              // 唯一的本地打开入口。
	send     func(context.Context, []byte) error
	publish  func(context.Context, *livekit.DataPacket) error

	// items 的顺序与 Core 响应相同，分包边界没有业务含义。
	// window 在 start 成功前为零，也是区分准备与传输的状态门禁。
	items                   []exportSelectionItem  // 已经连续接收的有界选片。
	replies                 map[string]exportReply // 当前真实接收者的请求结果。
	inSequence, outSequence uint64                 // 浏览器与设备各自拥有独立的水位。
	window, savedBytes      uint64                 // 已协商窗口，以及整份清单已经计入的保存字节。
	next, savedCount        int                    // 清单发送游标和已确认保存项数。
	progress                int                    // 最近一次已上报的非终态整数进度。

	// 一个会话同时至多一个文件及一份在途保存回执，无已打开的下一段缓存。
	// deadline 只在切换阶段时设置，零值代表由当前文件工作者管理本段发送时限。
	file        *exportTransfer // 仍由控制线程关联的唯一文件。
	fileDone    <-chan string   // 文件工作者退出结果，消费后立即置空。
	pendingSave *exportRequest  // 允许提前到达的一份保存请求。
	deadline    time.Time       // 当前控制阶段的固定截止时间。
	terminal    bool            // 达到成功、失败或取消后禁止继续发送。
	failure     string          // 终态错误码，成功及用户取消时为空。
}

// run 串行接纳控制请求，以绝对阶段截止时间约束等待。重复包不改变截止时间。
// 退出前通知文件工作者并等实际释放，防止格式化开始时仍有同卷读取者。
func (s *exportSession) run(ctx context.Context, input <-chan []byte, overflow <-chan struct{}) error {
	// 握手以设备完成入房为起点。滚动提交页面不会拉长这项等待预算。
	// 正常发送时外层不重复计时，读盘、流控和 SDK 发布各沿用其真实边界。
	s.deadline = time.Now().Add(exportReadyTimeout)
	// armed 代表计时器真实装载的 deadline，保存阶段会替换为另一绝对时刻。
	armed := s.deadline
	timer := time.NewTimer(time.Until(armed))
	defer timer.Stop()
	defer s.stopFile()
	tick := timer.C
	for {
		// 待保存与终态分别使用固定的绝对时间，不能用收到控制包的频率续期。
		// 未启用的阶段让 tick 为 nil，使 select 不处理已经结束的旧计时。
		if !armed.Equal(s.deadline) {
			armed = s.deadline
			timer.Stop()
			tick = nil
			if !armed.IsZero() {
				timer.Reset(time.Until(armed))
				tick = timer.C
			}
		}
		var err error
		select {
		// 退房或授权终止立即触发 defer 清理。已完成的会话正常离房不记录为失败。
		// 其它断开仅是会话关闭，退出后不为旧新连接互相补发进度。
		case <-ctx.Done():
			if s.terminal && s.failure == "" {
				return nil
			}
			return ctx.Err()
		case body := <-input:
			err = s.receive(ctx, body)
		// 可信对端提交超过有界队列时结束会话，避免持续读盘却无法及时处理取消。
		// 终态的旧包不能触发第二次失败事实。
		case <-overflow:
			if !s.terminal {
				err = s.fail(ctx, "BUSY")
			}
		// 任务完成事件是 Trailer 与 Close 已返回的证据，可以安全释放该任务上下文。
		// 即使保存回执先入控制队列，也要等到该证据后才能确认。
		// 文件工作者只写一次缓冲结果，清空通道引用防止把旧段结果带入下一段。
		case code := <-s.fileDone:
			s.fileDone = nil
			s.file.cancel()
			switch {
			case code != "":
				err = s.fail(ctx, code)
			case s.pendingSave != nil:
				err = s.completeSave(ctx, *s.pendingSave)
			default:
				s.deadline = time.Now().Add(exportWriteTimeout)
			}
		// 终态时限只为控制结果的交付提供时间，超过即退出房间。
		// 准备或等待保存超时属于设备真实观察到的失败，告诉原浏览器结束当前进度。
		case <-tick:
			if s.terminal {
				if s.failure != "" {
					return errors.New(s.failure)
				}
				return nil
			}
			err = s.fail(ctx, "TIMEOUT")
		}
		if err != nil {
			return err
		}
	}
}

// receive 验证完整 IPC 信封。SDK 入口已验证实际发送者和相同 Topic。
func (s *exportSession) receive(ctx context.Context, body []byte) error {
	// 此处使用共享 JSON 重复键检查和 1024 字节限制，而不是让业务载荷重新推定身份。
	// ackOf 仅设备发送的确认使用，客户端声称自己在确认其它设备请求不能推进状态。
	// SDK 已证实当前发送者后才可能向它返回可关联的错误，随机房间数据直接丢弃。
	wire, ok := audio.DecodeControlEnvelopeForTopic(body, exportControlTopic)
	if !ok || len(wire.AckOf) != 0 {
		return nil
	}
	// credit 是事实，不等待 ACK，也不占每个请求的幂等缓存。
	// 它仍与请求共享浏览器的单调序号，并仅对当前文件有意义。
	if wire.Type == exportCredit {
		return s.receiveCredit(ctx, wire)
	}
	// 原包只在可关联请求路径生成缓存键，事实消息不保存全文。
	req := exportRequest{wire: wire, body: string(body)}
	if wire.Session != s.settings.Credentials.SessionID || wire.Device != s.settings.Device {
		// 不使用错误会话号构造回执，只关联来自实际授权对端的请求 ID。
		return s.reply(ctx, req, "SESSION_MISMATCH", nil, false)
	}
	// 先检查重复请求，再判断时效或序号。已执行请求超过接单期仍可返回原结果。
	// 同 ID 内容冲突仅反馈当前包错误，不能覆盖原缓存以改变之前的执行结论。
	if old, exists := s.replies[wire.ID]; exists {
		if old.request == req.body {
			return s.send(ctx, old.ack)
		}
		return s.reply(ctx, req, "BAD_PAYLOAD", nil, false)
	}
	// 保存已匹配 Trailer 并等待本地读取任务退出，重试不应重新改变待保存对象。
	// 最终 ACK 只在工作者返回后生成，故原包重发在这段狭窄竞态内可以继续等待。
	if s.pendingSave != nil && s.pendingSave.wire.ID == wire.ID {
		if s.pendingSave.body == req.body {
			return nil
		}
		return s.reply(ctx, req, "BAD_PAYLOAD", nil, false)
	}
	// 线协议使用 Unix 秒数，含毫秒精度。秒值的窗口与本机读盘计时分离。
	// 本端主动进度使用自己的序号，设备不接受客户端把本端 ACK 序号用作请求序号。
	seq, _, expires, ok := wire.RequestTiming()
	now := time.Now()
	nowSecs := float64(now.UnixNano()) / 1e9
	switch {
	case !ok || len(wire.Payload) == 0 || wire.Payload[0] != '{':
		return s.reply(ctx, req, "BAD_PAYLOAD", nil, false)
	case seq <= s.inSequence:
		return s.reply(ctx, req, "STALE_SEQ", nil, false)
	// 远超当前时间的秒值与毫秒误传都不应当成为可长期接单的请求。
	case expires <= nowSecs || expires > nowSecs+10:
		return s.reply(ctx, req, "EXPIRED", nil, false)
	}
	// 常规请求保留一个取消位置。容量检查时清理已过保护期的回执，序号水位始终保留。
	// 任意未确认请求都占一条有界缓存，满额时清理已超过最短保护时间的记录。
	// 普通操作不能抢占取消所需的槽位，避免磁盘工作在压力下无法收口。
	// 缓存回收后，原水位继续保护同一个会话，避免旧请求再次生效。
	limit := exportMaxReplies - 1
	if wire.Type == exportCancel {
		limit = exportMaxReplies
	}
	if len(s.replies) >= limit {
		// 仅在满额时扫描结果，避免每个分包反复遍历全部历史回执。
		for id, entry := range s.replies {
			if now.Sub(entry.completedAt) >= time.Minute {
				delete(s.replies, id)
			}
		}
		if len(s.replies) >= limit {
			return s.reply(ctx, req, "BUSY", nil, false)
		}
	}
	// 从此处开始处理可可信关联的新请求，业务拒绝也不会允许较旧请求越过去。
	// 已知终态不支持再次 prepare 或 start，取消可幂等返回清理完成。
	s.inSequence = seq
	if s.terminal && wire.Type != exportCancel {
		return s.reply(ctx, req, "BAD_PAYLOAD", nil, true)
	}
	switch wire.Type {
	case exportPrepare:
		return s.prepare(ctx, req)
	case exportStart:
		return s.start(ctx, req)
	case exportSaved:
		return s.receiveSaved(ctx, req)
	case exportCancel:
		return s.cancel(ctx, req)
	default:
		return s.reply(ctx, req, "UNSUPPORTED_TYPE", nil, true)
	}
}

// prepare 暂存完整的连续页。页失败时既不更新条目，也不推进已保存预算。
func (s *exportSession) prepare(ctx context.Context, req exportRequest) error {
	// 只有连续页才能安全地把数组位置绑定到 Core 的有序清单。
	// 在追加前限制本页与总长度，防止客户端利用有效 Token 申请超过授权数量的条目。
	var payload struct {
		First int              `json:"firstItem"`
		Items []exportPageItem `json:"items"`
	}
	if s.window != 0 || json.Unmarshal(req.wire.Payload, &payload) != nil || payload.First != len(s.items)+1 ||
		len(payload.Items) == 0 || len(payload.Items) > s.settings.ItemCount-len(s.items) {
		return s.reply(ctx, req, "BAD_PAYLOAD", nil, true)
	}
	// 单次业务录像只能出现一次。这个检查横跨已接收页面和当前页。
	// 先在临时状态进行全部校验，若页中间失败，新请求可以继续使用原来期望的 firstItem。
	// 摘要仍在最终 start 时验证，通过 prepare ACK 只说明本页已合法暂存。
	known := make(map[string]bool, len(s.items)+len(payload.Items))
	for _, item := range s.items {
		known[item.ID] = true
	}
	page := make([]exportSelectionItem, 0, len(payload.Items))
	budget, count := s.savedBytes, s.savedCount
	for _, wire := range payload.Items {
		item, ok := wire.checked()
		// 任何页内无效项都会拒绝整页，禁止对失败页面部分消费位序。
		if !ok || known[item.ID] {
			return s.reply(ctx, req, "BAD_PAYLOAD", nil, true)
		}
		// 浏览器给出的已保存大小也占整批预算。用剩余值比较避免累加越界。
		// 保留布尔结果和精确大小，后续不会为这些文件创建无意义的读取计划。
		if item.saved > exportTotalBudget-budget {
			return s.reply(ctx, req, "TOO_LARGE", nil, true)
		}
		known[item.ID] = true
		if item.saved != 0 {
			count++
			// 这部分只作为预算和完成计数，仍不把客户端事实当成 TF 索引事实。
			budget += item.saved
		}
		page = append(page, item)
	}
	// 原子提交这一页的条目和计数。ACK 的 nextItem 是下个有效起始位置。
	// 重投相同页命中缓存，不会因为先前的追加已经成功而误报序号不连续。
	// 客户端重试要求原包内容稳定，不支持用后续页面修改先前保存声明。
	s.items = append(s.items, page...)
	s.savedBytes, s.savedCount = budget, count
	return s.reply(ctx, req, "COMPLETED", map[string]any{"nextItem": len(s.items) + 1}, true)
}

// exportManifestDigest 以文档约定的紧凑 JSON、UTC 毫秒和原清单顺序重算可信摘要。
func exportManifestDigest(storage, volume string, items []exportSelectionItem) string {
	// 本协议固定域名和数组顺序，对 FAT 卷序列按可信命令中的标准形式编码。
	// 字符串约束排除了可能导致跨语言转义差异的业务 ID。
	// 使用时间格式显式编码 UTC 毫秒，不能依赖 time.Time 默认输出的小数位。
	// 会话、接收窗口与浏览器保存记录不进入摘要，重新建会仍可核对原授权。
	tuples := make([][4]any, len(items))
	for i, item := range items {
		tuples[i] = [4]any{item.ID, item.Start.Format(ExportTimeLayout), item.End.Format(ExportTimeLayout), item.Revision}
	}
	body, _ := json.Marshal([4]any{exportControlTopic, storage, volume, tuples})
	sum := sha256.Sum256(body)
	return hex.EncodeToString(sum[:])
}

// start 整体验证授权和窗口后，先发清单 ACK，再调度第一个未保存文件。
func (s *exportSession) start(ctx context.Context, req exportRequest) error {
	var payload struct {
		Window uint64 `json:"windowBytes"`
	}
	// 冻结清单、确认窗口、核对摘要这三个动作是打开任何本地文件之前的总门禁。
	// 不为缺页或摘要不一致的请求尝试用本地目录补齐，避免擅自改变选片范围。
	// start 失败是这次请求的明确错误，浏览器可以直接结束当前保存流程。
	if s.window != 0 || len(s.items) != s.settings.ItemCount ||
		json.Unmarshal(req.wire.Payload, &payload) != nil || payload.Window < exportChunkSize || payload.Window > exportMaxWindow ||
		exportManifestDigest(s.settings.Storage, s.settings.Volume, s.items) != s.settings.ManifestHash {
		return s.reply(ctx, req, "BAD_PAYLOAD", nil, true)
	}
	// 发送顺序不能和可靠通道的 ACK 顺序竞争，后续读取任务在 ACK 提交后创建。
	// 已保存条目数和窗口在清单 ACK 中显式回传，避免前端猜测设备接纳的范围。
	s.window = payload.Window
	// ACK 只确认整份清单已验证，尚未承诺每项仍可从当前 TF 卷读取。
	if err := s.reply(ctx, req, "COMPLETED", map[string]any{"itemCount": len(s.items), "manifestHash": s.settings.ManifestHash,
		"savedCount": s.savedCount, "windowBytes": s.window}, true); err != nil {
		return err
	}
	return s.beginNext(ctx)
}

// beginNext 跳过浏览器已确认保存的项，每次只打开一个文件，预算含之前已保存的真实字节。
func (s *exportSession) beginNext(ctx context.Context) error {
	// 从上次已完成位置继续寻找未保存项，一次有效保存只推进一个当前条目。
	// 已确认恢复项可能出现在列表任意位置。这里按原序跳过，不对清单重排。
	for s.next < len(s.items) && s.items[s.next].saved != 0 {
		s.next++
	}
	// 没有待发送项可能来自本次完整保存，亦可能来自所有文件已存在。
	// 两种情况下都在清单 ACK 或保存 ACK 之后宣布 100，不再创建任何读者。
	// 未活动的下一段不会被预读，全部项确认完成后直接等待 Web C 退房。
	if s.next == len(s.items) {
		s.finish("")
		return s.event(ctx, exportProgress, map[string]any{"progressPercent": 100})
	}
	// 源文件需要的输入现在已经不可变，创建快照交给唯一文件工作者。
	// SDK 流 ID 绑定会话与条目，Web C 必须用同一个值关联后续 credit 和 saved。
	// 文件工作者不读 next 和 savedBytes，防止它在等待时继承另一段预算。
	item := s.items[s.next]
	s.next++
	f := &exportTransfer{item: s.next, id: s.settings.Credentials.SessionID + ":" + strconv.Itoa(s.next),
		done: make(chan string, 1), changed: make(chan struct{}, 1)}
	// 尚有未保存项却已用完总预算时明确失败，不能用零字节头假装文件已导出。
	// 保留本段标识供失败事件关联，但并不启动工作者或打开文件。
	if s.savedBytes == exportTotalBudget {
		s.file = f
		return s.fail(ctx, "TOO_LARGE")
	}
	// 创建子上下文让取消只需等待一个本地文件。上层退房仍可取消整个会话。
	// 结果通道单槽，控制线程处理取消时仍可等待工作者归还，不依赖额外通知线程。
	work, cancel := context.WithCancel(ctx)
	f.cancel = cancel
	s.file, s.fileDone, s.deadline = f, f.done, time.Time{}
	limit, window := uint64(min(exportMaxFile, exportTotalBudget-s.savedBytes)), s.window
	go func() {
		f.done <- sendExportFile(work, f, s.settings, item.RecordingExportItem, limit, window, s.open, s.publish)
	}()
	return s.updateProgress(ctx)
}

// receiveCredit 仅向当前文件增加额度。序号和累计值都不能回退，错误回授不能打开后续文件。
func (s *exportSession) receiveCredit(ctx context.Context, wire audio.ControlEnvelope) error {
	var payload struct {
		Item    int     `json:"item"`
		Stream  string  `json:"streamId"`
		Written *uint64 `json:"written"`
	}
	// 只处理来自当前实际接收者且与当前文件绑定的确认，前一段重复 credit 不能加额度。
	// 没有明确字段关联时丢弃事实包，不会误把不属于本文件的语义当成协议错误。
	// 关联成立但超过已发送上限属于非法额度，应终止而不是继续读下一个块。
	seq, _, valid := wire.SequenceTime()
	f := s.file
	if s.terminal || f == nil || wire.Session != s.settings.Credentials.SessionID || wire.Device != s.settings.Device ||
		!valid || len(wire.Expires) != 0 || seq <= s.inSequence ||
		json.Unmarshal(wire.Payload, &payload) != nil || payload.Item != f.item || payload.Stream != f.id {
		return nil
	}
	s.inSequence = seq
	// 缺少累计计数不能拿零值当成功回授，否则错误帧会被误认为重复。
	if payload.Written == nil {
		return s.fail(ctx, "BAD_PAYLOAD")
	}
	// 等待中的文件工作者只被有效的新累计值唤醒，重复事实不修改等待截止时间。
	// 进度同样基于更新后的累计写入量，而不是浏览器消息的到达次数。
	increased, allowed := f.credit(*payload.Written)
	if !allowed {
		return s.fail(ctx, "BAD_PAYLOAD")
	}
	if increased {
		return s.updateProgress(ctx)
	}
	return nil
}

// receiveSaved 等当前文件的正常 Trailer 及精确字节确认。可能先收到回执，再收到文件任务退出事件。
func (s *exportSession) receiveSaved(ctx context.Context, req exportRequest) error {
	var payload struct {
		Item   int    `json:"item"`
		Stream string `json:"streamId"`
		Bytes  uint64 `json:"bytes"`
	}
	// 只能为当前流结算保存，序号或流 ID 不匹配会导致失败 ACK。
	// 重复请求由外层根据 reqId 回原 ACK，不使用文件已切换后的状态否定过去的成功。
	f := s.file
	if f == nil || s.pendingSave != nil || json.Unmarshal(req.wire.Payload, &payload) != nil ||
		payload.Item != f.item || payload.Stream != f.id {
		return s.reply(ctx, req, "BAD_PAYLOAD", nil, true)
	}
	// 精确大小与开流声明相同，写满计数不能代替浏览器对本地关闭成功的确认。
	// Trailer 标记仅说明文件工作者已尝试提交结束，仍可能在 Close 或网络发布时失败。
	// 等待方法不会把这一竞态解释为已结束，也不会为排队保存创建第二条流。
	size, _, trailer := f.snapshot()
	// 零字节文件没有完整 MP4 流头，不能通过保存回执推进。
	if !trailer || payload.Bytes == 0 || payload.Bytes != size {
		return s.reply(ctx, req, "BAD_PAYLOAD", nil, true)
	}
	// 最多暂存一份保存请求，其重投不占第二个待处理槽位。
	if s.fileDone != nil {
		s.pendingSave = &req
		return nil
	}
	return s.completeSave(ctx, req)
}

// completeSave 只在文件已归还且 Trailer 发布成功后结算。保存 ACK 先于下一个流头或百分之百。
func (s *exportSession) completeSave(ctx context.Context, req exportRequest) error {
	f := s.file
	size, _, _ := f.snapshot()
	// 整批预算含已确认尺寸。此处只处理当前文件一次，缓存 ACK 防止重复扣减。
	// 同步清理当前对象后再寻找下一段，不把上一段的已写字节用于新的窗口。
	s.savedBytes += size
	s.savedCount++
	s.file, s.pendingSave = nil, nil
	// 可靠通道先提交保存 ACK，随后才允许提交下一段第一个媒体包。
	if err := s.reply(ctx, req, "COMPLETED", map[string]any{"item": f.item, "streamId": f.id}, true); err != nil {
		return err
	}
	return s.beginNext(ctx)
}

// updateProgress 用精确整数计算按项等权的进度，未收到最终保存确认前最多为 99。
func (s *exportSession) updateProgress(ctx context.Context) error {
	var size, written uint64
	if s.file != nil {
		size, written, _ = s.file.snapshot()
	}
	// 用户尚无写入事实时保持准备状态，无需发布 0 或虚构第一个百分比。
	// 源文件尚未打开时当前比例为 0，已确认的段仍可贡献整段比例。
	if s.savedCount == 0 && written == 0 {
		return nil
	}
	if size == 0 {
		size = 1
	}
	// 在协议字节预算内用分子分母计算等权进度，避免浮点边界超前显示。
	// 当前已写满仍然最多为 99，只有下一个状态的完整保存确认可产生 100。
	// 迟到回授无法减少当前进度，重复百分比也不应增加会话上的消息压力。
	percent := int(100 * (uint64(s.savedCount)*size + written) / (uint64(len(s.items)) * size))
	percent = min(99, max(1, percent))
	// 已确认保存项的替换操作按单调事实对待，不因窗口重新初始化而倒退。
	if percent <= s.progress {
		return nil
	}
	s.progress = percent
	return s.event(ctx, exportProgress, map[string]any{"progressPercent": percent})
}

// cancel 接纳控制端取消，等读取者归还后才回 COMPLETED，已结束的会话保持原终态。
func (s *exportSession) cancel(ctx context.Context, req exportRequest) error {
	var payload struct {
		Reason string `json:"reason"`
	}
	if json.Unmarshal(req.wire.Payload, &payload) != nil ||
		(payload.Reason != "user_cancel" && payload.Reason != "save_failed" && payload.Reason != "timeout") {
		return s.reply(ctx, req, "BAD_PAYLOAD", nil, true)
	}
	// 先取消文件上下文，等待已经在执行的读或发布收口，然后回复清理完成。
	// 成功和失败终态不会被随后到达的取消改写，也不因此再次发布进度。
	if !s.terminal {
		s.stopFile()
		s.finish("")
	}
	return s.reply(ctx, req, "COMPLETED", nil, true)
}

// stopFile 取消流控和读盘，等待唯一文件工作者退出。已经交付结果的任务无需再次接收。
func (s *exportSession) stopFile() {
	// fileDone 仍登记时拥有未消费的单次退出通知，先通知工作者再等实际归还。
	// 结果已经由控制循环消费时不能二次等待，避免取消或终态收口悬挂。
	// 此时 worker 使用独立子上下文，取消不影响发送最后一条业务回执。
	if s.fileDone != nil {
		s.file.cancel()
		<-s.fileDone
	}
	s.file, s.fileDone, s.pendingSave = nil, nil, nil
}

// finish 进入有界退房等待，仍可重放缓存 ACK，不再开流。
func (s *exportSession) finish(code string) {
	// 记录第一次终态，等待期可重放成功的 ACK，但不继续分配本地媒体资源。
	// 绝对授权期限由会话上下文限制，即使离开房间的通知延迟也会在到期时收口。
	s.terminal, s.failure = true, code
	s.deadline = time.Now().Add(exportDrainTimeout)
}

// fail 释放文件后报告一次明确错误，不向房间发送底层路径、SDK 连接参数或其他敏感数据。
func (s *exportSession) fail(ctx context.Context, code string) error {
	// 如果源未打开，仍可能知道当前清单条目和预计流 ID，供 Web C 定位错误。
	// 停止读取者后才发送终态，以免设备报告失败之后还继续发送下一段。
	// 持续运行的摄像头录制和检测不依赖这个房间。导出失败只释放本次读取者。
	payload := map[string]any{"code": code}
	// 只有当前文件索引允许附在失败事实里，已结算项保持原结果。
	if s.file != nil {
		payload["item"], payload["streamId"] = s.file.item, s.file.id
	}
	// 终态之前结束读取任务，之后收到迟到 saved 也不会产生新的文件工作。
	s.stopFile()
	s.finish(code)
	return s.event(ctx, exportFailed, payload)
}

// envelope 为设备 ACK 和事实共用一个单调序号。回放缓存的原包不使用新序号。
func (s *exportSession) envelope(kind, ackOf string, payload map[string]any) ([]byte, error) {
	// ACK 及事实共用设备发包序号，客户端可独立使用 ackOf 结算旧请求。
	// 重放直接返回已序列化的结果，不能用当前时间伪装成新的执行证据。
	// 真实对端与当前会话已在收取控制时绑定，正文中的角色只是协议字段。
	s.outSequence++
	body, err := json.Marshal(audio.ControlResponse{
		Schema: 1, Topic: exportControlTopic, Type: kind, ID: "export-" + strconv.FormatUint(s.outSequence, 10),
		AckOf: ackOf, Session: s.settings.Credentials.SessionID, Device: s.settings.Device,
		Source: "device", Target: "viewer", Sequence: s.outSequence,
		Timestamp: float64(time.Now().UnixNano()) / 1e9, Payload: payload,
	})
	// 出站也检查整个 UTF-8 JSON 的字节数，避免自己的 ACK 被浏览器当作超长包丢弃。
	// 错误原因只留固定文本，不在序列化失败中回显授权或内部文件信息。
	if err == nil && len(body) > audio.MaxPacket {
		return nil, errors.New("recording export control exceeds packet limit")
	}
	return body, err
}

// reply 以 ackOf 精确关联请求。有效接纳结果缓存后再发布，原包重试不会重复产生副作用。
func (s *exportSession) reply(ctx context.Context, req exportRequest, code string, payload map[string]any, remember bool) error {
	if payload == nil {
		payload = make(map[string]any, 2)
	}
	// ok 必须是真实 JSON 布尔值，接单和平常完成均用标准 code 细分。
	// 请求身份和 ACK 身份分别记录，命令协议的同 reqId ACK 规则不能用于这里。
	payload["ok"], payload["code"] = code == "COMPLETED" || code == "ACCEPTED", code
	body, err := s.envelope("ack", req.wire.ID, payload)
	if err != nil {
		return err
	}
	// 已接纳动作在发送之前保存最终 ACK，原包重试无需再次分配文件任务。
	// 未接单或冲突回执可直接发送，不能覆盖老请求的幂等记录。
	if remember {
		s.replies[req.wire.ID] = exportReply{request: req.body, ack: body, completedAt: time.Now()}
	}
	return s.send(ctx, body)
}

// event 发布写入或失败事实。事实自带序号与身份，接收者不为其回 ACK。
func (s *exportSession) event(ctx context.Context, kind string, payload map[string]any) error {
	// 事实不等待对端另发确认，避免 credit、进度和出错产生相互循环的 ACK。
	// 包发送成功不能驱动新的读取，真正需要因果关系的阶段使用已匹配的业务请求。
	body, err := s.envelope(kind, "", payload)
	if err != nil {
		return err
	}
	return s.send(ctx, body)
}
