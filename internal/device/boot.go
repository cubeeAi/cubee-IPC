// Package device 协调本地设备状态与平台控制协议。
// 启动证据只来自 Linux 提供的只读接口，缺失原因保持 UNKNOWN。
package device

import (
	"errors"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

// 启动原因使用平台允许的枚举；没有证据时保持未知。
// 只有 watchdog 的明确复位标志才映射为 WATCHDOG_RESET。
const BootReasonUnknown = "UNKNOWN"
const BootReasonWatchdog = "WATCHDOG_RESET"

// BootInformation 报告本次 Linux 启动的真实标识和可识别原因。
// ID 取自内核 boot_id，不由应用随机生成或跨启动复用。
type BootInformation struct {
	// ID 用于平台区分进程重启与操作系统重新启动。
	ID string `json:"bootId"`
	// Reason 表示观测结论，证据不足时必须为 UNKNOWN。
	Reason string `json:"bootReason"`
}

// InspectBoot reads OS evidence only. It never opens /dev/watchdog, writes a
// reset register, derives a power-on cause from missing data, or creates a UUID.
// InspectBoot 从内核标准路径读取启动证据。
// 整个检查不会打开看门狗字符设备或写入复位寄存器。
// 只有启动 UUID 无法获取时返回错误，原因缺失仍可报告 UNKNOWN。
func InspectBoot() (BootInformation, error) {
	return inspectBootAt("/proc/sys/kernel/random/boot_id", "/sys/class/watchdog")
}

// validBootID 校验内核 UUID 的固定长度、分隔位置与小写十六进制字符。
// 全零 UUID 不能用来代表真实启动，因此明确拒绝。
func validBootID(id string) bool {
	// 固定 UUID 格式避免接受进程名或随意标识。
	if len(id) != 36 {
		return false
	}
	// 连字符只能位于标准四个分隔位置。
	for i, c := range id {
		if i == 8 || i == 13 || i == 18 || i == 23 {
			if c != '-' {
				return false
			}
			continue
		}
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f') {
			return false
		}
	}
	// 全零虽符合字符格式，仍不能作为实际身份。
	return id != "00000000-0000-0000-0000-000000000000"
}

// bootEvidence 读取带长度上限的只读证据文件。
// 额外读取一个字节用于发现超限，不把无限输入装入内存。
// 文件句柄在所有返回路径上关闭。
func bootEvidence(path string, limit int64) ([]byte, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	b, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil || int64(len(b)) > limit {
		return nil, errors.New("invalid bounded boot evidence")
	}
	return b, nil
}

// inspectBootAt 接受可替换的证据路径，便于主机测试。
// 必须先验证实际 boot UUID，再尝试补充 watchdog 证据。
// 目录或状态文件不可读时保留 UNKNOWN，不推断为上电启动。
func inspectBootAt(idPath, watchdogPath string) (BootInformation, error) {
	b, err := bootEvidence(idPath, 64)
	if err != nil {
		return BootInformation{}, errors.New("cannot read actual Linux boot ID")
	}
	// 默认原因保留 UNKNOWN，只接受正面证据升级结论。
	info := BootInformation{ID: strings.TrimSpace(string(b)), Reason: BootReasonUnknown}
	if !validBootID(info.ID) {
		return BootInformation{}, errors.New("invalid actual Linux boot UUID")
	}
	directory, err := os.Open(watchdogPath)
	// watchdog 目录缺失不妨碍真实启动 ID 上报。
	if err != nil {
		return info, nil
	}
	// 目录句柄也归检查函数独占。
	defer directory.Close()
	// 最多接受 16 个目录项，避免异常 sysfs 目录造成无界遍历。
	// 一次多读一项可以识别超过预算的目录。
	entries, err := directory.ReadDir(17)
	if (err != nil && err != io.EOF) || len(entries) > 16 {
		return info, nil
	}
	for _, entry := range entries {
		// 仅处理 watchdog 后跟数字的实例名，排除不相关节点。
		suffix, ok := strings.CutPrefix(entry.Name(), "watchdog")
		// 实例名不匹配时不尝试读取任意路径。
		if !ok || !numeric(suffix) || len(suffix) > 4 {
			continue
		}
		// 每个状态节点单独执行 32 字节预算。
		raw, err := bootEvidence(filepath.Join(watchdogPath, entry.Name(), "bootstatus"), 32)
		if err != nil {
			continue
		}
		// bootstatus 按无符号 32 位十进制解析。
		// 全一值常见于无效硬件读数，不能作为复位证据。
		// 其余位不用于猜测电源、软件重启或升级原因。
		status, err := strconv.ParseUint(strings.TrimSpace(string(raw)), 10, 32)
		// Linux WDIOF_CARDRESET=0x20. Zero, all-ones, absent and malformed
		// status cannot distinguish power-on, software reset or OTA restart.
		// 组合位中含 CARDRESET 也能提供明确看门狗证据。
		// 其他位不足以分类，不能推断为上电或软件复位。
		if err == nil && status != 0xffffffff && status&0x20 != 0 {
			info.Reason = BootReasonWatchdog
			break
		}
	}
	return info, nil
}
