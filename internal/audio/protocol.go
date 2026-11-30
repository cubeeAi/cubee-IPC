// Package audio 实现 #65 的会话内音频控制，不参与 MQTT 建会或平台授权。
// 本包只处理真实 viewer 的有界控制，硬件和 LiveKit 由 Executor 承担。
// 信封采用固定提交 9b5e2dde 的第 9 节，不能套用 AI 退出语义。
package audio

import (
	"bytes"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"io"
	"math"
	"strconv"
	"strings"
	"unicode/utf8"
)

// Topic 与云端主稿一致；大小是完整 UTF-8 JSON 正文的预算。
const Topic = "cubee.voice.control.v1"
const MaxPacket = 1024
const MaxSequence = uint64(1<<53 - 1)

// Capabilities 描述完整执行路径，而不是 Token 权限或当前活动状态。
// 不足双向执行器时 DuplexMode 必须为 nil；AEC 未启用时保持 false。
// 能力对象描述实现路径，而非当前用户意图。
// Listen 不暗示已经取得任何麦克风数据。
// Talk 不暗示可以订阅任意参与者。
// 双向完整执行器才有非空 duplexMode。
// AEC 必须由真实算法实现证明。
type Capabilities struct {
	Listen     bool    `json:"listen"`
	Talk       bool    `json:"talk"`
	DuplexMode *string `json:"duplexMode"`
	AEC        bool    `json:"aec"`
}

// State 只描述本次观看的事实；临时听音和发话意图不写平台持久属性。
// 失败方向清 enabled，保留错误；关闭对讲不携带旧 TrackSID。
// 持久总开关与临时 listenEnabled 分别表达。
// micState=publishing 要求实际样本已经写入。
// talkState=ready 允许初始预发布轨道仍静音。
// playing 需要实际 AO 写入事实。
// 关闭对讲必须省略 talkTrackSid。
// 故障只清除受影响方向，视频独立继续。
type State struct {
	MicrophoneEnabled bool   `json:"microphoneEnabled"`
	ListenEnabled     bool   `json:"listenEnabled"`
	MicState          string `json:"micState"`
	TalkEnabled       bool   `json:"talkEnabled"`
	TalkState         string `json:"talkState"`
	TrackSID          string `json:"talkTrackSid,omitempty"`
	ErrorCode         string `json:"errorCode,omitempty"`
}

// Request 是已经校验可信来源与字段类型的控制，保留不透明身份文本。
// Fingerprint 用于同 ID 内容冲突，不能把请求 ID 当成授权证明。
// 请求不保存任意原始报文。
// 已校验字段构成不可变动作身份。
// 实际发送者仍独立于正文保存。
type Request struct {
	ID, Kind, Sender   string
	Sequence           uint64
	Timestamp, Expires float64
	Enabled            bool
	TrackSID           string
	Fingerprint        [32]byte
}

// ValidViewer 校验真实 SDK 身份，不从 JSON source 推断房间参与者。
// userId 保留十进制字符串，不能转 float64 造成大 ID 精度丢失。
// ValidViewer 只校验 SDK 给出的完整身份。
// 前后缀必须同时匹配当前观看。
// 十进制用户 ID 不限制为浮点安全整数。
// 空用户 ID 不能成为合法来源。
// 不接受 Agent 或另一设备身份。
// 身份文本不被写入持久控制日志。
func ValidViewer(identity, session string) bool {
	prefix, suffix := "viewer:", ":"+session
	if session == "" || len(identity) > 512 || !strings.HasPrefix(identity, prefix) || !strings.HasSuffix(identity, suffix) {
		return false
	}
	id := strings.TrimSuffix(strings.TrimPrefix(identity, prefix), suffix)
	if id == "" {
		return false
	}
	for _, b := range []byte(id) {
		if b < '0' || b > '9' {
			return false
		}
	}
	return true
}

// uniqueJSON 在小包预算内拒绝重复键、过深嵌套和多份正文。
// 重复身份/布尔字段可能被不同实现作不同解释，不能使用最后一个值。
// 字符串中的花括号不影响层级，Token 解析由标准库完成。
// uniqueJSON 的输入已受一千零二十四字节约束。
// 每个对象独立检测重复键。
// 数组中的对象也经过同样检查。
// 字符串内的 JSON 样例不作为第二层对象。
// 深度限制防止递归占满小内存板卡栈。
// 解析结束必须立刻达到 EOF。
// 附加第二份 JSON 不能被忽略。
// 本函数不执行任何动作。
func uniqueJSON(data []byte) bool {
	decoder := json.NewDecoder(bytes.NewReader(data))
	decoder.UseNumber()
	var walk func(int) bool
	walk = func(depth int) bool {
		if depth > 12 {
			return false
		}
		token, err := decoder.Token()
		if err != nil {
			return false
		}
		delimiter, container := token.(json.Delim)
		if !container {
			return true
		}
		switch delimiter {
		case '{':
			keys := make(map[string]bool)
			for decoder.More() {
				key, err := decoder.Token()
				name, ok := key.(string)
				if err != nil || !ok || keys[name] {
					return false
				}
				keys[name] = true
				if !walk(depth + 1) {
					return false
				}
			}
			end, err := decoder.Token()
			return err == nil && end == json.Delim('}')
		case '[':
			for decoder.More() {
				if !walk(depth + 1) {
					return false
				}
			}
			end, err := decoder.Token()
			return err == nil && end == json.Delim(']')
		default:
			return false
		}
	}
	if !walk(0) {
		return false
	}
	_, err := decoder.Token()
	return errors.Is(err, io.EOF)
}

// number 只接受 JSON 数字；带引号、null、NaN 与 Infinity 都不是时间。
// 年 9999 的界限防止数值溢出，具体过期检查在幂等查询之后进行。
// number 只接收 JSON 数字原文。
// 字符串形式的秒不是此协议的兼容输入。
// NaN 与无穷不构成有效时间。
// 上界用于拒绝毫秒误传和范围溢出。
// 允许有限小数秒，不丢弃过期边界。
func number(raw json.RawMessage) (float64, bool) {
	value, err := strconv.ParseFloat(string(raw), 64)
	return value, err == nil && !math.IsNaN(value) && !math.IsInf(value, 0) && value > 0 && value <= 253402300799
}

// ControlEnvelope 是 IPC 实时控制请求的共同信封。载荷仍由各控制类型校验。
// 信封用于同一个已由 SDK 授权的 IPC 房间。
// Seq、TS 和 Expires 使用原 JSON 数字，避免默认浮点转换吞掉不合法的整数词法。
// Payload 的业务字段由具体控制类型校验。
type ControlEnvelope struct {
	Schema  int             `json:"schemaVersion"`
	Topic   string          `json:"topic"`
	Type    string          `json:"type"`
	ID      string          `json:"reqId"`
	Session string          `json:"sessionId"`
	Device  string          `json:"deviceId"`
	Source  string          `json:"source"`
	Target  string          `json:"target"`
	Seq     json.RawMessage `json:"seq"`
	TS      json.RawMessage `json:"ts"`
	AckOf   json.RawMessage `json:"ackOf"`
	Expires json.RawMessage `json:"expiresAt"`
	Payload json.RawMessage `json:"payload"`
}

// DecodeControlEnvelope 校验共同信封和 UTF-8 JSON 边界，调用方仍需核对 SDK 发送者与当前会话。
func DecodeControlEnvelope(packet []byte) (ControlEnvelope, bool) {
	return DecodeControlEnvelopeForTopic(packet, Topic)
}

// DecodeControlEnvelopeForTopic 复用 IPC 信封校验，调用者提供本会话唯一的控制主题。
func DecodeControlEnvelopeForTopic(packet []byte, topic string) (ControlEnvelope, bool) {
	// 限制先于正文反序列化，可独立被多个 IPC 控制入口复用。
	var wire ControlEnvelope
	if len(packet) == 0 || len(packet) > MaxPacket || !utf8.Valid(packet) || !uniqueJSON(packet) {
		return wire, false
	}
	// 主题和方向必须与 IPC 一致，服务端或其他房间的 AI 信封不能走此入口。
	if json.Unmarshal(packet, &wire) != nil || wire.Schema != 1 || wire.Topic != topic ||
		wire.Source != "viewer" || wire.Target != "device" || len(wire.ID) < 1 || len(wire.ID) > 39 {
		return wire, false
	}
	return wire, true
}

// RequestTiming 只接受安全整数 seq 和五秒的 Unix 秒有效期；当前时间由执行者检查。
func (wire ControlEnvelope) RequestTiming() (uint64, float64, float64, bool) {
	// JavaScript 安全整数水位与 RTC 回放一致。
	// 调用方仍负责处理真实场景中的时钟同步和重试缓存。
	sequence, timestamp, timingOK := wire.SequenceTime()
	expires, expOK := number(wire.Expires)
	valid := timingOK && expOK && math.Abs(expires-timestamp-5) <= 0.000001
	return sequence, timestamp, expires, valid
}

// SequenceTime 检查请求与事实共用的正安全整数序号和 Unix 秒时间。
func (wire ControlEnvelope) SequenceTime() (uint64, float64, bool) {
	sequence, err := strconv.ParseUint(string(wire.Seq), 10, 64)
	timestamp, valid := number(wire.TS)
	return sequence, timestamp, err == nil && sequence > 0 && sequence <= MaxSequence && valid
}

// Parse 检查 SDK topic、会话、来源及参数，返回可安全关联的错误码。
// 返回 nil 时直接丢弃，不向可疑来源发送 ACK，也不接触执行器。
// 未知可选字段忽略；过期不在此处判断，以允许重复请求回缓存结果。
// Parse 在任何副作用前完成信封校验。
// 真实发送者不从 source 字段读取。
// SDK topic 与正文 topic 必须相同。
// 无法安全关联的包静默丢弃。
// 可关联但参数错误的包返回正式错误码。
// 原始凭据和媒体不属于本解析入口。
// JSON 大小按字节而非字符数限制。
// 当前实现不接受 AI session.end 类型。
// 未来可选字段不会改变已知动作语义。
func Parse(topic string, packet []byte, sender, session, device string) (*Request, string) {
	if topic != Topic || !ValidViewer(sender, session) {
		return nil, ""
	}
	// 此处已验证实际 SDK sender 属于会话。
	// 共用信封验证避免音频和画质协议采用不同的入参边界。
	wire, ok := DecodeControlEnvelope(packet)
	if !ok {
		return nil, ""
	}
	// 到这里已经能安全关联请求身份。
	// 后续失败可以发给原 SDK 来源。
	// 会话错误不能进入当前观看的硬件队列。
	// 设备字段与本实例固定设备身份比对。
	request := &Request{ID: wire.ID, Kind: wire.Type, Sender: sender}
	// 只有当前房间的可信身份才能拿到有关联的失败回执。
	// 即使 source 文本正确，会话/设备不符也绝不执行动作。
	if wire.Session != session || wire.Device != device {
		return request, "SESSION_MISMATCH"
	}
	sequence, timestamp, expires, valid := wire.RequestTiming()
	if !valid {
		// 参数错误回执保留可解析的序号，与正常音频请求共用序号水位。
		if sequence <= MaxSequence {
			request.Sequence = sequence
		}
		return request, "BAD_PAYLOAD"
	}
	request.Sequence, request.Timestamp, request.Expires = sequence, timestamp, expires
	// payload 必须是对象，null 不表示空对象。
	// 布尔属性不能通过字符串或数字转换。
	// 未知可选字段只作兼容保留。
	// 开启对讲必须指向真实 SID。
	var payload map[string]json.RawMessage
	if json.Unmarshal(wire.Payload, &payload) != nil || payload == nil {
		return request, "BAD_PAYLOAD"
	}
	switch request.Kind {
	case "audio.state.get":
		// 状态发现不从 payload 推导采播意图。
	case "audio.mic.set", "audio.talk.set":
		raw, exists := payload["enabled"]
		if !exists || (string(raw) != "true" && string(raw) != "false") {
			return request, "BAD_PAYLOAD"
		}
		request.Enabled = string(raw) == "true"
		if request.Kind == "audio.talk.set" {
			raw, exists = payload["trackSid"]
			if exists && (json.Unmarshal(raw, &request.TrackSID) != nil || len(request.TrackSID) < 1 || len(request.TrackSID) > 99) {
				return request, "BAD_PAYLOAD"
			}
			if request.Enabled && !exists {
				return request, "BAD_PAYLOAD"
			}
		}
	default:
		return request, "UNSUPPORTED_TYPE"
	}
	// 指纹采用已校验的语义字段，未知可选字段与 JSON 键顺序不改变动作身份。
	// 指纹只覆盖当前协议已经定义的动作语义。
	// JSON 键顺序不会制造新的副作用。
	// 时间、序号、目标值变化都属于冲突。
	// 重试必须保持原请求的这些字段。
	// 指纹不代替实际房间授权校验。
	canonical, _ := json.Marshal(struct {
		Kind, ID, Sender string
		Seq              uint64
		TS, Expires      float64
		Enabled          bool
		SID              string
	}{request.Kind, request.ID, sender, sequence, timestamp, expires, request.Enabled, request.TrackSID})
	request.Fingerprint = sha256.Sum256(canonical)
	return request, ""
}

// ControlResponse 是设备 ACK/状态的完整信封；事实消息省略请求身份与有效期。
// Source/Target 固定方向，Seq 由控制器在会话内单调分配。
type ControlResponse struct {
	Schema    int     `json:"schemaVersion"`
	Topic     string  `json:"topic"`
	Type      string  `json:"type"`
	ID        string  `json:"reqId,omitempty"`
	AckOf     string  `json:"ackOf,omitempty"`
	Session   string  `json:"sessionId"`
	Device    string  `json:"deviceId"`
	Source    string  `json:"source"`
	Target    string  `json:"target"`
	Sequence  uint64  `json:"seq"`
	Timestamp float64 `json:"ts"`
	Payload   any     `json:"payload"`
}

// ackPayload 的布尔和状态都来自设备，不接受字符串成功值。
// 只有 state.get 成功才要求 capabilities；其他 ACK 不凭版本补能力。
type ackPayload struct {
	OK           bool          `json:"ok"`
	Code         string        `json:"code"`
	Capabilities *Capabilities `json:"capabilities,omitempty"`
	State        State         `json:"state"`
}

// Error 让执行器用正式错误码报告原因，不向报文写入底层秘密或长堆栈。
// 普通驱动/网络错误由控制器统一映射为 MEDIA_ERROR。
type Error struct{ Code string }

// Error 只返回稳定正式错误码。
// 底层长错误和网络凭据不能被拼进 ACK。
// 调用者仍通过 errors.As 保留错误类型。
func (e *Error) Error() string { return e.Code }
