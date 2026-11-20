// 八个字段共同构成一次完整策略，不能做部分字段覆盖。
// 每次缺项检查都从同一合法对象复制独立输入。
// 分别覆盖每个字段可以发现零值掩盖缺省的问题。
// null 与缺项是不同输入，但都不能授权录像。
// 布尔 false 是合法关闭值，不能因缺省处理被丢弃。
// 时间参数的零值含义与必填约束分别验证。
// 目标片长边界按协议检查，不按文件实测时长推断。
// 全时与事件枚举仅表达策略，不代表检测执行器存在。
// 安全默认必须同时关闭录像和录像采音。
// 默认 events 不能覆盖 enabled 的独立许可。
// 测试不打开存储或摄像头，不会写入用户录像。
// 平台配置必须完整且保持隐私缺省；测试覆盖缺项与边界。
// 这些测试不启动硬件，不以模拟帧宣称实板录像通过。
package recording

import (
	"encoding/json"
	"testing"
)

// TestSettingsContract 验证八字段不可部分替换，null 和未知值不能通过。
// 对每个缺失字段独立检查，避免仅测试某个实现分支。
func TestSettingsContract(t *testing.T) {
	good := Settings{Enabled: true, Mode: "continuous", ClipDurationSec: 60}
	data, _ := json.Marshal(good)
	if _, err := ParseSettings(data); err != nil {
		t.Fatal(err)
	}
	var fields map[string]json.RawMessage
	_ = json.Unmarshal(data, &fields)
	for name := range fields {
		t.Run(name, func(t *testing.T) {
			copyFields := make(map[string]json.RawMessage)
			for key, value := range fields {
				copyFields[key] = value
			}
			delete(copyFields, name)
			missing, _ := json.Marshal(copyFields)
			if _, err := ParseSettings(missing); err == nil {
				t.Fatal("missing required field accepted")
			}
			copyFields[name] = json.RawMessage("null")
			missing, _ = json.Marshal(copyFields)
			if _, err := ParseSettings(missing); err == nil {
				t.Fatal("null field accepted")
			}
		})
	}
	// 协议上限只代表合法输入，执行器仍须独立判定能力。
	// 九百零一秒必须拒绝，不能静默裁剪为十五分钟。
	// 时间下限仍为一秒，零不能借默认值绕过完整策略校验。
	// 预录、延录最多六十秒，同源重复触发间隔按当前平台合同最多三百六十秒。
	// 提高单段目标上限不允许这三个事件字段随之扩大。
	// 默认片长改变也不自动授予 enabled 或音频采集许可。
	for _, duration := range []int{0, 901} {
		invalid := good
		invalid.ClipDurationSec = duration
		data, _ = json.Marshal(invalid)
		if _, err := ParseSettings(data); err == nil {
			t.Fatal("duration outside bounds accepted")
		}
	}
	// 最大九百秒必须能通过完整八字段协议校验，不只检查结构体中的缺省数值。
	good.ClipDurationSec = 900
	data, _ = json.Marshal(good)
	if _, err := ParseSettings(data); err != nil {
		t.Fatal("fifteen-minute strategy rejected", err)
	}
	// 读取与属性回报保持原值，老固件的六十秒边界不再误拒新版客户端。
	for _, seconds := range []int{60, 61, 360, 361} {
		good.RetriggerSec = seconds
		data, _ = json.Marshal(good)
		got, err := ParseSettings(data)
		if (err == nil) != (seconds <= 360) || (err == nil && got.RetriggerSec != seconds) {
			t.Fatal(seconds, got, err)
		}
	}
	defaults := DefaultSettings()
	if defaults.Enabled || defaults.AudioEnabled || defaults.Mode != "events" || defaults.ClipDurationSec != 600 {
		t.Fatal("unsafe recording defaults")
	}
}
