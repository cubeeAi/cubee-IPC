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
	auto        bool      // 模式关闭时单帧按基准灵敏度直接进入录像时间轴。
}

// DefaultDetectionSettings 迁移旧本地开关和三种目标，50% 对应旧模型分数 0.25。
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
	sensitivity int  // 原始百分比经验证后才能放入本地协议的单字节字段。
	auto        bool // 时间确认在按 PTS 消费有效观察的工作者执行。
}

// policy 转换成执行参数，关闭时仍在持久属性中保留用户选好的类型和灵敏度。
func (s DetectionSettings) policy() detectionPolicy {
	p := detectionPolicy{sensitivity: s.sensitivity, auto: s.auto}
	if s.enabled {
		for _, name := range s.types {
			p.mask |= targetBit(name)
		}
	}
	return p
}

// sensitivityWindow 在本次录像代际内按类别记录弱闪现；跨类别、断帧和停录不会累加。
type sensitivityWindow struct {
	last    uint64               // 最近有效观察的采集时间，单位微秒。
	samples int                  // 本窗口累计的有效帧数，与录像分段边界独立。
	classes [4]detectionEvidence // 索引顺序与 CCP1 类型掩码的位序一致。
}

// detectionEvidence 的 strong 表示这段连续出现曾有强证据；稳定在场不增加闪现计数。
type detectionEvidence struct {
	run     int  // 连续在场的样本数，三帧即饱和。
	flashes int  // 当前窗口已确认为孤立弱命中的次数。
	clean   int  // 连续无闪现窗口计数，两窗即饱和。
	strong  bool // 在场过程内锁存一次强证据，分数短时回落仍可维持标记。
	strict  bool // 只延长弱信号确认，强证据保持即时响应。
}

// filter 只调整自动模式的时间确认。基准分数/移动面积仍由 C 层使用用户的灵敏度。
// 强证据一帧即可通过；普通弱命中连续两帧通过，干扰多的类别逐步收紧到三帧。
func (w *sensitivityWindow) filter(pts uint64, boxes []detectBox, strong byte) []detectBox {
	if pts <= w.last || pts-w.last > 750000 {
		*w = sensitivityWindow{} // 时钟换代、取帧中断时丢弃先前积累的连续证据。
	}
	w.last = pts
	w.samples++
	var present, confirmed byte // 多个同类框在本帧只占一票。
	for _, b := range boxes {
		present |= 1 << (b.target - 1)
	}
	for i := range w.classes {
		e := &w.classes[i]
		bit := byte(1 << i)
		if present&bit != 0 {
			e.run = min(3, e.run+1)
			e.strong = e.strong || strong&bit != 0
			needed := 2
			if e.strict {
				needed = 3
			}
			if e.strong || e.run >= needed {
				confirmed |= bit
			}
		} else {
			// 一帧弱命中后紧接有效空样本才记一次干扰迹象；取帧错误不会进入此处。
			if e.run == 1 && !e.strong {
				e.flashes++
			}
			e.run, e.strong = 0, false // 真实空场结束连续计数，下次出现重新确认。
		}
		// 3 fps 时每 30 秒结算一次。连续两个无闪现窗口后才回到常规确认。
		if w.samples == 90 {
			if e.flashes >= 3 {
				e.strict = true
			}
			if e.flashes == 0 {
				e.clean = min(2, e.clean+1)
			} else {
				e.clean = 0
			}
			if e.clean == 2 {
				e.strict = false
			}
			e.flashes = 0
		}
	}
	if w.samples == 90 {
		w.samples = 0
	}
	// 当前观察独占其切片；就地剔除未确认类别，录像时间轴只接收已通过的证据。
	selected := boxes[:0]
	for _, b := range boxes {
		if confirmed&(1<<(b.target-1)) != 0 {
			selected = append(selected, b)
		}
	}
	return selected
}
