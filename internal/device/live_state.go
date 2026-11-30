// 直播命令日志在执行动作前持久记录接单与确认。
// 日志同时承担幂等缓存、已结束会话记录和离线确认发件箱。
// 容量不足时停止接纳新动作，避免执行后无法保存最终结果。
package device

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

var errControlState = errors.New("durable control state unavailable")
var errControlCapacity = errors.New("control command admission capacity unavailable")

// 命令、发件箱、单个确认及整个文件各有独立上限。
// 接纳时同时预留最终确认需要的条目和字节空间。
const maxLiveCommands = 128
const maxLiveOutbox = 64
const maxLiveAckBytes = 1024
const maxLiveStateBytes = 256 * 1024

// savedLiveCommand 保存一个 reqId 的幂等身份及最新业务阶段。
// Fingerprint 只包含命令类型和压缩载荷的摘要，不保存短期 Token。
// Pending 为真时必须保留记录，直到执行产生最终结果。
type savedLiveCommand struct {
	ID string `json:"id"`
	// Fingerprint 用于发现同一 reqId 被换成不同操作内容。
	Fingerprint string `json:"fingerprint"`
	Kind        string `json:"kind"`
	Session     string `json:"session,omitempty"`
	// Pending 区分已接单的异步动作和已经结束的业务结果。
	Pending bool `json:"pending"`
	// IssuedAt 来自平台命令时间；旧格式没有该值时保持零。
	IssuedAt int64 `json:"issuedAt,omitempty"`
	// Updated 为本地确认更新时间，不用来推断平台命令先后。
	Updated int64 `json:"updated"`
	// Ack 是可原样重放的最新业务确认。
	Ack json.RawMessage `json:"ack"`
	// Deletion 保留录像删除清单及未确认的进度报文，后台任务结束并发送后才清除。
	Deletion *recordingDeletionJob `json:"deletion,omitempty"`
	// Format 保留格式化任务和未确认的实际结果，避免重试再次擦除介质。
	Format *storageFormatJob `json:"format,omitempty"`
}

// liveJournal 是受版本和容量约束的持久控制状态。
// 由设备控制循环串行访问，内部不额外加锁。
// path 不参与 JSON，只指定同目录原子替换的目标文件。
type liveJournal struct {
	// SchemaVersion 写出版本 3，读取兼容版本 1/2。
	SchemaVersion int `json:"schemaVersion"`
	// CameraAllowed 是用户持久许可，实际可用状态还需真实启动验证。
	CameraAllowed bool `json:"cameraAllowed"`
	// MicrophoneAllowed 是全局采集许可；缺字段的旧日志默认许可，但不自动采集。
	MicrophoneAllowed *bool `json:"microphoneAllowed,omitempty"`
	// Commands 保留正在执行或仍需幂等保护的命令。
	Commands []savedLiveCommand `json:"commands"`
	// Closed 记录最多 512 个已结束观看，阻止旧会话重新开启。
	Closed []string `json:"closed"`
	// Outbox 保存尚未获得 MQTT 发布确认的业务 ACK。
	Outbox []json.RawMessage `json:"outbox"`
	// RetiredThrough 为已淘汰平台命令时间的水位，防止旧命令再次执行。
	RetiredThrough int64 `json:"retiredThrough,omitempty"`
	// LegacyRetired 保护没有平台时间的旧格式命令身份。
	LegacyRetired []string `json:"legacyRetired,omitempty"`
	// FormattedMount 记录实际完成格式化介质的新卷身份，供重启重新核验。
	FormattedMount *storage.MountIdentity `json:"formattedMount,omitempty"`
	path           string
}

// loadLiveJournal 从绝对路径有界恢复控制日志。
// 文件不存在时创建内存初值，损坏、超限或不支持版本时失败。
// 旧格式会升级为版本 2，但不会伪造其缺失的命令时间。
// 载入的每个确认、身份和容量都须重新校验。
func loadLiveJournal(path string) (*liveJournal, error) {
	// 持久状态位置必须明确。
	// 相对路径会随启动目录变化，不能用于可靠接单。
	if !filepath.IsAbs(path) {
		return nil, errors.New("absolute control_state_file is required for live commands")
	}
	// 新日志默认许可开启，但实际可用性仍须探测。
	// 版本初值与写出格式保持一致。
	journal := &liveJournal{SchemaVersion: 3, CameraAllowed: true, path: path}
	file, err := os.Open(path)
	// 只有文件确实不存在才使用初值。
	// 权限错误或损坏不能冒充首次启动。
	if errors.Is(err, os.ErrNotExist) {
		return journal, nil
	}
	if err != nil {
		return nil, errors.New("cannot open control journal")
	}
	// 文件读取最多预算加一字节。
	// 同时检查关闭错误，避免接纳不完整状态。
	data, readErr := io.ReadAll(io.LimitReader(file, maxLiveStateBytes+1))
	closeErr := file.Close()
	if readErr != nil || closeErr != nil || len(data) > maxLiveStateBytes {
		return nil, errors.New("cannot read bounded control journal")
	}
	if err := cubee.DecodeJSON(data, journal); err != nil || (journal.SchemaVersion != 1 && journal.SchemaVersion != 2 && journal.SchemaVersion != 3) || len(journal.Commands) > maxLiveCommands || len(journal.Outbox) > maxLiveOutbox || len(journal.Closed) > 512 || len(journal.LegacyRetired) > maxLiveCommands || journal.RetiredThrough < 0 || journal.RetiredThrough > 253402300799 {
		return nil, errors.New("invalid control journal")
	}
	journal.path = path
	// 兼容旧输入后统一写新版。
	// 旧命令缺失的时间保持零，不自行补造。
	journal.SchemaVersion = 3
	// 命令表与旧格式退役表共享身份去重集合。
	// 缺少时间的活跃及退役记录共用有限预算，防止迁移后无限增长。
	seen := make(map[string]bool)
	// 退役身份和现存命令共享去重检查。
	// 旧格式防重放集合不能重复占据预算。
	for _, id := range journal.LegacyRetired {
		if len(id) == 0 || len(id) > 256 || seen[id] {
			return nil, errors.New("invalid retired legacy command")
		}
		seen[id] = true
	}
	legacyCount := len(journal.LegacyRetired)
	for _, c := range journal.Commands {
		// 没有平台时间的命令纳入旧格式预算。
		// 此预算与可回收的新命令历史分别处理。
		if c.IssuedAt == 0 {
			legacyCount++
		}
		if legacyCount > maxLiveCommands {
			return nil, errors.New("invalid legacy command budget")
		}
		if len(c.ID) == 0 || len(c.ID) > 256 || seen[c.ID] || len(c.Fingerprint) != 64 || len(c.Kind) > 64 || len(c.Session) > 128 || len(c.Ack) > maxLiveAckBytes || c.IssuedAt < 0 || c.IssuedAt > 253402300799 {
			return nil, errors.New("invalid saved command")
		}
		// 每条最新确认必须属于对应 reqId。
		// 不信任磁盘内原始 JSON 的字段内容。
		var ack cubee.CommandAck
		if err := cubee.DecodeJSON(c.Ack, &ack); err != nil || ack.SchemaVersion != 1 || ack.RequestID != c.ID || len(ack.Code) > 64 || ack.Message != "" {
			return nil, errors.New("invalid stored acknowledgement")
		}
		seen[c.ID] = true
	}
	// 磁盘文件也属于外部输入，发件箱中的 ACK 必须重新解码校验。
	// 不因文件位于本机就跳过字段、长度或版本约束。
	for _, ack := range journal.Outbox {
		var checked cubee.CommandAck
		if err := cubee.DecodeJSON(ack, &checked); err != nil || checked.SchemaVersion != 1 || len(checked.RequestID) == 0 || len(checked.RequestID) > 256 || len(checked.Code) > 64 || checked.Message != "" {
			return nil, errors.New("invalid acknowledgement outbox input")
		}
		// 发件箱既限制单条长度，也限制总条数。
		// 有效 JSON 仍可能超出资源预算。
		if len(ack) == 0 || len(ack) > maxLiveAckBytes {
			return nil, errors.New("invalid saved acknowledgement")
		}
	}
	return journal, nil
}

// save 把完整控制状态写入私有文件并原子替换。
// 临时文件与目标同目录，先同步文件内容，再 rename。
// 替换后同步父目录，使目录项提交也进入持久化边界。
// 任何持久化失败均包装为 errControlState，供外层停止控制。
func (j *liveJournal) save() error {
	// 保存前检查真实编码大小。
	// 结构内切片有限不保证转义后仍在字节上限内。
	data, err := json.Marshal(j)
	if err != nil || len(data) > maxLiveStateBytes {
		return fmt.Errorf("%w: control journal exceeds budget", errControlState)
	}
	// 事务文件与目标位于同一目录。
	// 确保 rename 不跨文件系统。
	directory := filepath.Dir(j.path)
	if err := os.MkdirAll(directory, 0700); err != nil {
		return fmt.Errorf("%w: cannot create private control state directory", errControlState)
	}
	// 权限从创建事务时就收紧，避免未提交内容被其他用户读取。
	// 无论成功失败，临时名称都由 defer 尝试清理。
	file, err := os.CreateTemp(directory, ".cubee-control-*")
	if err != nil {
		return fmt.Errorf("%w: cannot create control transaction", errControlState)
	}
	// 临时名称仅属于本次事务。
	// 已提交后 Remove 无需影响目标文件。
	name := file.Name()
	defer os.Remove(name)
	// 内容写入前先落实私有权限。
	// 失败不继续持久化敏感控制状态。
	if err := file.Chmod(0600); err != nil {
		file.Close()
		return fmt.Errorf("%w: cannot restrict control transaction", errControlState)
	}
	// 先写完数据，再同步文件。
	// 仅 Close 不足以保证内容提交。
	if _, err = file.Write(data); err == nil {
		err = file.Sync()
	}
	closeErr := file.Close()
	if err != nil || closeErr != nil {
		return fmt.Errorf("%w: cannot persist control transaction", errControlState)
	}
	// 完整事务一次替换目标。
	// 失败保留原文件，不先删除旧日志。
	if err := os.Rename(name, j.path); err != nil {
		return fmt.Errorf("%w: cannot commit control transaction", errControlState)
	}
	// 同步父目录覆盖 rename 的目录项持久化。
	// 不能只同步新文件内容就宣称提交完成。
	dir, err := os.Open(directory)
	if err != nil {
		return fmt.Errorf("%w: cannot open control directory for durability", errControlState)
	}
	syncErr := dir.Sync()
	closeErr = dir.Close()
	if syncErr != nil || closeErr != nil {
		return fmt.Errorf("%w: cannot sync control directory", errControlState)
	}
	return nil
}

// liveFingerprint 为命令类型、载荷和入房授权生成摘要，日志不保存原始凭据。
// 压缩消除无意义空白，但不会重新排序对象键。
// 类型与载荷之间加入零字节，避免拼接边界产生歧义。
func liveFingerprint(e cubee.Envelope) string {
	var compact bytes.Buffer
	// 只消除空白，不宣称对象键重排后的内容完全等价。
	// 无效 JSON 无法形成有效指纹。
	if err := json.Compact(&compact, e.Payload); err != nil {
		return ""
	}
	if len(e.MediaConnection) != 0 {
		compact.WriteByte(0)
		if err := json.Compact(&compact, e.MediaConnection); err != nil {
			return ""
		}
	}
	hash := sha256.Sum256(append([]byte(e.Type+"\x00"), compact.Bytes()...))
	return hex.EncodeToString(hash[:])
}

// find 按 reqId 查找日志中现存命令并返回内部条目。
// 返回指针只供当前串行操作使用，切片增删后不能继续持有。
func (j *liveJournal) find(id string) *savedLiveCommand {
	for i := range j.Commands {
		if j.Commands[i].ID == id {
			return &j.Commands[i]
		}
	}
	return nil
}

// ackBytes 为指定请求编码当前业务阶段的确认。
// 时间记录生成确认的本地 Unix 秒，不替代平台签发命令的时间。
// 不把硬件细节、凭据或原始载荷放入错误消息。
func (j *liveJournal) ackBytes(id string, ok bool, code string) ([]byte, error) {
	return json.Marshal(cubee.CommandAck{SchemaVersion: 1, RequestID: id, OK: ok, Code: code, Timestamp: time.Now().Unix()})
}

// enqueue 将确认副本放入有界发件箱。
// 完全相同的字节只保存一份，避免重放消耗重复容量。
// 复制载荷后取得所有权，调用方可以复用原缓冲区。
func (j *liveJournal) enqueue(ack []byte) error {
	// 精确重复确认不消耗新槽位。
	// 不同阶段的确认不能仅按 reqId 去重。
	for _, old := range j.Outbox {
		if bytes.Equal(old, ack) {
			return nil
		}
	}
	// 满队列明确失败，不覆盖最早结果。
	// 新动作必须在执行前处理容量不足。
	if len(j.Outbox) >= maxLiveOutbox {
		return fmt.Errorf("%w: acknowledgement outbox exhausted", errControlState)
	}
	j.Outbox = append(j.Outbox, append([]byte(nil), ack...))
	return nil
}

// replacement returns a reclaimable row, never an in-flight action or an
// unconfirmed result. The watermark uses platform command time, not board time.
// replacement 在命令表满时寻找可安全回收的最老条目。
// 新命令必须晚于已淘汰时间水位，并且不能复用旧格式保护身份。
// 正在执行、结果待确认或观看仍活跃的成功启动记录不能淘汰。
// 没有安全候选时返回容量错误，调用方不执行硬件动作。
func (j *liveJournal) replacement(e cubee.Envelope) (int, error) {
	// 没有可信平台时间就不能确定安全回收范围。
	// 返回容量错误，不用设备当前时间替代。
	if e.Timestamp == nil || *e.Timestamp <= 0 {
		return -1, errControlCapacity
	}
	for _, id := range j.LegacyRetired {
		if id == e.RequestID {
			return -1, errControlCapacity
		}
	}
	// 水位及更早的消息全部拒绝重新接纳。
	// 宁可明确 BUSY，也不能重放真实动作。
	if int64(*e.Timestamp) <= j.RetiredThrough {
		return -1, errControlCapacity
	}
	// 未达条目上限也要先检查水位。
	// 空槽位不能让过时操作绕过防重放。
	if len(j.Commands) < maxLiveCommands {
		return -1, nil
	}
	// 发件箱中的 reqId 仍有确认待发送，不能删除其幂等记录。
	// 先构建索引，再逐条选择候选，保持明确的回收边界。
	unconfirmed := make(map[string]bool, len(j.Outbox))
	for _, raw := range j.Outbox {
		var ack cubee.CommandAck
		if err := json.Unmarshal(raw, &ack); err != nil {
			return -1, fmt.Errorf("%w: invalid queued acknowledgement", errControlState)
		}
		unconfirmed[ack.RequestID] = true
	}
	// 候选按命令平台时间选择最早可回收项。
	// 不使用设备确认时间排序。
	candidate := -1
	for i, c := range j.Commands {
		// 在途与未确认结果都保留其幂等记录。
		// 新命令不能比被淘汰项更旧。
		if c.Pending || c.Deletion != nil || c.Format != nil || unconfirmed[c.ID] || c.IssuedAt >= int64(*e.Timestamp) {
			continue
		}
		// DONE means publishing is ready, not that this viewing has ended.
		if (c.Kind == "startLive" || c.Kind == "startPlayback") && !j.isClosed(c.Session) {
			var ack cubee.CommandAck
			if err := json.Unmarshal(c.Ack, &ack); err != nil {
				return -1, fmt.Errorf("%w: invalid viewing acknowledgement", errControlState)
			}
			// 成功 startLive 的 DONE 仍可能对应活跃观看。
			// 只有会话结束后才能回收这种记录。
			if ack.OK {
				continue
			}
		}
		if c.IssuedAt == 0 && len(j.LegacyRetired) >= maxLiveCommands {
			continue
		}
		// 没有安全候选就拒绝接单。
		// 不能强行删除受保护项凑容量。
		if candidate < 0 || c.IssuedAt < j.Commands[candidate].IssuedAt {
			candidate = i
		}
	}
	if candidate < 0 {
		return -1, errControlCapacity
	}
	return candidate, nil
}

// pendingCount 统计仍需最终结果的已接纳动作。
// 该值参与发件箱槽位与文件字节的预留计算。
func (j *liveJournal) pendingCount() int {
	count := 0
	for _, c := range j.Commands {
		if c.Pending {
			count++
		}
	}
	return count
}

// record 以事务方式接纳命令或记录同步结果。
// 先检查未来最终确认的容量，再在独立切片副本上构造新状态。
// 只有文件成功提交后才替换当前内存日志。
// 失败时不得把尚未落盘的接单结果当作已授权执行。
func (j *liveJournal) record(e cubee.Envelope, session string, ok bool, code string) error {
	return j.recordWithDeletion(e, session, ok, code, nil)
}

// recordWithDeletion 让接单回执与删除清单作为同一原子提交落在卡外。
func (j *liveJournal) recordWithDeletion(e cubee.Envelope, session string, ok bool, code string, job *recordingDeletionJob) error {
	return j.recordStorageJob(e, session, ok, code, job, nil)
}

// recordStorageJob 原子提交接单确认以及相应的卡外任务。
func (j *liveJournal) recordStorageJob(e cubee.Envelope, session string, ok bool, code string, job *recordingDeletionJob, format *storageFormatJob) error {
	old := j.find(e.RequestID)
	// 只有成功 ACCEPTED 才占未来最终结果预算。
	// 同步拒绝和已完成结果不预留异步动作。
	pending := code == "ACCEPTED" && ok
	reserved := j.pendingCount()
	// 重写同一进行中动作先扣除旧预留。
	// 避免同一 reqId 被重复计入未来槽位。
	if old != nil && old.Pending {
		reserved--
	}
	if pending {
		reserved++
	}
	// Every admitted action owns room for its eventual final ACK, even offline.
	if len(j.Outbox)+1+reserved > maxLiveOutbox {
		return errControlCapacity
	}
	// 先完成所有容量判断，再构造候选事务。
	// 失败时当前状态保持原样。
	replace := -1
	if old == nil {
		var err error
		replace, err = j.replacement(e)
		if err != nil {
			return err
		}
	}
	ack, err := j.ackBytes(e.RequestID, ok, code)
	if err != nil {
		return err
	}
	// Leave room for the longer failure code of a pending action as well.
	// 为后续较长失败码留余量。
	// 接单短确认不能耗尽最终失败的单条预算。
	if len(ack)+64 > maxLiveAckBytes {
		return errControlCapacity
	}
	// 浅拷贝后再复制会变更的切片，隔离候选事务与当前状态。
	// 不可在保存失败后留下部分淘汰或部分接单的内存结果。
	next := *j
	next.Commands = append([]savedLiveCommand(nil), j.Commands...)
	next.Outbox = append([]json.RawMessage(nil), j.Outbox...)
	next.LegacyRetired = append([]string(nil), j.LegacyRetired...)
	if old == nil {
		// 只在副本内移除已选候选。
		// 持久化前原日志仍可重放旧结果。
		if replace >= 0 {
			retired := next.Commands[replace]
			if retired.IssuedAt == 0 {
				// Schema 1 has no command time. Keep these bounded original IDs
				// permanently instead of guessing a cutoff from device ACK time.
				next.LegacyRetired = append(next.LegacyRetired, retired.ID)
			} else if retired.IssuedAt > next.RetiredThrough {
				next.RetiredThrough = retired.IssuedAt
			}
			next.Commands = append(next.Commands[:replace], next.Commands[replace+1:]...)
		}
		next.Commands = append(next.Commands, savedLiveCommand{ID: e.RequestID, Fingerprint: liveFingerprint(e), Kind: e.Type, Session: session, IssuedAt: int64(*e.Timestamp)})
	}
	// 副本切片发生变化后重新查找条目。
	// 不能沿用指向旧切片的指针。
	old = next.find(e.RequestID)
	if err := next.enqueue(ack); err != nil {
		return err
	}
	old.Ack = ack
	if job != nil {
		old.Deletion = job
	}
	if format != nil {
		old.Format = format
	}
	old.Pending = pending
	old.Updated = time.Now().Unix()
	data, err := json.Marshal(&next)
	if err != nil {
		return fmt.Errorf("%w: cannot encode command transaction", errControlState)
	}
	// Reserve bytes as well as slots: a final result replaces the cached ACK
	// and adds an outbox copy. Viewing cleanup may also add an ended-session ID.
	// 最终确认可能同时占缓存和发件箱两份。
	// 额外保留结束会话标识的编码空间。
	reservedBytes := reserved * (2*maxLiveAckBytes + 260)
	for _, c := range next.Commands {
		if c.Format != nil {
			reservedBytes += storageFormatEventBudget
			for _, packet := range c.Format.Reports {
				reservedBytes -= len(packet)
			}
		}
		if c.Deletion != nil {
			reservedBytes += deletionProgressBudget
			for _, packet := range c.Deletion.Reports {
				reservedBytes -= len(packet)
			}
		}
		if (c.Kind == "startLive" || c.Kind == "startPlayback") && !c.Pending && !next.isClosed(c.Session) {
			reservedBytes += 260
		}
	}
	if len(data)+reservedBytes+maxLiveAckBytes > maxLiveStateBytes {
		return errControlCapacity
	}
	// 持久提交是接单成立的最后边界。
	// 失败不发布候选内存状态。
	if err := next.save(); err != nil {
		return err
	}
	// 只在磁盘提交成功后切换整个内存视图。
	// 调用者此后才可开始实际动作。
	*j = next
	return nil
}

// finish 将已接单命令转为最终业务结果并保存。
// 已经结束的命令保持原结果，重复完成不会覆盖已有确认。
// 新确认入队后与命令状态一起持久化，离线时可继续补发。
func (j *liveJournal) finish(id string, ok bool, code string) error {
	old := j.find(id)
	if old == nil {
		return errors.New("cannot finish unknown command")
	}
	// 已结束记录保持原最终结果。
	// 重复清理不能把 DONE 改成另一阶段。
	if !old.Pending {
		return nil
	}
	if len(j.Outbox) >= maxLiveOutbox {
		return fmt.Errorf("%w: acknowledgement capacity exhausted", errControlState)
	}
	ack, err := j.ackBytes(id, ok, code)
	if err != nil {
		return err
	}
	if err := j.enqueue(ack); err != nil {
		return err
	}
	// 确认字节与 Pending 同时推进，避免最新阶段与缓存结果不一致。
	old.Ack = ack
	old.Pending = false
	old.Updated = time.Now().Unix()
	// 业务阶段与发件箱作为同一文件提交。
	return j.save()
}

// isClosed 检查观看身份是否已经结束。
// 此集合用于拒绝旧观看再次启动，与某次 MQTT 连接无关。
func (j *liveJournal) isClosed(session string) bool {
	for _, old := range j.Closed {
		if old == session {
			return true
		}
	}
	return false
}

// closeSession 记住已结束的非空观看身份。
// 重复关闭不新增条目，达到 512 项时淘汰最老身份。
// 本函数只修改内存，调用方负责提交日志。
func (j *liveJournal) closeSession(session string) {
	if session == "" || j.isClosed(session) {
		return
	}
	if len(j.Closed) == 512 {
		// 关闭集合按固定容量滚动。
		// 只移除最旧项，不在实时路径无限增长。
		j.Closed = j.Closed[1:]
	}
	j.Closed = append(j.Closed, session)
}

// recoverPending 将重启前残留的观看和未完成动作收口。
// 旧的成功接单不授权设备在重启后自动续播。
// 先持久标记会话结束，再为未完成动作补 SESSION_ENDED。
// 原本已经完成的结果保持不变，供重复请求重放。
func (j *liveJournal) recoverPending() error {
	// Completed admission does not authorize resuming a viewing after restart.
	for _, c := range j.Commands {
		if c.Kind == "startLive" || c.Kind == "startPlayback" {
			var ack cubee.CommandAck
			if json.Unmarshal(c.Ack, &ack) == nil && ack.OK && (ack.Code == "ACCEPTED" || ack.Code == "DONE") {
				j.closeSession(c.Session)
			}
		}
	}
	if err := j.save(); err != nil {
		return err
	}
	// 恢复逐条完成 Pending。
	// 每个结果都进入有界持久发件箱。
	for i := range j.Commands {
		c := j.Commands[i]
		if !c.Pending {
			continue
		}
		if c.Kind == "startLive" || c.Kind == "startPlayback" {
			j.closeSession(c.Session)
		}
		// 重启残留动作一律结束，不重新取得硬件。
		// 失败中止恢复，避免部分保证被当作全部成功。
		if err := j.finish(c.ID, false, "SESSION_ENDED"); err != nil {
			return err
		}
	}
	return nil
}
