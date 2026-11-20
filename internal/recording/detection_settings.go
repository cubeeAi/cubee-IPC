// 通道属性属于录像分析策略；硬件通道与规则坐标继续由本机配置决定。
package recording

import (
	"bytes"
	"encoding/json"
	"errors"
)

// ErrDetectionChannel 区分产品合同范围内、但此单摄设备没有的通道。
var ErrDetectionChannel = errors.New("video detection channel unavailable")

// DetectionSettings 保存整份物模型数组。单摄板只有零号通道；空数组与关闭通道可区分。
// 类型顺序保留在回报中，执行时才转成掩码。值副本可安全跨属性事务传递。
type DetectionSettings struct {
	present     bool      // 是否有零号通道这一行，显式空数组必须能够清除旧选择。
	enabled     bool      // 关闭许可后仍可编辑和保存下一次启用时的参数。
	types       [4]string // 空串为未占用项，合法枚举不包含空串。
	sensitivity int       // 平台指定的基准；自动模式的确认帧数只保存在分析工作者内。
	auto        bool      // 启用时按各类孤立命中调节新事件的确认帧数。
}

// DefaultDetectionSettings 迁移旧本地开关和三种目标，默认 50 对应均衡档，平台继续回读原始数值。
func DefaultDetectionSettings(enabled bool) DetectionSettings {
	return DetectionSettings{present: true, enabled: enabled, types: [4]string{"person", "vehicle", "pet"}, sensitivity: 50}
}

// detectionChannelJSON 按物模型字段编码，false、0 和空类型数组均有明确语义。
type detectionChannelJSON struct {
	Channel     int      `json:"channel"`         // 平台逻辑通道号，和硬件 VPSS 通道编号独立。
	Enabled     bool     `json:"enabled"`         // 该通道的分析许可。
	Types       []string `json:"types"`           // [] 表示清除全部检测类型。
	Sensitivity int      `json:"sensitivity"`     // 明确的零仍是有效门槛。
	Auto        bool     `json:"autoSensitivity"` // 返回当前选择，供平台下次完整替换。
}

// MarshalJSON 用完整值回报与持久化，任何一项的更新都按顶层数组整体替换。
func (s DetectionSettings) MarshalJSON() ([]byte, error) {
	if !s.present {
		return []byte("[]"), nil
	}
	types := []string{} // 无选中类型也必须编码成 JSON 数组。
	for _, name := range s.types {
		if name != "" {
			types = append(types, name)
		}
	}
	return json.Marshal([]detectionChannelJSON{{0, s.enabled, types, s.sensitivity, s.auto}})
}

// targetBit 对应本地 CCP1 的三种目标和一个移动标志，未知平台枚举返回零。
func targetBit(name string) byte {
	switch name {
	case "person":
		return 1
	case "vehicle":
		return 2
	case "pet":
		return 4
	case "motion":
		return 8
	}
	return 0
}

// UnmarshalJSON 让启动恢复和 MQTT 接单使用同一校验；只有整份合法才替换接收者。
// 灵敏度和自动开关在物模型中可选，缺项采用基准值，显式 null 不能冒充默认。
func (s *DetectionSettings) UnmarshalJSON(raw []byte) error {
	var rows []map[string]json.RawMessage
	invalid := errors.New("invalid detectionSettings")
	if len(raw) > 16384 || json.Unmarshal(raw, &rows) != nil || rows == nil || len(rows) > 16 {
		return invalid
	}
	var next DetectionSettings // 先构造候选，禁止无效的第二行覆盖已经生效的第一行。
	var seen [16]bool          // 数组按通道寻址，重复通道没有确定的覆盖顺序。
	unsupported := false
	for _, fields := range rows {
		row := detectionChannelJSON{Sensitivity: 50} // 每行单独初始化，上一行的字段不能泄入当前行。
		if fields["channel"] == nil || fields["enabled"] == nil || fields["types"] == nil {
			return invalid
		}
		// 精确核对字段名及 JSON 类型。避免零值、null 或大小写别名越过输入边界。
		for name, v := range fields {
			var dst any
			switch name {
			case "channel":
				dst = &row.Channel
			case "enabled":
				dst = &row.Enabled
			case "types":
				dst = &row.Types
			case "sensitivity":
				dst = &row.Sensitivity
			case "autoSensitivity":
				dst = &row.Auto
			default:
				return invalid
			}
			if bytes.Equal(bytes.TrimSpace(v), []byte("null")) || json.Unmarshal(v, dst) != nil {
				return invalid
			}
		}
		if row.Channel < 0 || row.Channel >= len(seen) || seen[row.Channel] || row.Sensitivity < 0 || row.Sensitivity > 100 || len(row.Types) > 4 {
			return invalid
		}
		seen[row.Channel] = true // 到此为止通道号已安全落在合同的固定范围。
		for _, name := range row.Types {
			if targetBit(name) == 0 {
				return invalid
			}
		}
		if row.Channel != 0 {
			unsupported = true // 继续核对其余类型和通道，区分合法的异板配置与坏报文。
			continue
		}
		next = DetectionSettings{present: true, enabled: row.Enabled, sensitivity: row.Sensitivity, auto: row.Auto}
		copy(next.types[:], row.Types) // 持久状态独占有限的数组，调用者无法再改其顺序。
	}
	if unsupported {
		return ErrDetectionChannel
	}
	*s = next
	return nil
}

// detectionPolicy 是单个运行中录像代际的有效配置；掩码为零时释放分析硬件。
type detectionPolicy struct {
	mask        byte // 零时无需 VPSS 通道；按位组合允许多个目标共用一次 NPU 执行。
	sensitivity int  // 运行档位取 0、50、100；原始百分比仅由持久属性持有。
	auto        bool // 时间确认在按 PTS 消费有效观察的工作者执行。
}

// policy 转换成执行参数，关闭时仍在持久属性中保留用户选好的类型和灵敏度。
func (s DetectionSettings) policy() detectionPolicy {
	p := detectionPolicy{sensitivity: 50, auto: s.auto} // 设备端只持有执行档和自动开关，原物模型值仍归属性对象。
	// 同档内调节原始值只更新持久属性，已有观察不会重新预热。
	if s.sensitivity <= 33 {
		p.sensitivity = 0
	} else if s.sensitivity >= 67 {
		p.sensitivity = 100
	}
	if s.enabled {
		for _, name := range s.types {
			p.mask |= targetBit(name) // 同一分析帧可同时选物体与帧差，重复类型合并为同一位。
		}
	}
	return p
}

// entryScores 定义固件的三个档位，依次对应人、车、宠物。零号槽不在线协议中使用。
// 数值是模型百分制分数；同一个 MQTT 原值在三类目标上可以有不同门槛。
func (p detectionPolicy) entryScores() [4]byte {
	switch p.sensitivity {
	case 0:
		return [4]byte{0, 80, 80, 60} // 减少误报档对猫狗使用单独的起报门槛。
	case 100:
		return [4]byte{0, 60, 60, 40} // 优先检出档在人车上仍保留 60 分的新事件下限。
	default:
		return [4]byte{0, 65, 70, 50} // 均衡档用于默认 50，车与人的门槛可分别标定。
	}
}

// continuationMargin 只对已经确认且空间关联成功的目标放宽十分；低分不能单独开事件。
const continuationMargin = 10

// sensitivityWindow 属于一个分析工作者。新策略、采集故障或时钟中断会清空整份历史。
type sensitivityWindow struct {
	last          uint64               // 上一次实际采集的微秒时钟，零值表示尚无观察。
	samples       int                  // 本自动窗口累计的有效观察数，帧里没有目标也计一次。
	classes       [5]detectionEvidence // 产品编号直接索引，第四项是没有空间框的通用移动。
	tracks, spare []confirmationTrack  // 轮换复用。每份最多保存当前 32 框及前次待续的 32 框。
	motionRun     int                  // 帧差沿用独立的面积、幅度和时间确认。
	motionStrong  bool                 // 本次连续运动过程中是否已经出现过强面积变化。
}

// detectionEvidence 只调整对应类别的新事件；已经确认的在场目标仍可按原身份接续。
type detectionEvidence struct {
	flashes int  // 当前窗口内已等完两次后续观察的孤立候选。
	clean   int  // 连续没有孤立候选的完整窗口数。
	strict  bool // 新事件改用连续三次命中。
}

// confirmationTrack 持有观察值的副本。votes 的低三位代表最近三次采样，最低位为本次。
type confirmationTrack struct {
	trackPosition      // 关联只保存上一次命中时的位置，缺样时不外推。
	votes         byte // 0b101 允许中间一拍未命中，0b111 才能通过严格确认。
	single        bool // 尚未得到第二次同目标支持，用于真正过期时统计干扰。
	confirmed     bool // 确认后持续到轨迹过期，自动策略收紧时无需再次起报。
}

// settle 每 90 次有效观察只结算一次；窗口内多个类别独立收紧、恢复。
func (e *detectionEvidence) settle() {
	if e.flashes >= 3 {
		e.strict = true // 收紧只影响此后的新轨迹，窗口结算前的结果已交付。
	}
	if e.flashes == 0 {
		e.clean = min(2, e.clean+1) // 安静窗口计数饱和，长时间运行的设备也不会累加溢出。
		if e.clean == 2 {
			e.strict = false
		}
	} else {
		e.clean = 0 // 一两次闪现虽不足以收紧，仍然打断连续恢复期。
	}
	e.flashes = 0 // 跨越窗口边界才到期的孤立候选计入下一个结算周期。
}

// filterMotion 保留帧差的强移动即时响应。自动模式只对局部弱变化要求重复采样。
func (w *sensitivityWindow) filterMotion(present, strong, auto bool) bool {
	e := &w.classes[4]
	if !present {
		if auto && w.motionRun == 1 && !w.motionStrong { // 弱变化消失后才知道它是一帧干扰，当前空场算有效观测。
			e.flashes++
		}
		w.motionRun, w.motionStrong = 0, false // 两段运动不能共用前一段留下的强证据。
		return false
	}
	w.motionRun = min(3, w.motionRun+1)       // 连续长度只需区分一帧、两帧及三帧以上。
	w.motionStrong = w.motionStrong || strong // 强移动已经确认后，随后的弱帧可维持同一运动区间。
	return !auto || w.motionStrong || w.motionRun >= 3 || (!e.strict && w.motionRun >= 2)
}

// filter 在完整的当前帧坐标上做双向最近邻关联，最后才压缩输出，避免同帧投两票。
// 非连续采集不能给新事件提供证据；同一位置允许缺一次有效观察，但总间隔最多 750 ms。
func (w *sensitivityWindow) filter(pts uint64, boxes []detectBox, strong byte, p detectionPolicy) []detectBox {
	if pts <= w.last || pts-w.last > 750000 { // 先比较时间顺序，再做无符号微秒差，避免时钟回退造成下溢。
		*w = sensitivityWindow{}
	}
	w.last = pts
	next := w.spare[:0] // 写下一代列表时保留上一代，以便每个候选独立反向匹配。
	var used [64]bool   // 每次旧轨迹至多被一个当前框继承。
	var keep [33]bool   // C 最多输出 32 个空间框，Go 可追加一个移动标记。
	entry := p.entryScores()
	motion := -1 // 负值表示 C 未报告运动，避免与下标零的目标混淆。
	for i, b := range boxes {
		if b.target == 4 {
			motion = i // 没有坐标的帧差在所有空间框完成关联后单独处理。
			continue
		}
		tr := confirmationTrack{single: true} // 未匹配的达标框从一票开始，是否属于干扰要等它过期。
		j := matchTrack(i, boxes, w.tracks, pts)
		if j >= 0 {
			prev := w.tracks[j].box
			// 小目标的位移还须在一个框尺度内，防止远隔的两个弱点落入全图位移门槛。
			if absDelta(b.foot.x, prev.foot.x) > max(b.width, prev.width) ||
				absDelta(b.foot.y, prev.foot.y) > max(b.height, prev.height) {
				j = -1 // 尺度相近但位移过大的检测只能在新位置重新投票。
			}
		}
		if j >= 0 {
			tr = w.tracks[j] // 复制上一时刻的轨迹；本轮仍有可能因分数不够而丢弃此匹配。
			tr.single = false
		}
		if b.score < entry[b.target] && !tr.confirmed {
			continue // 低分只接续已确认轨迹，不能给尚未确认的候选投票。
		}
		if j >= 0 {
			used[j] = true // 成功接续后旧轨迹不再进入下方的缺样保留分支。
		}
		tr.votes = (tr.votes<<1 | 1) & 7 // 只保留最近三次的位图，中途空帧已在缺样分支占据一位。
		if j >= 0 && !tr.confirmed {
			// 普通确认保留上一实测点，连续三票另保留最早一票，供首次确认时判断几何规则。
			if tr.votes == 7 {
				b.prior[0] = tr.box.prior[1]
			}
			b.prior[1] = tr.box.foot // 脚点取自同类双向匹配的观测，禁止用同帧其他框补足轨迹。
			boxes[i].prior = b.prior // 回看的几何点只在录像分析进程内传递。
		}
		// 常规档只需另一票（011 或 101），干扰期只接受 111，已确认目标直接延续。
		tr.confirmed = tr.confirmed || tr.votes == 7 || (!w.classes[b.target].strict && tr.votes&6 != 0)
		tr.trackPosition = trackPosition{box: b, pts: pts} // 只有接受的分数才推进实测时间，空场不延长在场区间。
		keep[i] = tr.confirmed                             // 候选可以留在轨迹列表中而暂时不写入录像标记。
		next = append(next, tr)
	}
	for i, tr := range w.tracks {
		if used[i] {
			continue
		}
		if tr.votes&1 != 0 && pts-tr.pts <= 750000 { // 最低位为零说明上一拍已经空缺，本拍再次缺失即到期。
			tr.votes = (tr.votes << 1) & 7 // 第一次缺样留空投票位，再给一次关联机会。
			next = append(next, tr)
		} else if p.auto && tr.single {
			w.classes[tr.box.target].flashes++ // 每条真正到期的孤立轨迹只结算一次，不按整帧重复计数。
		}
	}
	w.tracks, w.spare = next, w.tracks[:0] // 旧列表下一轮作为写缓冲，避免每个推理周期重新分配。
	if w.filterMotion(motion >= 0, strong&8 != 0, p.auto) {
		keep[motion] = true
	}
	if p.auto {
		w.samples++ // 多个框共用同一次采样，不能加速自动策略结算。
		if w.samples == 90 {
			for i := 1; i < len(w.classes); i++ { // 从一开始遍历，跳过预留槽但包含独立的移动类别。
				w.classes[i].settle()
			}
			w.samples = 0
		}
	}
	// 录像工作者独占本次响应；只把确定的目标交给原有在场区间和几何规则。
	selected := boxes[:0] // 原地压紧保留线协议里的框顺序，容量不再随在场时间增长。
	for i, b := range boxes {
		if keep[i] {
			selected = append(selected, b)
		}
	}
	return selected
}

// absDelta 计算原图万分比坐标间距，输入范围已经过线协议校验。
func absDelta(a, b int) int { return max(a-b, b-a) }
