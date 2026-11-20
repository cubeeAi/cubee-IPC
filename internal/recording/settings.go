// 平台策略与本地存储预算分别建模；未授权时始终关闭录像。
// 事件窗口参数仅在 events 模式执行，模式切换保留完整对象。
package recording

import (
	"bytes"
	"encoding/json"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
)

// Settings 是整体替换的八字段配置。
// 两个许可字段表达持久意图，实际运行还受硬件和总开关约束。
type Settings struct {
	// Enabled 缺省为关闭，不能由升级自动开启。
	Enabled bool `json:"enabled"`
	// Mode 为正式互斥枚举。
	Mode string `json:"mode"`
	// AudioEnabled 仍须取得全局麦克风许可。
	AudioEnabled bool `json:"audioEnabled"`
	// ClipDurationSec 是物理文件目标，边界对齐关键帧。
	ClipDurationSec int `json:"clipDurationSec"`
	// PreRecordSec 限制触发前可用的压缩关键帧历史，实际长度还受字节上限约束。
	PreRecordSec int `json:"preRecordSec"`
	// PostRecordSec 是最后有效活动后的延录目标。
	PostRecordSec int `json:"postRecordSec"`
	// RetriggerSec 控制同源重复触发，独立事件仍须接纳。
	RetriggerSec int `json:"retriggerSec"`
	// StopWhenInactive 不控制全时录像。
	StopWhenInactive bool `json:"stopWhenInactive"`
}

// DefaultSettings 为无旧许可的设备建立安全关闭策略。
// 安装或升级不自动授予录像许可。
func DefaultSettings() Settings {
	return Settings{Mode: "events", ClipDurationSec: DefaultSegmentSeconds}
}

// Validate 检查协议范围；实际模式能力另由执行者确认。
// 不能静默截短数值或把未知模式替换为全时模式。
func (s Settings) Validate() error {
	if (s.Mode != "events" && s.Mode != "continuous") || s.ClipDurationSec < 1 || s.ClipDurationSec > MaxSegmentSeconds ||
		!s.EventOptions().valid() {
		return errors.New("recordingSettings outside protocol bounds")
	}
	return nil
}

// ParseSettings 在解码前核对必填字段，拒绝 null、缺项和未知项。
// 零值不能用于掩盖缺失的布尔许可和时间参数。
func ParseSettings(raw []byte) (Settings, error) {
	var fields map[string]json.RawMessage
	var s Settings
	if err := json.Unmarshal(raw, &fields); err != nil || len(fields) != 8 {
		return s, errors.New("recordingSettings requires eight fields")
	}
	// 不能依赖结构体默认零值判断字段存在，否则缺失 false 会被接受。
	// required 校验和后续类型校验分开，null 也不能代替显式布尔值。
	// 八字段同时替换，旧策略中的单个成员不会被悄悄合并进新请求。
	for _, name := range []string{"enabled", "mode", "audioEnabled", "clipDurationSec", "preRecordSec", "postRecordSec", "retriggerSec", "stopWhenInactive"} {
		value, ok := fields[name]
		if !ok || bytes.Equal(bytes.TrimSpace(value), []byte("null")) {
			return s, errors.New("recordingSettings field missing or null")
		}
	}
	if err := cubee.DecodeJSON(raw, &s); err != nil {
		return s, err
	}
	return s, s.Validate()
}
