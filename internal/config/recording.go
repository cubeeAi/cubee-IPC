// 录像配置只用于显式本地启用，不扩展未经平台确认的 MQTT 合同。
// 旧配置缺少 recording 时保持不录制，新增功能不会自动改变隐私行为。
package config

import (
	"fmt"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"github.com/cubeeAi/cubee-IPC/internal/storage"
)

// RecordingConfig 使用单一模式枚举，不能同时开启全时与事件模式。
// 首版只执行 continuous；event 启用将明确失败。
// 录像音频尚未实现，本配置不包含会静默生效的音频开关。
type RecordingConfig struct {
	// Detection 仅在本机显式启用时随全时录像取得分析通道；规则为空只标目标。
	Detection recording.DetectionConfig `json:"detection,omitempty"`
	// Enabled 必须显式开启；缺省配置不获取录像采集引用。
	Enabled bool `json:"enabled"`
	// Mode 为互斥单枚举，当前仅 continuous 有真实实现。
	Mode string `json:"mode"`
	// Device 和 MountPoint 固定真实介质，不能以可写路径替代身份。
	Device     string `json:"device"`
	MountPoint string `json:"mount_point"`
	// SegmentSeconds 是目标文件长度，实际轮转对齐完整 GOP。
	SegmentSeconds int `json:"segment_seconds"`
	// MaxBytes 可缩小测试配额；零表示只使用容量百分比水位。
	MaxBytes uint64 `json:"max_bytes"`
	// ReserveBytes 保留实际可用空间，供媒体追加和索引原子替换。
	ReserveBytes uint64 `json:"reserve_bytes"`
	// UsagePercent 不得达到百分之百，避免用尽文件系统空间。
	UsagePercent int `json:"usage_percent"`
	// MaxSegments 独立限制目录和恢复内存，容量大也不能无界建文件。
	MaxSegments int `json:"max_segments"`
	// SyncSeconds 控制持久快照周期，不承诺等同于断电最大丢失时长。
	SyncSeconds int `json:"sync_seconds"`
	// AutoMount 只有显式提供完整身份才授权准备专用卡，nil 保持旧版仅使用现有挂载。
	// 录像关闭及只读查询不会执行挂载；换卡需要重新登记，绝不自动格式化。
	AutoMount *storage.MountIdentity `json:"auto_mount,omitempty"`
}

// Options 补齐有界默认值，并沿用 storage.recording_root。
// 参数检查不打开卡、不连接平台、不保存伪造的硬件状态。
func (c RecordingConfig) Options(root string) (recording.Options, error) {
	if c.Enabled && c.Mode == "" {
		return recording.Options{}, fmt.Errorf("enabled recording requires an explicit exclusive mode")
	}
	// 只读查询和关闭配置可以补默认值；启用配置的空模式已在前面拒绝。
	// 后续 event 接入前不以保留枚举作为已实现能力下发给设备。
	if c.Mode == "" {
		c.Mode = "continuous"
	}
	// 默认目标固定为 TF 分区，不自动发现“某个可写磁盘”作为替代。
	// 卡未挂载时由实际打开阶段报错，配置转换不会偷偷挂载。
	if c.Device == "" {
		c.Device = "/dev/mmcblk0p1"
	}
	if c.MountPoint == "" {
		c.MountPoint = "/mnt/mmcblk0p1"
	}
	// 默认文件十分钟，实际片段长度按输入 IDR 对齐，不能按字节任意截断。
	// 小配额、空间水位和目录数量是相互独立的限额，均交由写入器检查。
	if c.SegmentSeconds == 0 {
		c.SegmentSeconds = recording.DefaultSegmentSeconds
	}
	if c.ReserveBytes == 0 {
		c.ReserveBytes = 256 * 1024 * 1024
	}
	if c.UsagePercent == 0 {
		c.UsagePercent = 95
	}
	if c.MaxSegments == 0 {
		c.MaxSegments = 16384
	}
	if c.SyncSeconds == 0 {
		c.SyncSeconds = 5
	}
	// 局部副本补默认值，不回写用户配置，避免只读查询产生隐式策略修改。
	// storage.recording_root 继续来自原有配置，不能自动转移到 U 盘或根分区。
	// 全部参数在任何文件写入前验证，错误加上录像配置上下文便于定位。
	options := recording.Options{Detection: c.Detection, Storage: storage.Options{Device: c.Device, MountPoint: c.MountPoint, RecordingRoot: root}, Mode: c.Mode, SegmentSeconds: c.SegmentSeconds, MaxBytes: c.MaxBytes, ReserveBytes: c.ReserveBytes, UsagePercent: c.UsagePercent, MaxSegments: c.MaxSegments, SyncInterval: time.Duration(c.SyncSeconds) * time.Second}
	// 复制身份，避免 Options 借用可修改的外部配置对象。
	if c.AutoMount != nil {
		identity := *c.AutoMount
		options.AutoMount = &identity
	}
	if err := options.Validate(); err != nil {
		return options, fmt.Errorf("recording configuration: %w", err)
	}
	return options, nil
}
