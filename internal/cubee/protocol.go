// Package cubee 定义平台 MQTT 合同中的 Topic 与消息模型。
// 这里负责格式、版本和字段边界，传输重试由 MQTT 与设备层处理。
// 解码错误不包含原始报文，避免凭据随错误信息泄漏。
package cubee

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"strconv"
	"strings"
)

// RecordingExportMaxBytes 限定同一清单的 MP4 总字节数，含恢复时已保存的文件。
// 录像读取与 RTC 共用该预算。单个逻辑录像可以使用清单的全部剩余额度。
const RecordingExportMaxBytes = 1 << 30

// Topics 保存一个设备的六类正式协议 Topic。
// Command 和 Response 用于接收，其他字段供确认、上报与请求使用。
type Topics struct{ Command, Response, Telemetry, CommandAck, Event, Request string }

// ValidDeviceID 检查标识能否安全放入单段 MQTT Topic。
// 允许 ASCII 字母、数字、连字符和下划线，长度为 1 到 128 字节。
// 调用方应在构造 Topic 或认证用户名之前完成检查。
func ValidDeviceID(id string) bool {
	// Topic 标识长度按字节检查。
	if len(id) == 0 || len(id) > 128 {
		return false
	}
	for _, r := range id {
		if !(r >= 'a' && r <= 'z' || r >= 'A' && r <= 'Z' || r >= '0' && r <= '9' || r == '-' || r == '_') {
			return false
		}
	}
	return true
}

// DeviceTopics 按固定合同构造设备的全部 Topic。
// 此函数仅拼接路径，设备标识的有效性由调用方保证。
// cmd/ack 是业务确认 Topic，与 MQTT PUBACK 的含义不同。
func DeviceTopics(id string) Topics {
	p := "cubee/" + id + "/"
	return Topics{p + "cmd", p + "resp", p + "telemetry", p + "cmd/ack", p + "event", p + "req"}
}

// Seconds accepts the contract's integer and historical decimal-string forms.
// Seconds 表示合同中的非负 Unix 秒。
// 历史十进制字符串与整数形式共用范围校验。
type Seconds int64

// UnmarshalJSON 兼容整数和历史十进制字符串形式的 Unix 秒数。
// 两种形式都只接受非负十进制数字，不接受小数或指数。
// 只有全部校验成功后才更新接收值，错误不包含原始字段。
func (s *Seconds) UnmarshalJSON(data []byte) error {
	raw := strings.TrimSpace(string(data))
	// 字符串形式先按 JSON 解转义，再检查十进制文本。
	if strings.HasPrefix(raw, "\"") {
		if err := json.Unmarshal(data, &raw); err != nil {
			return errors.New("invalid Unix seconds")
		}
	}
	// 空值与异常长文本直接拒绝。
	if len(raw) == 0 || len(raw) > 12 {
		return errors.New("invalid Unix seconds")
	}
	// 不用宽松浮点解析，避免秒数精度或单位歧义。
	for _, r := range raw {
		if r < '0' || r > '9' {
			return errors.New("invalid Unix seconds")
		}
	}
	// 12 位长度与公元 9999 年末的上限共同限制时间范围。
	// 解析使用 int64，避免平台默认整数宽度影响协议。
	n, err := strconv.ParseInt(raw, 10, 64)
	if err != nil || n > 253402300799 {
		return errors.New("Unix seconds out of range")
	}
	// 成功前不改动接收者，保留失败时的原值。
	*s = Seconds(n)
	return nil
}

// Envelope 是命令和响应共用的版本化外层消息。
// Payload 延迟到具体消息类型确定后解码。
// 指针字段用于区分省略的时间或 ok 与合法零值。
type Envelope struct {
	// SchemaVersion 当前只支持正式合同版本 1。
	SchemaVersion int `json:"schemaVersion"`
	// RequestID 关联业务请求；重试必须沿用原来的身份。
	RequestID string `json:"reqId"`
	Type      string `json:"type"`
	// Timestamp 为 Unix 秒，缺失与零秒是不同输入。
	Timestamp *Seconds `json:"ts"`
	// Payload 的内容约束由具体命令处理器补充校验。
	Payload json.RawMessage `json:"payload"`
	// MediaConnection 仅供启动观看的 cmd 使用，由观看协调器校验并在内存消费。
	MediaConnection json.RawMessage `json:"mediaConnection,omitempty"`
	// OK 仅用于响应；命令中携带响应字段时不会执行。
	OK      *bool  `json:"ok,omitempty"`
	Code    string `json:"code,omitempty"`
	Message string `json:"message,omitempty"`
}

// DecodeEnvelope 在解码前后分别检查报文体积与字段边界。
// 只接受版本 1，且必须包含 reqId、type 和时间。
// 这里只验证外层，调用方仍须校验 Topic、消息类型和业务载荷。
func DecodeEnvelope(payload []byte) (Envelope, error) {
	var e Envelope
	// 报文预算在 JSON 解码前实施。
	if len(payload) == 0 || len(payload) > 16*1024 {
		return e, errors.New("invalid envelope size")
	}
	// 格式失败时不返回部分已解码身份。
	if err := DecodeJSON(payload, &e); err != nil {
		return Envelope{}, err
	}
	// 外层字段允许范围固定，不因收到新值自动扩展合同。
	if e.SchemaVersion != 1 || len(e.RequestID) == 0 || len(e.RequestID) > 256 ||
		len(e.Type) == 0 || len(e.Type) > 64 || e.Timestamp == nil ||
		len(e.Code) > 64 || len(e.Message) > 1024 {
		return Envelope{}, errors.New("invalid envelope fields")
	}
	return e, nil
}

// DecodeJSON 严格解码单个 JSON 值。
// 未知字段会被拒绝，尾部只能包含空白。
// 不把底层解析错误中的输入片段暴露给日志。
func DecodeJSON(data []byte, target any) error {
	d := json.NewDecoder(bytes.NewReader(data))
	d.DisallowUnknownFields()
	if err := d.Decode(target); err != nil {
		return errors.New("invalid protocol JSON")
	}
	// 第二个 JSON 值或多余尾部都不能被静默接受。
	if err := d.Decode(new(any)); err != io.EOF {
		return errors.New("trailing protocol JSON")
	}
	return nil
}

// CommandAck 表示业务接单或执行结果。
// ACCEPTED 与 DONE 是不同阶段，不能用传输确认替代。
// 同一 reqId 的重复消息应重放已记录的业务结果。
type CommandAck struct {
	SchemaVersion int    `json:"schemaVersion"`
	RequestID     string `json:"reqId"`
	OK            bool   `json:"ok"`
	Code          string `json:"code"`
	Message       string `json:"message,omitempty"`
	Timestamp     int64  `json:"ts"`
}

// Configuration 是 getConfig 成功响应中的平台配置。
// 上报周期由平台返回，应用前仍须满足设备可接受范围。
type Configuration struct {
	DeviceID             string `json:"deviceId"`
	Model                string `json:"model"`
	ProductKey           string `json:"productKey"`
	TelemetryIntervalSec int    `json:"telemetryIntervalSec"`
	SchemaVersion        int    `json:"schemaVersion"`
}

// ConfigResponse 将成功响应绑定到当前设备与请求。
// reqId、类型、ok 和 DONE 必须同时匹配。
// 产品标识与版本按既定合同检查，上报周期限制为 1 秒到 1 天。
// 拒绝的配置不会覆盖调用方已经应用的周期。
func ConfigResponse(e Envelope, id, requestID string) (Configuration, error) {
	var cfg Configuration
	// 成功位还须与本次操作身份和类型一起匹配。
	if e.RequestID != requestID || e.Type != "getConfig" || e.OK == nil || !*e.OK || e.Code != "DONE" {
		return cfg, errors.New("getConfig response does not match successful request")
	}
	if err := DecodeJSON(e.Payload, &cfg); err != nil {
		return cfg, err
	}
	// 产品及设备匹配后才采信返回配置。
	// 模型只做长度检查，不从文本推导硬件能力。
	if cfg.DeviceID != id || cfg.ProductKey != "RNHLKVOHWCHQ" || cfg.SchemaVersion != 1 ||
		cfg.TelemetryIntervalSec < 1 || cfg.TelemetryIntervalSec > 86400 || len(cfg.Model) > 100 {
		// 配置越界不能被部分应用。
		return Configuration{}, fmt.Errorf("getConfig fields outside device limits")
	}
	// 所有合同校验成功才返回可应用配置。
	return cfg, nil
}

// SessionCredentials 表示平台对本次观看授予的短期发布凭据。
// 会话、房间、设备身份及有效期由设备层再次核对。
// Token 不应持久化或输出到正常日志。
type SessionCredentials struct {
	SessionID  string `json:"sessionId"`
	Room       string `json:"room"`
	LiveKitURL string `json:"livekitUrl"`
	Token      string `json:"token"`
	Identity   string `json:"identity"`
	ExpiresAt  string `json:"expiresAt"`
}
