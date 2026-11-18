// 属性状态与观看命令日志分别持久化，保留原有幂等历史。
// 两种文件承担不同职责，不能把请求确认当作配置事实。
// 新设备与缺少旧录像许可的设备默认保持录像关闭。
// 只有旧本地配置已明确授权的全时录像才允许迁移。
// 迁移保留现有目标片长，不推断尚未实现的音频意图。
// 属性文件必须是完整且受版本约束的对象。
// 文件损坏、超限和版本不符必须显式失败。
// 读取时不因字段处在本机磁盘而跳过边界检查。
// 时区定义固定来自本仓库已选择的 Go 发行包。
// 设备不需要临时联网下载时区数据。
// 归档条目名称按精确 IANA 名称查找。
// 目录穿越、绝对路径、控制字符和未知名称都被拒绝。
// 解压条目设独立上限，压缩包不能放大内存分配。
// TZif 内容还要经过标准库解析，名称合法不足以证明可用。
// 返回的解压字节属于调用者，不借用可失效归档缓冲。
// 系统 localtime 与属性状态都只保存公开时区事实。
// 写入使用与目标同目录的私有临时文件。
// 目标替换之前先完成数据同步和句柄关闭。
// 目录项同步之后才把本次状态当作已提交。
// 失败时旧完整文件仍是恢复依据，不能先删除旧目标。
// 属性事实独立持久化；命令幂等继续由现有控制日志提供。
// IANA 数据来自固定 Go 1.27.4 发行包，原版许可一并保留。
package device

import (
	"archive/zip"
	"bytes"
	_ "embed"
	"encoding/json"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"io"
	"os"
	"path/filepath"
	"strings"
	"time"
)

// zoneArchive 提供设备离线运行所需的公开时区定义。
//
//go:embed tzdata/zoneinfo.zip
var zoneArchive []byte

// defaultTimeZone 是未保存过时区选择时的产品默认地区。
// 启动会先应用真实 TZif，再保存属性并允许遥测，不以字符串替代执行。
const defaultTimeZone = "Asia/Shanghai"

// propertyState 仅保存已经执行的配置，不保存请求和上传地址。
// 独立版本避免让旧观看日志被额外字段破坏。
type propertyState struct {
	// SchemaVersion 固定此属性文件的格式。
	SchemaVersion int `json:"schemaVersion"`
	// Recording 始终完整，运行故障不篡改用户许可。
	Recording recording.Settings `json:"recordingSettings"`
	// Detection 保存整份通道配置，旧快照从本地录像检测许可迁移一次。
	Detection recording.DetectionSettings `json:"detectionSettings"`
	// TimeZone 保存已选择的 IANA 地区；缺省上海在启动应用后才允许上报。
	TimeZone string `json:"timeZone,omitempty"`
	// 显示保存配置意图；媒体运行时先执行，空闲时由下次启动恢复。
	// OSDMode 只控制覆盖层内容，TimeFormat 和 TimeZone 保持独立。
	OSDMode string `json:"osdMode,omitempty"`
	// TimeFormat 保存独立小时制，旧空串表示此前未启用时间。
	TimeFormat string `json:"timeFormat,omitempty"`
	// NightVisionMode 仍只在已有真实执行能力时保存，本轮不增加夜视支持。
	NightVisionMode string `json:"nightVisionMode,omitempty"`
}

// zoneData 只接纳归档中的合法 IANA 名称，拒绝目录逃逸和固定偏移。
// 返回的数据由调用者拥有，并通过标准 TZif 解析再次验证。
// 名称必须精确存在于固定归档。
// 外部输入不能选择宿主机任意路径。
// 压缩和未压缩尺寸分别受实现边界约束。
// 返回前检查读取与关闭两种错误。
// 标准解析器需要接受该 TZif 才返回成功。
// 调用者独立拥有返回字节，归档读取器不跨请求共享可变状态。
// 该查找不修改 time.Local 全局变量。
// 因此不会与已有 Go 工作线程产生时区指针竞争。
// 输入名称只用于归档条目比较，不能拼接系统路径或接受父目录跳转。
// 数据读取设独立大小限制，IANA 规则解析失败不会退回固定 UTC 偏移。
// 返回字节属于调用者，可用于原子文件发布或构造只读 Location。
// 构造显示用 Location 不改全局 time.Local，避免其他工作者读写竞争。
// 更新 /etc/localtime 也不调整系统 Unix 时间，历史录像 UTC 保持原值。
func zoneData(name string) ([]byte, error) {
	data, _, err := readZone(name)
	return data, err
}

// readZone 只解析一次时区，持久化使用原字节，显示缓存使用得到的规则。
func readZone(name string) ([]byte, *time.Location, error) {
	if name == "" || len(name) > 64 || strings.Contains(name, "..") || strings.HasPrefix(name, "/") || strings.ContainsAny(name, "\\\x00\r\n") {
		return nil, nil, errors.New("invalid IANA time zone")
	}
	archive, err := zip.NewReader(bytes.NewReader(zoneArchive), int64(len(zoneArchive)))
	if err != nil {
		return nil, nil, err
	}
	for _, entry := range archive.File {
		if entry.Name != name {
			continue
		}
		if entry.UncompressedSize64 > 65536 {
			return nil, nil, errors.New("timezone entry exceeds budget")
		}
		file, err := entry.Open()
		if err != nil {
			return nil, nil, err
		}
		data, readErr := io.ReadAll(io.LimitReader(file, 65537))
		closeErr := file.Close()
		if readErr != nil || closeErr != nil || len(data) > 65536 {
			return nil, nil, errors.New("cannot read timezone data")
		}
		loc, err := time.LoadLocationFromTZData(name, data)
		return data, loc, err
	}
	return nil, nil, errors.New("unknown IANA time zone")
}

// atomicPropertyFile 同目录写入并同步后替换，最后同步目录项。
// 该函数只在后台执行，失败不得冒充持久化成功。
// 目标必须由设备配置选择，外部消息只提供合法属性值。
// 新临时文件与正式文件位于同一目录。
// 权限在数据写入之前落实。
// os.File.Write 的短写错误不能被忽略。
// 同步文件完成后还要检查 Close。
// rename 失败保留旧正式对象。
// 目录打开、目录同步和关闭也分别检查。
// 清理只删除本次创建的临时名称。
// 不会先清空旧状态来腾出位置。
// 该调用应位于独立属性工作者中。
func atomicPropertyFile(path string, data []byte, mode os.FileMode) error {
	dir := filepath.Dir(path)
	file, err := os.CreateTemp(dir, ".cubee-property-*")
	if err != nil {
		return err
	}
	defer os.Remove(file.Name())
	if err = file.Chmod(mode); err == nil {
		_, err = file.Write(data)
	}
	if err == nil {
		err = file.Sync()
	}
	closed := file.Close()
	if err != nil || closed != nil {
		return errors.Join(err, closed)
	}
	if err = os.Rename(file.Name(), path); err != nil {
		return err
	}
	directory, err := os.Open(dir)
	if err != nil {
		return err
	}
	synced := directory.Sync()
	return errors.Join(synced, directory.Close())
}

// loadProperties 仅迁移旧配置里显式开启的连续录像许可。
// 不存在属性文件时保留安全默认，损坏文件必须报错。
// 只把真正不存在的文件当成首次初始化。
// 权限错误不能当作缺省配置继续。
// 文件最大十六 KiB，多读一字节区分恰好达到上限和超限。
// 版本字段与完整录像对象均必须存在。
// 录像对象继续使用正式八字段校验器。
// 未知结构字段使恢复明确失败。
// 已开启但未实现的事件模式不能静默切到全时。
// 持久时区须在当前归档中仍合法。
// 历史显示枚举也要经过范围检查。
// 返回状态在交给工作者之前由主循环持有。
// 恢复本身不会启动摄像头或准备存储。
// 旧本地许可的迁移不会打开录像音轨。
func loadProperties(path string, cfg config.Config) (propertyState, error) {
	state := propertyState{SchemaVersion: 1, Recording: recording.DefaultSettings(), TimeZone: defaultTimeZone, TimeFormat: "24h", OSDMode: "timeLogo"}
	// 只有旧快照缺少该字段时继承原检测开关；显式空数组在解码时覆盖此值。
	state.Detection = recording.DefaultDetectionSettings(cfg.Recording != nil && cfg.Recording.Detection.Enabled)
	file, err := os.Open(path)
	if errors.Is(err, os.ErrNotExist) {
		if cfg.Recording != nil && cfg.Recording.Enabled {
			options, e := cfg.Recording.Options(cfg.Storage.RecordingRoot)
			if e != nil {
				return state, e
			}
			state.Recording.Enabled = true
			state.Recording.Mode = "continuous"
			state.Recording.ClipDurationSec = options.SegmentSeconds
		}
		return state, nil
	}
	if err != nil {
		return state, err
	}
	data, readErr := io.ReadAll(io.LimitReader(file, 16385))
	closed := file.Close()
	if readErr != nil || closed != nil || len(data) > 16384 {
		return state, errors.New("cannot read bounded property state")
	}
	// 版本一属性文件必须有完整八字段策略，不能用内存初值掩盖缺项。
	var stored map[string]json.RawMessage
	if json.Unmarshal(data, &stored) != nil || len(stored["schemaVersion"]) == 0 {
		return state, errors.New("property state required fields missing")
	}
	parsed, parseErr := recording.ParseSettings(stored["recordingSettings"])
	if parseErr != nil {
		return state, parseErr
	}
	// 旧快照不带模式时按原来是否保存时间格式迁移，不能自动开启品牌。
	// 新安装才采用 timeLogo；旧快照显式无时间格式保持关闭。
	state.OSDMode = "off"
	state.TimeFormat = ""
	if format, ok := stored["timeFormat"]; ok && string(format) != `""` && string(format) != "null" {
		state.OSDMode = "time"
	}
	state.Recording = parsed
	if err = cubee.DecodeJSON(data, &state); err != nil {
		return state, err
	}
	if state.SchemaVersion != 1 {
		return state, errors.New("unsupported property state version")
	}
	if state.Recording.Enabled && state.Recording.Mode != "continuous" {
		return state, errors.New("persisted recording mode not implemented")
	}
	if err = state.Recording.Validate(); err != nil {
		return state, err
	}
	// 旧快照可能显式保存空字符串，等同于尚未选择地区。
	// 非空持久选择保持原值，非法名称仍按损坏配置拒绝。
	if state.TimeZone == "" {
		state.TimeZone = defaultTimeZone
	}
	if state.TimeZone != "" {
		if _, err = zoneData(state.TimeZone); err != nil {
			return state, err
		}
	}
	// 显式新模式必须合法，null/空串不等于关闭；旧缺项已经完成迁移。
	if state.OSDMode != "off" && state.OSDMode != "time" && state.OSDMode != "timeLogo" {
		return state, errors.New("invalid persisted OSD mode")
	}
	if raw, ok := stored["osdMode"]; ok && bytes.Equal(bytes.TrimSpace(raw), []byte("null")) {
		return state, errors.New("invalid persisted OSD mode")
	}
	if state.TimeFormat != "" && state.TimeFormat != "12h" && state.TimeFormat != "24h" {
		return state, errors.New("invalid persisted time format")
	}
	if state.NightVisionMode != "" && state.NightVisionMode != "infrared" && state.NightVisionMode != "off" {
		return state, errors.New("invalid persisted night vision")
	}
	return state, nil
}

// saveProperties 沿用控制文件的私有目录并保持有限数据量。
// 持久化失败属于控制状态故障，不能继续提交成功回执。
// 编码对象只包含实际应用的用户配置。
// 不保存正在等待的平台授权响应。
// 状态文件使用私有权限。
// 任何失败被包装为控制持久化故障。
// 上层收到该错误不能继续回报 DONE。
// 原命令的幂等日志继续由已有模块维护。
func saveProperties(path string, state propertyState) error {
	data, err := json.Marshal(state)
	if err == nil {
		err = atomicPropertyFile(path, data, 0600)
	}
	if err != nil {
		return errors.Join(errControlState, err)
	}
	return nil
}
