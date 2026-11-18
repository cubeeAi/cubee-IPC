// Package config 读取设备本地配置并限制外部输入规模。
// 配置仅描述服务地址和本地资源位置，不触发网络或媒体操作。
// 密码和 Token 通过环境变量名称引用，避免写入样例配置。
// 录像的本地许可与后端 recordingSettings 分开建模，不能改写旧字段语义。
// 旧配置缺少 recording 时不启动写入者，启用必须明确选择唯一模式。
// 配置校验只检查参数，不把目录存在或候选构建当作硬件已验收。
package config

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
)

// Config 汇总设备身份、安装清单、控制状态及各模块配置。
// 设备层依据这些位置初始化资源；加载本身不验证硬件可用性。
type Config struct {
	// ThumbnailUpload 缺省关闭，目的主机由所有者明确配置。
	ThumbnailUpload *ThumbnailUploadConfig `json:"thumbnail_upload,omitempty"`

	// DeviceID 参与 MQTT Topic 构造，只允许安全的单段标识。
	DeviceID string `json:"device_id"`
	// InstalledInventoryFile 指向实际安装产物的版本元数据。
	InstalledInventoryFile string `json:"installed_inventory_file"`
	// ControlStateFile 保存命令幂等记录与待发业务确认。
	ControlStateFile string        `json:"control_state_file,omitempty"`
	MQTT             MQTTConfig    `json:"mqtt"`
	LiveKit          LiveKitConfig `json:"livekit"`
	Media            MediaConfig   `json:"media"`
	Storage          StorageConfig `json:"storage"`
	// Recording 缺省为空，旧安装不会因升级自动开始保存录像。
	Recording *RecordingConfig `json:"recording,omitempty"`
}

// MQTTConfig 指定控制服务及设备密钥的环境变量名。
// CACertFile 非空时由连接层建立指定的信任根。
type MQTTConfig struct {
	Broker string `json:"broker"`
	// SecretEnv 是变量名，密钥值在建立连接时读取。
	SecretEnv  string `json:"secret_env"`
	CACertFile string `json:"ca_cert_file,omitempty"`
}

// LiveKitConfig 保存媒体传输的本地参数。
// 正式观看凭据仍由平台按次签发；本结构不包含平台 API Secret。
type LiveKitConfig struct {
	CACertFile string `json:"ca_cert_file,omitempty"`
	URL        string `json:"url"`
	// TokenEnv 保留手工媒体调试使用的 Token 变量名。
	TokenEnv string `json:"token_env"`
	// TalkerIdentity 表示期望的发话身份；不等同于已实现音频授权。
	TalkerIdentity string `json:"talker_identity"`
}

// MediaConfig 描述本机 C 媒体子进程和有界 Unix 帧通道。
// Executable 为空时不创建真实媒体控制器。
type MediaConfig struct {
	Executable  string `json:"executable,omitempty"`
	BoardConfig string `json:"board_config,omitempty"`
	SocketPath  string `json:"socket_path"`
	// MaxPayloadBytes 限制配置层允许的单帧载荷上限。
	MaxPayloadBytes uint32 `json:"max_payload_bytes"`
}

// StorageConfig 区分应用文件和录像文件的根目录。
// 配置这些路径不代表存储挂载、录像能力或容量已验证。
type StorageConfig struct {
	ApplicationRoot string `json:"application_root"`
	RecordingRoot   string `json:"recording_root"`
}

// Load 有界读取并严格解码一个配置对象。
// 未知字段、多个 JSON 值和非法设备标识均视为错误。
// 返回前只检查本地参数，不尝试连接配置中的服务。
// 调用方负责检查具体运行模式要求的凭据与文件。
func Load(path string) (Config, error) {
	var cfg Config
	f, err := os.Open(path)
	if err != nil {
		return cfg, err
	}
	// 配置句柄由加载器独占，所有返回路径都关闭。
	defer f.Close()
	// 多读一个字节用于区分刚好达到上限与实际超限。
	// 读取预算固定为 64 KiB，避免无界文件消耗设备内存。
	data, err := io.ReadAll(io.LimitReader(f, 64*1024+1))
	if err != nil {
		return cfg, fmt.Errorf("read configuration: %w", err)
	}
	// 不能只截断后继续解析，否则超限尾部可能被忽略。
	if len(data) > 64*1024 {
		return cfg, errors.New("configuration exceeds 64 KiB")
	}
	// 拒绝未知字段，及时暴露配置拼写错误。
	// 再次解码必须得到 EOF，防止尾部藏有第二份配置。
	d := json.NewDecoder(bytes.NewReader(data))
	d.DisallowUnknownFields()
	if err := d.Decode(&cfg); err != nil {
		return cfg, errors.New("invalid configuration JSON")
	}
	// EOF 证明整个文件已经消费完毕。
	var trailing any
	if err := d.Decode(&trailing); err != io.EOF {
		return cfg, errors.New("configuration must contain one JSON object")
	}
	// 身份缺失时不使用机器名或随机值替代。
	if cfg.DeviceID == "" {
		return cfg, errors.New("device_id is required")
	}
	// 限制 Topic 标识字符，避免斜杠或通配符改变设备隔离边界。
	for _, r := range cfg.DeviceID {
		if !(r >= 'a' && r <= 'z' || r >= 'A' && r <= 'Z' || r >= '0' && r <= '9' || r == '-' || r == '_') {
			return cfg, errors.New("device_id must contain only letters, digits, dash or underscore")
		}
	}
	// 字符合法与长度合法是独立约束。
	if len(cfg.DeviceID) > 128 {
		return cfg, errors.New("device_id is too long")
	}
	// 帧预算必须非零且不超过全局 2 MiB 上限。
	// Unix socket 路径是媒体通道的必要参数。
	if cfg.Media.MaxPayloadBytes == 0 || cfg.Media.MaxPayloadBytes > 2*1024*1024 {
		return cfg, fmt.Errorf("media.max_payload_bytes must be within 1..%d", 2*1024*1024)
	}
	if cfg.Media.SocketPath == "" {
		return cfg, errors.New("media.socket_path is required")
	}
	if cfg.Recording != nil {
		if _, err := cfg.Recording.Options(cfg.Storage.RecordingRoot); err != nil {
			return cfg, err
		}
		if cfg.Recording.Enabled && cfg.Media.Executable == "" {
			return cfg, errors.New("recording requires the real media executable")
		}
	}
	// 返回值只表示配置格式通过。
	// 凭据和硬件的运行检查由使用模块负责。
	if cfg.ThumbnailUpload != nil {
		if err := cfg.ThumbnailUpload.Validate(); err != nil {
			return cfg, err
		}
	}
	return cfg, nil
}
