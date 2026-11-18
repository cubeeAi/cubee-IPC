// 平台策略与本地存储预算分别建模；未授权时始终关闭录像。
// 全时模式保存完整事件参数，但不执行尚未实现的事件逻辑。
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
	// 事件参数在全时模式下仅保留，不影响持续采集。
	// PreRecordSec 保留平台整体替换值，本期不建立预录内存池。
	// 不因收到非零值就开启事件采集，模式支持由执行器另行判定。
	PreRecordSec int `json:"preRecordSec"`
	// PostRecordSec 不影响全时片长；全时只使用 ClipDurationSec。
	// 保存这些字段是协议完整替换语义，不构成事件录像能力声明。
	PostRecordSec int `json:"postRecordSec"`
	// RetriggerSec 与检测触发源相关，本期没有计时器或隐藏检测器执行它。
	// 模式切换若请求启用 events，返回明确不支持而非沿用 continuous。
	RetriggerSec int `json:"retriggerSec"`
	// StopWhenInactive 不控制全时录像。
	StopWhenInactive bool `json:"stopWhenInactive"`
}

// DefaultSettings 为无旧许可的设备建立安全关闭策略。
// 关闭状态保留 events 不代表支持启用事件录像。
func DefaultSettings() Settings {
	return Settings{Mode: "events", ClipDurationSec: DefaultSegmentSeconds}
}

// Validate 检查协议范围；实际模式能力另由执行者确认。
// 不能静默截短数值或把未知模式替换为全时模式。
func (s Settings) Validate() error {
	if (s.Mode != "events" && s.Mode != "continuous") || s.ClipDurationSec < 1 || s.ClipDurationSec > MaxSegmentSeconds ||
		s.PreRecordSec < 0 || s.PreRecordSec > 60 || s.PostRecordSec < 0 || s.PostRecordSec > 60 ||
		s.RetriggerSec < 0 || s.RetriggerSec > 60 {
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
