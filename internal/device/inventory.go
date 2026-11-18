package device

import (
	"encoding/json"
	"errors"
	"io"
	"os"
	"strings"
	"time"
	"unicode"
	"unicode/utf8"

	"github.com/cubeeAi/cubee-IPC/internal/cubee"
)

// Hardware 描述安装时确认的硬件身份。
// 字段来自可信安装清单，不通过型号名称推断实际接线。
type Hardware struct {
	// Model 为产品型号；芯片型号单独存放。
	Model string `json:"model"`
	// Revision 仅在板卡版本已经核实时填写。
	Revision  string `json:"revision,omitempty"`
	ChipModel string `json:"chipModel,omitempty"`
}

// Module 描述可独立发布的模块版本。
// 模块身份由 Code 与 ArtifactType 共同确定，不按进程数拆分。
type Module struct {
	// Code 为平台模块标识，应用固件固定为 MAIN。
	Code string `json:"moduleCode"`
	// ArtifactType 区分固件、模型、资源等发布对象。
	ArtifactType string `json:"artifactType"`
	Version      string `json:"version"`
	// BuildID 可选，用于关联一次可复现构建。
	BuildID string `json:"buildId,omitempty"`
	// SHA256 可选；存在时必须为 64 位十六进制摘要。
	SHA256 string `json:"sha256,omitempty"`
}

// Inventory is trusted installation metadata, not desired hardware state.
// Modules are independently released upgrade objects, not executable processes.
// Inventory 保存实际安装的硬件与模块元数据。
// 它用于版本报告，不表示目标硬件状态或升级执行计划。
type Inventory struct {
	Hardware Hardware `json:"hardware"`
	// Modules 只包含已安装模块，数量与身份均受校验。
	Modules []Module `json:"modules"`
}

// versionInfo 是遥测中的版本信息对象。
// ReportedAt 使用 UTC 文本时间，Boot 关联真实系统启动。
type versionInfo struct {
	SchemaVersion int             `json:"schemaVersion"`
	Hardware      Hardware        `json:"hardware"`
	Boot          BootInformation `json:"boot"`
	Modules       []Module        `json:"modules"`
	// ReportedAt 是生成本次报告的时间，不是固件构建时间。
	ReportedAt string `json:"reportedAt"`
}

// textValid 校验元数据的 UTF-8、字符数及控制字符。
// required 为真时，纯空白也视为缺失。
// 限制按 Unicode 字符计数，避免中文元数据被按字节误截断。
func textValid(s string, max int, required bool) bool {
	if !utf8.ValidString(s) || utf8.RuneCountInString(s) > max || (required && strings.TrimSpace(s) == "") {
		return false
	}
	// 控制字符不得进入产品和模块文本。
	// 合法 UTF-8 也可能包含不可打印字符。
	for _, r := range s {
		if unicode.IsControl(r) {
			return false
		}
	}
	return true
}

// numeric 判断非空字符串是否全由 ASCII 十进制数字组成。
// 此检查不接受符号、空白或其他 Unicode 数字。
func numeric(s string) bool {
	// 空值不是有效数字标识。
	if s == "" {
		return false
	}
	for _, r := range s {
		if r < '0' || r > '9' {
			return false
		}
	}
	return true
}

// identifiers 检查 SemVer 的点分隔附加标识。
// 预发布中的纯数字段禁止前导零，构建元数据允许前导零。
func identifiers(s string, noLeadingZero bool) bool {
	// 点分隔的每段都不能为空。
	// 数字预发布标识额外禁止前导零。
	for _, p := range strings.Split(s, ".") {
		if p == "" || noLeadingZero && numeric(p) && len(p) > 1 && p[0] == '0' {
			return false
		}
		for _, r := range p {
			if !(r >= '0' && r <= '9' || r >= 'a' && r <= 'z' || r >= 'A' && r <= 'Z' || r == '-') {
				return false
			}
		}
	}
	return true
}

// semver 校验 MAJOR.MINOR.PATCH 及可选的预发布、构建后缀。
// 核心版本恰好有三段，且数字段禁止前导零。
// 固件禁止后缀的额外要求由清单加载器实施。
func semver(s string) bool {
	// 先分离构建元数据。
	// 加号存在时后面的标识必须完整。
	core, build, hasBuild := strings.Cut(s, "+")
	if hasBuild && !identifiers(build, false) {
		return false
	}
	// 预发布与构建后缀采用不同数字规则。
	// 不能把构建字段规则直接套给预发布。
	core, pre, hasPre := strings.Cut(core, "-")
	if hasPre && !identifiers(pre, true) {
		return false
	}
	// 核心版本严格三段。
	// 不接受 v 前缀或省略 PATCH。
	fields := strings.Split(core, ".")
	if len(fields) != 3 {
		return false
	}
	for _, p := range fields {
		if !numeric(p) || len(p) > 1 && p[0] == '0' {
			return false
		}
	}
	return true
}

// readLimited 只读取普通文件形式的安装清单。
// 16 KiB 的读取上限与 MQTT 版本上报预算配套。
// 错误只说明操作上下文，不附带文件内容。
func readLimited(path string) ([]byte, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, errors.New("cannot open installed inventory")
	}
	defer f.Close()
	// 防止把设备节点或其他特殊文件当成安装清单。
	// 实际内容仍须通过长度预算。
	stat, err := f.Stat()
	if err != nil || !stat.Mode().IsRegular() {
		return nil, errors.New("installed inventory must be a regular file")
	}
	data, err := io.ReadAll(io.LimitReader(f, 16*1024+1))
	if err != nil || len(data) > 16*1024 {
		return nil, errors.New("installed inventory exceeds limit")
	}
	// 数据副本的后续寿命由调用者管理。
	return data, nil
}

// loadInventory 校验实际安装清单并拒绝重复模块身份。
// 所有字段、版本格式、摘要与模块类型都在返回前检查。
// 缺少清单时正式连接失败，不用样例或默认值假装已安装。
func loadInventory(path string) (Inventory, error) {
	var inv Inventory
	// 正式模式不能缺少安装事实。
	if path == "" {
		return inv, errors.New("installed_inventory_file with actual hardware and module versions is required for --connect")
	}
	// 清单读取不借用调用者的配置缓冲。
	// 返回独立数据供严格解码。
	data, err := readLimited(path)
	if err != nil {
		return inv, err
	}
	// 清单未知字段同样拒绝。
	if err = cubee.DecodeJSON(data, &inv); err != nil {
		return inv, err
	}
	// 硬件身份与模块数量都由可信安装输入给定。
	// 缺失事实时拒绝，不从型号推断默认值。
	if !textValid(inv.Hardware.Model, 100, true) || !textValid(inv.Hardware.Revision, 100, false) ||
		!textValid(inv.Hardware.ChipModel, 100, false) || len(inv.Modules) < 1 || len(inv.Modules) > 64 {
		return Inventory{}, errors.New("invalid installed hardware or module inventory")
	}
	// 模块身份独立去重。
	// 同名不同 artifactType 可以表示不同对象。
	seen := make(map[string]bool)
	for _, m := range inv.Modules {
		// 应用固件按平台合同固定使用 MAIN 和三段纯数字版本。
		// 其他发布类型仍使用统一的 SemVer 校验。
		if m.ArtifactType == "FIRMWARE" && (m.Code != "MAIN" || strings.ContainsAny(m.Version, "-+")) {
			return Inventory{}, errors.New("application firmware requires MAIN and a numeric MAJOR.MINOR.PATCH version")
		}
		// 只接受合同列出的发布类型。
		// 新增类型需要正式接口变更。
		validType := m.ArtifactType == "FIRMWARE" || m.ArtifactType == "MODEL" || m.ArtifactType == "RESOURCE" ||
			m.ArtifactType == "CONFIG" || m.ArtifactType == "FACTORY_IMAGE" || m.ArtifactType == "CREDENTIAL"
		if !textValid(m.Code, 50, true) || !textValid(m.Version, 100, true) || !semver(m.Version) ||
			!textValid(m.BuildID, 100, false) || !validType {
			return Inventory{}, errors.New("invalid installed module metadata")
		}
		// 发布包摘要为可选字段。
		// 存在就严格核对长度和十六进制字符。
		if m.SHA256 != "" {
			// 必须为完整 SHA-256，不能用截断前缀。
			if len(m.SHA256) != 64 {
				return Inventory{}, errors.New("invalid installed module digest")
			}
			for _, r := range m.SHA256 {
				if !(r >= '0' && r <= '9' || r >= 'a' && r <= 'f' || r >= 'A' && r <= 'F') {
					return Inventory{}, errors.New("invalid installed module digest")
				}
			}
		}
		// 用不可出现在合法文本中的分隔符组合身份，避免拼接歧义。
		// 重复身份即拒绝整份清单，防止同一模块上报多个版本。
		key := m.Code + "\x00" + m.ArtifactType
		// 重复身份拒绝整份清单。
		if seen[key] {
			return Inventory{}, errors.New("duplicate installed module identity")
		}
		// 校验通过后才记录模块身份。
		seen[key] = true
	}
	// 完整清单全部通过后才用于上报。
	// 不部分采用有错误的模块列表。
	return inv, nil
}

// telemetry 将安装清单与实际启动证据编码为版本遥测。
// 同一次调用使用传入时间同时生成 Unix 秒与 UTC 文本。
// 最终报文不得超过 16 KiB，不包含尚未采集的硬件属性。
func (inv Inventory) telemetry(boot BootInformation, now time.Time) ([]byte, error) {
	// 启动证据必须先通过自身校验，才能进入可信版本报告。
	// 不接受应用自行扩展的启动原因字符串。
	if !validBootID(boot.ID) || (boot.Reason != BootReasonUnknown && boot.Reason != BootReasonWatchdog) {
		return nil, errors.New("invalid observed boot information")
	}
	// 版本对象包含硬件、模块与启动事实。
	// 外层 Unix 时间与 reportedAt 使用同一传入时刻。
	data, err := json.Marshal(struct {
		SchemaVersion int         `json:"schemaVersion"`
		Timestamp     int64       `json:"ts"`
		VersionInfo   versionInfo `json:"versionInfo"`
	}{1, now.Unix(), versionInfo{1, inv.Hardware, boot, inv.Modules, now.UTC().Format(time.RFC3339)}})
	if err != nil {
		return nil, err
	}
	// 编码后检查实际 MQTT 载荷大小。
	// Unicode 与 JSON 转义可能增加字节数。
	if len(data) > 16*1024 {
		return nil, errors.New("versionInfo exceeds MQTT payload budget")
	}
	return data, nil
}
