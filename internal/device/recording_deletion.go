// 录像删除使用独立卡外日志，平台断开和卡被移除后仍可归档真实执行结果。
// 单段 ACK 是实际结算依据，多段 DONE 只发布持久接单事实。
// 批量进度可以离线生成，网络工作者只负责按原身份重放。
// 物理写锁和录制生命周期由 recording 包独占，此处只持有业务清单和确认。
// 对卷的接单快照不能替代实际删除前逐项重新核对。
// 执行结果清单对应原始请求顺序，不能根据文件名或时间重新推断。
package device

import (
	"context"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"iter"
	"strings"
	"sync"
	"time"
	"unicode"
	"unicode/utf8"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/mqtt"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

const (
	// 每条消息最多 32 项。使用较短执行批次，给新命令的接单核对留出时间。
	deletionChunk = 16
	// 同时可处理 128 + 1 的平台分包。继续接单前须有足够空间保留实际结果。
	// 已完成但结果尚未确认的批次仍占任务槽，释放额度以网络出队提交为准。
	maxDeletionJobs = 2
	// 预留包含所有 ID 的 JSON 转义、失败结构和包头。
	// 新增动作必须为未来实际结果留空间，避免完成物理操作后无法恢复上报。
	deletionProgressBudget = 72 * 1024
)

// recordingDeletionPayload 是平台下发的逻辑清单。业务 ID 仅用于比对索引。
type recordingDeletionPayload struct {
	// StorageID 表示协议中的物理槽位，设备只处理本机 sd0。
	StorageID string `json:"storageId"`
	// VolumeID 是确切 FAT 卷序列，大小写无论如何都须通过同一卷验证。
	VolumeID string `json:"volumeId"`
	// RecordingIDs 按下发顺序保存。恢复进度水位以此数组为准。
	RecordingIDs []string `json:"recordingIds"`
}

// valid 校验协议范围和身份唯一性。槽位是否实际可用在接单后核对。
func (p recordingDeletionPayload) valid() bool {
	// 所有范围验证先于队列 admission。
	// 空清单不能安排一个没有实际目标的成功操作。
	// 数组上限同时约束后续恢复预算，和完整报文字节上限分别核对。
	if !validDeletionText(p.StorageID, 32) || !storage.ValidVolumeID(p.VolumeID) || len(p.RecordingIDs) < 1 || len(p.RecordingIDs) > 128 {
		return false
	}
	// 校验唯一性同时保留原顺序，让每个结果包能对应清单的一段连续位置。
	// 平台可以在 ID 中使用 UTF-8，数组规模与每个 ID 的字数分别限制。
	// 磁盘层只比较业务身份，由原有索引提供所有受信的物理文件名。
	seen := make(map[string]bool, len(p.RecordingIDs))
	for _, id := range p.RecordingIDs {
		if !validDeletionText(id, 64) || seen[id] {
			return false
		}
		seen[id] = true
	}
	return true
}

// validDeletionText 拒绝空白身份和控制字符，按 UTF-8 字符数检查平台长度。
// JSON 解码后再验证字段，嵌入的换行或其它控制字符不能进入日志。
// 同一个校验用于下行标识和磁盘中恢复出来的失败原因。
func validDeletionText(s string, max int) bool {
	return utf8.ValidString(s) && strings.TrimSpace(s) != "" &&
		utf8.RuneCountInString(s) <= max && strings.IndexFunc(s, unicode.IsControl) < 0
}

// recordingDeletionJob 保存提交的目标和下一个未处理位置。
// Reports 是未确认原包，已处理计数与这些原包在同一事务提交。
type recordingDeletionJob struct {
	// Payload 冻结原始任务范围，恢复时不依赖任何新的平台查询。
	Payload recordingDeletionPayload `json:"payload"`
	// Processed 同时统计成功与失败，只有对应结果包已提交到日志才推进。
	// Processed 是包含本包在内的已处理 ID 总数。
	Processed int `json:"processed"`
	// Reports 按已生成顺序保留网络未确认的完整字节，发布后只移除首项。
	Reports []json.RawMessage `json:"reports,omitempty"`
}

// deletionFailure 记录当前进度包中的单个失败。reason 为固定业务码，不携带路径。
type deletionFailure struct {
	// ID 直接复用命令清单，可供平台精准结算这一条目的去留。
	ID string `json:"recordingId"`
	// Reason 来自执行器的稳定错误码，供平台区分失败原因。
	Reason string `json:"reason"`
}

// deletionProgress 是平台按原命令清单结算的增量。
type deletionProgress struct {
	// RequestID 关联这一条 MQTT 命令。服务端拆批的每条命令独立结算。
	RequestID string `json:"commandReqId"`
	// Stage 只反映这一包累计水位，最后一包才使用 finished。
	Stage string `json:"stage"`
	// Total 创建任务后固定，等于下发的 ID 数组长度。
	Total     int `json:"totalCount"`
	Processed int `json:"processedCount"`
	// Deleted 中每项都是已确认的实际成功。空时也编码为数组。
	Deleted []string `json:"deletedIds"`
	// Failures 中每项都属于本包且与 Deleted 互斥。
	Failures []deletionFailure `json:"failures"`
}

// deletionEvent 冻结同一包的身份、时间和载荷，重连直接发送已落盘字节。
type deletionEvent struct {
	// EventID 固定为产品模型的 recordingDeletionProgress。
	EventID string `json:"eventId"`
	// MessageID 使用独立于 MQTT 包号的身份，断开后继续沿用。
	MessageID string `json:"messageId"`
	// Type 使用产品模型声明的 info。
	Type string `json:"eventType"`
	// Timestamp 是生成进度的 Unix 毫秒时间，重发时不刷新。
	Timestamp int64 `json:"timestamp"`
	// Params 将命令关联、累计计数和本次实际增量放在同一信封。
	Params deletionProgress `json:"params"`
}

// deletionMessageID 为每个命令的每个增量进度分配可重建的有界身份。
func deletionMessageID(reqID string, processed int) string {
	// 请求 ID 允许长文本和多字节字符，用十六进制摘要保持事件标识长度恒定。
	// 同一请求的每个进度包累计水位严格增加，后缀区分这些同源结果。
	return fmt.Sprintf("delete-%x:%d", sha256.Sum256([]byte(reqID)), processed)
}

// makeDeletionEvent 生成新结果，成功和失败数组即使为空也必须存在。
func makeDeletionEvent(reqID string, ids, codes []string, total, offset int) ([]byte, error) {
	p := deletionProgress{RequestID: reqID, Stage: "running", Total: total, Processed: offset + len(ids),
		Deleted: []string{}, Failures: []deletionFailure{}}
	// 执行器调用者负责提供连续的游标位置，包头只描述本条命令。
	// 没有到达尾部时，内容依然可单独被平台确认。
	if p.Processed == p.Total {
		p.Stage = "finished"
	}
	// 错误码是对当前目标的一次明确结论。
	// 源数组按同一索引迭代，防止成功项和失败项对错文件。
	for i, id := range ids {
		if codes[i] == "" {
			p.Deleted = append(p.Deleted, id)
		} else {
			p.Failures = append(p.Failures, deletionFailure{ID: id, Reason: codes[i]})
		}
	}
	// 事件时间使用毫秒，回执沿用通用日志的秒。
	// 检查的是完整 JSON 字节总量，超限属于持久状态错误。
	// 冻结字节交给发件箱，后续无须用当前任务状态重新计算报文。
	data, err := json.Marshal(deletionEvent{"recordingDeletionProgress", deletionMessageID(reqID, p.Processed), "info", time.Now().UnixMilli(), p})
	if err != nil || len(data) > 16*1024 {
		return nil, fmt.Errorf("%w: deletion progress exceeds protocol budget", errControlState)
	}
	return data, nil
}

// deletionService 独立于 MQTT 连接执行磁盘工作，并复用卡外命令日志的幂等与原子写入。
// mu 保护持久状态及唤醒，卷探测、录像 I/O 和网络发布均在锁外。
type deletionService struct {
	// mu 串行化任务读取、接单和出队提交。
	// 临时指针只在锁中使用，跨锁工作携带独立的任务快照。
	mu sync.Mutex
	// journal 位于 control_state_file 的独立后缀路径。
	// 拔卡仅改变可执行的卷，卡外仍保有清单、最新 ACK 和进度。
	journal *liveJournal
	// failure 保留本进程无法继续保证持久语义的错误。
	// 后续接单及执行看到该错误后退出，避免状态不明时继续写 TF。
	failure error
	// warmCancel 取消当前只读预热。格式化接单后不再启动新的预热。
	warmCancel context.CancelFunc
	// work 唤醒唯一实际删除者，prepare 唤醒只读批量接单检查。
	// send 属于当前 MQTT 发布循环，信号只表示日志可能变化。
	work, prepare, send chan struct{}
	// done 在两路后台都完成后关闭，由设备退出流程等待回收。
	done chan struct{}

	// preflight 和 execute 分别核对接单条件、调用唯一录像写者。
	preflight func(string) string
	execute   func(context.Context, string, []string) iter.Seq[string]
	// 格式化共享磁盘队列，恢复验证只检查上次已经写完的新卷。
	executeFormat func(context.Context, func(string, storage.MountIdentity) error) error
	verifyFormat  func(context.Context, storage.MountIdentity) error
}

// loadDeletionService 恢复卡外任务。受理、已处理位置和待发包都只取持久证据。
func loadDeletionService(path string) (*deletionService, error) {
	journal, err := loadLiveJournal(path)
	if err != nil {
		return nil, err
	}
	// 外层日志已校验状态版本和原 ACK。还需核对独立删除任务的数据结构。
	// 历史已结算记录可以只保留最新回执，在途任务则必须重新验证原始清单。
	// 开机期间发现损坏或超限直接交给设备持久状态错误路径。
	active, formats := 0, 0
	for _, cmd := range journal.Commands {
		if cmd.Kind == "formatStorage" {
			if cmd.Deletion != nil || !validStoredFormat(cmd) {
				return nil, errors.New("invalid storage format journal job")
			}
			if cmd.Format != nil {
				formats++
			}
			continue
		}
		job := cmd.Deletion
		if cmd.Kind != "deleteRecording" || cmd.Format != nil || cmd.Pending && job == nil {
			return nil, errors.New("invalid recording deletion journal command")
		}
		if job == nil {
			continue
		}
		active++
		// 单段或尚未预检成功的多段任务不应存在进度包。
		// 已完成但尚有未确认报文的多段任务可以合法停在清单尾部。
		count := len(job.Payload.RecordingIDs)
		if !job.Payload.valid() || job.Payload.StorageID != "sd0" || job.Processed < 0 || job.Processed > count ||
			(cmd.Pending || count == 1) && (job.Processed != 0 || len(job.Reports) != 0) ||
			len(job.Reports) > (count+deletionChunk-1)/deletionChunk || !validSavedProgress(cmd.ID, job) {
			return nil, errors.New("invalid recording deletion journal job")
		}
	}
	// 删除日志读取时同时限制未完成工作和未确认进度，不受消息重投次数影响。
	// 一次仅恢复至多两个任务，设备可以处理同一次选择产生的跨 128 上限尾包。
	if active > maxDeletionJobs || formats > 1 {
		return nil, errors.New("recording deletion journal exceeds task limit")
	}
	return &deletionService{journal: journal, work: make(chan struct{}, 1), prepare: make(chan struct{}, 1), send: make(chan struct{}, 1), done: make(chan struct{})}, nil
}

// validSavedProgress 校验待发包与任务的剩余尾部一致，允许更早的包已经确认。
func validSavedProgress(reqID string, job *recordingDeletionJob) bool {
	// 从最后一次持久提交向前核对。
	// 发送完成只能从队列头移除，剩余原包构成截至当前水位的连续后缀。
	// 未确认结果由平台以同一个 messageId 去重。
	end := job.Processed
	// 从尾部验证允许早期已发包已从本文件摘除。
	// 仍使用剩余原报文来确定每项的实际处理结果。
	for i := len(job.Reports) - 1; i >= 0; i-- {
		var event deletionEvent
		raw := job.Reports[i]
		// 先按协议预算限制磁盘报文，再用和 MQTT 一样的严格 JSON 解码。
		// 恢复不能引入设备此版无法在网络上生成的新字段。
		if len(raw) > 16*1024 || cubee.DecodeJSON(raw, &event) != nil {
			return false
		}
		p := event.Params
		// 使用两类结果的元素总数定位该包对应的清单位置。
		// 只有这一包到达目标总数时允许 finished，防止提前结束平台任务。
		size := len(p.Deleted) + len(p.Failures)
		final := end == len(job.Payload.RecordingIDs)
		if event.EventID != "recordingDeletionProgress" || event.Type != "info" || event.Timestamp <= 0 ||
			event.MessageID != deletionMessageID(reqID, end) || p.RequestID != reqID ||
			p.Total != len(job.Payload.RecordingIDs) || p.Processed != end ||
			(final && p.Stage != "finished" || !final && p.Stage != "running") ||
			p.Deleted == nil || p.Failures == nil || size < 1 || size > deletionChunk || size > end {
			return false
		}
		// 合并后的结果必须覆盖原数组的每个位置。
		// 清单元素已保证互异，所以任何重复项都会造成目标缺失。
		// 失败原因同时校验非空、长度和控制字符。
		seen := make(map[string]bool, size)
		for _, id := range p.Deleted {
			seen[id] = true
		}
		for _, fail := range p.Failures {
			if !validDeletionText(fail.Reason, 128) {
				return false
			}
			seen[fail.ID] = true
		}
		for _, id := range job.Payload.RecordingIDs[end-size : end] {
			if !seen[id] {
				return false
			}
		}
		// 移动到上一个报告的累计位置，重启不会改变下一个可分配的消息身份。
		end -= size
	}
	return true
}

// notifyDeletion 合并唤醒信号。实际工作以日志状态为准，信号不携带结果。
func notifyDeletion(ch chan struct{}) {
	select {
	case ch <- struct{}{}:
	default:
	}
}

// register 持久登记清单及 ACCEPTED，或把已有回执重新放入持久发件箱。
func (d *deletionService) register(e cubee.Envelope) (string, error) {
	return d.registerStorage(e, false)
}

// registerStorage 让格式化与删除共享原请求身份、确认发件箱和准入互斥。
func (d *deletionService) registerStorage(e cubee.Envelope, coordinatorBusy bool) (string, error) {
	d.mu.Lock()
	defer d.mu.Unlock()
	// 为所有命令复用已确认的持久状态。
	// 即使新请求载荷有误也先尊重该服务的故障边界。
	if d.failure != nil {
		return "", d.failure
	}
	// 命令重投先匹配请求身份，载荷冲突时保留原任务的证据。
	// 沿用控制日志的指纹规则，重试的发出时间不会改变操作身份。
	if cmd := d.journal.find(e.RequestID); cmd != nil {
		if cmd.Fingerprint != liveFingerprint(e) {
			return "BAD_PAYLOAD", nil
		}
		// 已排队的阶段会顺序补发，避免同一 reqId 的重投挤占确认槽位。
		if !d.ackQueued(e.RequestID) {
			// 最新已保存阶段的时间、代码和成功位一起重用。
			// 已经存在待发阶段时重投直接使用该次补发，不增加额外派发工作。
			if err := d.journal.enqueue(cmd.Ack); err != nil {
				return "", err
			}
			if err := d.journal.save(); err != nil {
				return "", err
			}
		}
		notifyDeletion(d.send)
		return "", nil
	}

	if e.Type == "formatStorage" {
		return d.registerFormat(e, coordinatorBusy)
	}
	if d.formatActive() {
		return "BUSY", nil
	}
	var p recordingDeletionPayload
	code := "ACCEPTED"
	active := 0
	for _, cmd := range d.journal.Commands {
		if cmd.Deletion != nil {
			active++
		}
	}
	// 无效载荷或未支持槽位只登记失败 ACK。
	// 任务槽位用尽时拒绝新的任务，旧进度及结果按原预算完整保留。
	// 无需在 MQTT 命令处理锁中等待物理卡探测。
	var job *recordingDeletionJob
	switch {
	// 删除不携带媒体会话凭据。字段非法时保持平台原 reqId 以便明确回绝。
	case len(e.MediaConnection) != 0 || cubee.DecodeJSON(e.Payload, &p) != nil || !p.valid():
		code = "BAD_PAYLOAD"
	// 槽位必须使用设备实际支持的物模型身份，无法映射时直接失败。
	case p.StorageID != "sd0":
		code = "STORAGE_UNAVAILABLE"
	// 满队列回执不占用为正在删除的任务保留的结果空间。
	case active >= maxDeletionJobs:
		return "BUSY", nil
	default:
		job = &recordingDeletionJob{Payload: p}
	}
	// 提交卡外日志是接单边界，任务范围与 ACCEPTED 同时落盘。
	// 发送器之后负责 QoS 1 投递，回执传输前不会启动写卡。
	err := d.journal.recordWithDeletion(e, "", job != nil, code, job)
	if err == nil {
		notifyDeletion(d.send)
	}
	return "", err
}

// ackQueued 在锁内检查是否还有命令阶段待传输。后台仅在相应 ACK 确认后启动。
// 该检查只在持锁阶段执行。
// 状态变化由发送器通知，不取得网络连接或读卡。
func (d *deletionService) ackQueued(id string) bool {
	// 只读取已持久化的实际待发状态。
	// PUBACK 后如果出队提交尚未完成，重启仍应重放对应阶段。
	// 后台通过缺少该请求的待发回执判断必要阶段已经交付。
	for _, raw := range d.journal.Outbox {
		var ack cubee.CommandAck
		if json.Unmarshal(raw, &ack) == nil && ack.RequestID == id {
			return true
		}
	}
	return false
}

// nextDeletion 由相应工作者在锁内选取原清单。多段预检与实际删除分别排队，
// 即使前一条清单仍在删文件，后一条多段命令也能及时核对并登记早回执。
func (d *deletionService) nextDeletion(preparing bool) *savedLiveCommand {
	// 准备与写入的候选条件互斥，避免一条任务同时交给两个工作者。
	// 已经早 DONE 的批次或单段仅由唯一 I/O 工作者接管。
	for i := range d.journal.Commands {
		cmd := &d.journal.Commands[i]
		if !preparing && cmd.Format != nil && !cmd.Format.finished() && !d.ackQueued(cmd.ID) {
			return cmd
		}
		job := cmd.Deletion
		if job != nil && preparing == (cmd.Pending && len(job.Payload.RecordingIDs) > 1) &&
			job.Processed < len(job.Payload.RecordingIDs) && !d.ackQueued(cmd.ID) {
			return cmd
		}
	}
	return nil
}

// run 收口两个根工作者。一条写路径串行处理实际删除，另一条只读核对批量接单。
func (d *deletionService) run(ctx context.Context) {
	defer close(d.done)
	// 设备停机时取消根上下文，接单检查和实际操作分别退出。
	// MQTT 断线只影响发送者，已准许的磁盘工作用同一根上下文继续。
	stopped := make(chan struct{})
	go func() {
		defer close(stopped)
		d.runQueue(ctx, d.prepare, true)
	}()
	d.runQueue(ctx, d.work, false)
	<-stopped
}

// runQueue 以持久状态为准，第一次启动与收到提交信号时均尝试恢复。
func (d *deletionService) runQueue(ctx context.Context, wake chan struct{}, preparing bool) {
	notifyDeletion(wake)
	for {
		select {
		// 结束该连接的等待不会终止根删除任务。
		// 后续等待对象将在成功连接后重新创建。
		case <-ctx.Done():
			return
		// 信号是边缘提示，本轮可以消费已在启动时读到的恢复记录。
		case <-wake:
		}
		// 同一个唤醒可能覆盖多次提交，连续处理到当前队列没有可执行项。
		// 失去 MQTT 确认时工作者等待通知，避免高频轮询和不断创建替代线程。
		for ctx.Err() == nil && d.advance(ctx, preparing) {
		}
	}
}

// advance 取出独立任务快照。实际 I/O 在锁外，但每个进度包都在继续下一批前提交。
func (d *deletionService) advance(ctx context.Context, preparing bool) bool {
	d.mu.Lock()
	if d.failure != nil {
		d.mu.Unlock()
		return false
	}
	cmd := d.nextDeletion(preparing)
	// 当相应阶段仍未收到传输确认，直接交回工作槽等待发送器。
	// 仅用持久日志决定能否执行，避免单纯依赖 MQTT 库回调时序。
	if cmd == nil {
		d.mu.Unlock()
		return false
	}
	// TF 读写期间不持有控制日志锁，避免设备忙时拖慢正常接单。
	// 清单进入日志后只读，可以借给下一轮执行使用。
	// 返回后以 reqId 重新寻找条目，期间底层命令切片可能被新任务替换。
	if cmd.Format != nil {
		id, pending, job := cmd.ID, cmd.Pending, *cmd.Format
		d.mu.Unlock()
		return d.advanceFormat(ctx, id, pending, job)
	}
	id, job := cmd.ID, *cmd.Deletion
	d.mu.Unlock()

	if preparing {
		// 批量预检独立运行，上一清单的文件操作耗时不会阻住新早回执。
		// 探测错误或换卷会回失败。
		// 预检之后仍可能发生拔卡，所以真正执行前必须再验当前目录。
		code := d.preflight(job.Payload.VolumeID)
		return ctx.Err() == nil && d.finishDeletion(id, code, code == "")
	}
	// 根层上下文也是文件操作可以退出的边界。
	// 切出的另一个只读清单与原日志顺序一致，不生成新的录像身份。
	ids := job.Payload.RecordingIDs
	if len(ids) == 1 {
		// 单段晚回执依赖唯一录像工作者实际完成。
		// 根取消时保留原接单日志，重启可重新核对当前介质和索引。
		for code := range d.execute(ctx, job.Payload.VolumeID, ids) {
			return ctx.Err() == nil && d.finishDeletion(id, code, false)
		}
		return false
	}

	// 从最后一次已持久保存的结果之后继续。
	// 待发送的结果即使 MQTT 离线也继续写入卡外日志。
	// 冷路径只打开一次 Store，迭代输出让设备仍能逐批保存结果。
	// 单个处理中分包的失败码在本地受固定上限控制。
	offset := job.Processed
	codes := make([]string, 0, deletionChunk)
	for code := range d.execute(ctx, job.Payload.VolumeID, ids[offset:]) {
		// 取消发生时不将关机本身写成录像删除失败。
		// 已提交包完整保留，未提交位置在恢复后重新核实。
		if ctx.Err() != nil {
			return false
		}
		codes = append(codes, code)
		// 凑满一包或达到结束位置立即提交。
		// 提交成功才能进入下一包，保持恢复水位和实际进度一致。
		end := offset + len(codes)
		if len(codes) == deletionChunk || end == len(ids) {
			if !d.saveDeletionProgress(id, ids[offset:end], codes, len(ids), offset) {
				return false
			}
			offset, codes = end, codes[:0]
		}
	}
	return ctx.Err() == nil
}

// finishDeletion 记录单段真实结果或多段的接单结果。接单失败从未启动磁盘删除。
func (d *deletionService) finishDeletion(id, code string, keepJob bool) bool {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.failure != nil {
		return false
	}
	// 单段执行结束或多段预检失败后只保留最终 ACK。
	// 批量预检通过仍要保留清单，等早 DONE 的 PUBACK 出队后才开始磁盘工作。
	if !keepJob {
		d.journal.find(id).Deletion = nil
	}
	ok := code == ""
	if ok {
		code = "DONE"
	}
	// 最终回执和其排队状态作为同一文件写出。
	// 写失败由主控错误路径收口，本次 failure 在磁盘恢复前不清除。
	d.failure = d.journal.finish(id, ok, code)
	notifyDeletion(d.send)
	return d.failure == nil
}

// saveDeletionProgress 原子保存完整报文和累计进度。写失败后由日志恢复重新核对介质。
func (d *deletionService) saveDeletionProgress(id string, ids, codes []string, total, offset int) bool {
	// 编码和时间采样在锁外进行，同一任务只有一个执行者分配进度水位。
	// 原包一旦入日志就只读，重连不随时钟变化。
	packet, err := makeDeletionEvent(id, ids, codes, total, offset)
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.failure != nil {
		return false
	}
	if err == nil {
		job := d.journal.find(id).Deletion
		// 进度与待发送字节共用提交点。
		// 写入失败留下此前有效的磁盘状态，恢复后按原任务重新核对可重复执行的项。
		job.Processed = offset + len(ids)
		job.Reports = append(job.Reports, packet)
		// 持久游标保存后才尝试唤醒依赖此状态的后台。
		// 本地同步失败必须向上返回，由下次启动重新验证完整日志。
		err = d.journal.save()
	}
	// 失败后禁止纯内存游标继续推进。
	// 通知活跃发送循环能够使已有连接感知日志故障。
	d.failure = err
	notifyDeletion(d.send)
	return err == nil
}

// sendPending 是每次 MQTT 连接的唯一删除发送者，ACK 优先于实际进度。
// PUBACK 后推进原包游标。掉线时留下完整原字节，重连继续发送。
func (d *deletionService) sendPending(ctx context.Context, client mqtt.Client, topics cubee.Topics) error {
	for {
		d.mu.Lock()
		if d.failure != nil {
			err := d.failure
			d.mu.Unlock()
			return err
		}
		// 所有旧 ACK 先于实际进度，以便同一请求早 DONE 先被平台确认。
		// 发布在锁外进行，期间新状态最多追加到原队列，不改变本次已经取出的队首项。
		// 同一设备只有一个删除发送者会执行出队。
		var packet []byte
		// reqID 仅用于定位进度队列，ACK 使用全局命令出队顺序。
		// 业务成功位不参与消息 QoS 的选择。
		topic, reqID := topics.CommandAck, ""
		// 已保留的 ACK 阶段包含原始业务时间及同一个请求身份。
		// 在其成功前不取该任务的下一阶段结果。
		if len(d.journal.Outbox) != 0 {
			packet = d.journal.Outbox[0]
		} else {
			for _, cmd := range d.journal.Commands {
				if cmd.Deletion != nil && len(cmd.Deletion.Reports) != 0 {
					topic, reqID, packet = topics.Event, cmd.ID, cmd.Deletion.Reports[0]
					break
				}
				if cmd.Format != nil && len(cmd.Format.Reports) != 0 {
					topic, reqID, packet = topics.Event, cmd.ID, cmd.Format.Reports[0]
					break
				}
			}
		}
		d.mu.Unlock()
		// 无待发包时等待日志变化。取消只结束网络这一代，接单任务留在日志。
		// 下次连接从现存队首恢复，不重新创建消息和执行代次。
		if packet == nil {
			select {
			case <-ctx.Done():
				return ctx.Err()
			case <-d.send:
				continue
			}
		}
		// MQTT 调用使用单次的发送与传输确认预算。
		// Publish 失败就退出本连接，传输错误时不推进持久队列。
		send, cancel := context.WithTimeout(ctx, 5*time.Second)
		err := client.Publish(send, mqtt.Message{Topic: topic, Payload: packet, QoS: 1})
		cancel()
		if err != nil {
			return err
		}

		d.mu.Lock()
		// 同一个连接处理队首时没有第二个网络工作者并行出队。
		// 追加的下一包仍在原顺序中，出队提交不会跳过它。
		if reqID == "" {
			d.journal.Outbox = d.journal.Outbox[1:]
		} else {
			// 进度只从同一已选任务移除头包。
			// 最后一包确认后可以释放活动槽位，幂等缓存仍重放之前的 ACK。
			// PUBACK 与出队提交中间崩溃允许相同进度再次发送。
			cmd := d.journal.find(reqID)
			if job := cmd.Format; job != nil {
				job.Reports = job.Reports[1:]
				if len(job.Reports) == 0 && job.finished() {
					cmd.Format = nil
				}
			} else {
				job := cmd.Deletion
				job.Reports = job.Reports[1:]
				if len(job.Reports) == 0 && job.Processed == len(job.Payload.RecordingIDs) {
					cmd.Deletion = nil // 清单可释放，最新回执继续供应重投。
				}
			}
		}
		err = d.journal.save()
		if err != nil {
			d.failure = err
		}
		d.mu.Unlock()
		if err != nil {
			return err
		}
		// 只有持久化的 ACK 出队状态才能放行后续实际操作。
		// 两个工作者根据阶段各自检查需要启动的任务，确认信号本身不传递业务结果。
		notifyDeletion(d.work)
		notifyDeletion(d.prepare)
	}
}
