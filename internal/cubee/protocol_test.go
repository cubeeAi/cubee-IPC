// 本文件使用本机测试输入验证协议与生命周期边界。
// 测试替身不代表真实硬件或平台已经通过验收。
package cubee

import (
	"encoding/json"
	"testing"
)

// TestEnvelopeSecondsAndIdentity 验证时间与请求身份的兼容边界。
// 整数秒和历史字符串秒都必须接受。
// 超出浮点精确范围的 reqId 仍以字符串保留。
// 小数、毫秒、空时间和非法版本必须拒绝。
// 测试只解析本机文本，不访问平台。
func TestEnvelopeSecondsAndIdentity(t *testing.T) {
	for _, stamp := range []string{`1794614400`, `"1794614400"`} {
		e, err := DecodeEnvelope([]byte(`{"schemaVersion":1,"reqId":"9007199254740993","type":"getConfig","ts":` + stamp + `,"payload":{}}`))
		if err != nil || e.RequestID != "9007199254740993" || int64(*e.Timestamp) != 1794614400 {
			t.Fatalf("valid contract rejected: %v", err)
		}
	}
	// 秒是离散协议单位。
	// 不能用宽松数值解析接受毫秒或指数。
	// 坏输入必须在业务分派前拒绝。
	for _, stamp := range []string{`null`, `1.5`, `1e9`, `-1`, `1794614400000`, `"bad"`, `"9223372036854775808"`} {
		if _, err := DecodeEnvelope([]byte(`{"schemaVersion":1,"reqId":"r","type":"getConfig","ts":` + stamp + `,"payload":{}}`)); err == nil {
			t.Fatalf("accepted invalid seconds %s", stamp)
		}
	}
	// 分别覆盖错误版本、数字 reqId 和缺少时间。
	// 保留字符串身份，避免大整数精度丢失。
	// 不允许外层部分合法就继续执行。
	for _, data := range []string{
		`{"schemaVersion":2,"reqId":"r","type":"getConfig","ts":1,"payload":{}}`,
		`{"schemaVersion":1,"reqId":42,"type":"getConfig","ts":1,"payload":{}}`,
		`{"schemaVersion":1,"reqId":"r","type":"getConfig","payload":{}}`,
	} {
		if _, err := DecodeEnvelope([]byte(data)); err == nil {
			t.Fatal("accepted invalid envelope")
		}
	}
}

// TestConfigCorrelation 验证配置响应绑定。
// 正确设备、请求及产品可应用周期。
// 任一关联字段被替换都必须失败。
// 响应本身合法不能替代请求匹配。
func TestConfigCorrelation(t *testing.T) {
	raw := []byte(`{"schemaVersion":1,"reqId":"request","type":"getConfig","ok":true,"code":"DONE","ts":"1794614400","payload":{"schemaVersion":1,"deviceId":"device","productKey":"RNHLKVOHWCHQ","model":"fixture","telemetryIntervalSec":60}}`)
	e, err := DecodeEnvelope(raw)
	if err != nil {
		t.Fatal(err)
	}
	cfg, err := ConfigResponse(e, "device", "request")
	if err != nil || cfg.TelemetryIntervalSec != 60 {
		t.Fatal(cfg, err)
	}
	// 同设备的旧响应也不能用于当前请求。
	// 请求关联先于采用配置。
	if _, err := ConfigResponse(e, "device", "different-request"); err == nil {
		t.Fatal("accepted unmatched request")
	}
	// 同一 broker 上的其他设备配置不能串用。
	// 身份隔离必须独立检查。
	if _, err := ConfigResponse(e, "different-device", "request"); err == nil {
		t.Fatal("accepted different device")
	}
	var payload map[string]any
	json.Unmarshal(e.Payload, &payload)
	// 仅替换产品字段，保留其他成功条件。
	// 确保产品合同校验实际生效。
	// 返回 ok 不能替代产品匹配。
	payload["productKey"] = "other"
	e.Payload, _ = json.Marshal(payload)
	if _, err := ConfigResponse(e, "device", "request"); err == nil {
		t.Fatal("accepted different product")
	}
}
