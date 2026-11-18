// 本文件使用本机测试输入验证协议与生命周期边界。
// 测试替身不代表真实硬件或平台已经通过验收。
package device

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

const fixtureBootID = "11111111-1111-4111-8111-111111111111"

// TestBootReasonUsesPositiveEvidenceOnly 验证复位证据分类。
// 所有 proc/sysfs 文件都位于临时目录。
// 只在 WDIOF_CARDRESET 置位时报告 watchdog。
// 缺失、零、坏格式和全一值保持 UNKNOWN。
// 不打开真实看门狗或写复位寄存器。
func TestBootReasonUsesPositiveEvidenceOnly(t *testing.T) {
	// 同一解析路径覆盖有效、缺失和损坏证据。
	// 组合位也应识别明确 watchdog 标志。
	// 其余状态一律保留未知。
	for _, test := range []struct{ name, status, expected string }{
		{"absent", "", BootReasonUnknown}, {"zero", "0", BootReasonUnknown},
		{"watchdog", "32", BootReasonWatchdog}, {"combined", "48", BootReasonWatchdog},
		{"other_cause", "16", BootReasonUnknown}, {"malformed", "bad", BootReasonUnknown},
		{"unsupported", "4294967295", BootReasonUnknown}, {"oversized", strings.Repeat("3", 40), BootReasonUnknown},
	} {
		t.Run(test.name, func(t *testing.T) {
			dir := t.TempDir()
			id := filepath.Join(dir, "id")
			os.WriteFile(id, []byte(fixtureBootID+"\n"), 0600)
			wdt := filepath.Join(dir, "watchdogs")
			if test.status != "" {
				os.MkdirAll(filepath.Join(wdt, "watchdog0"), 0700)
				os.WriteFile(filepath.Join(wdt, "watchdog0", "bootstatus"), []byte(test.status+"\n"), 0600)
			}
			// 输入通过临时证据路径注入。
			// 断言同时覆盖 ID 和原因，避免分类时改写身份。
			// 不依赖开发机真实启动原因。
			info, err := inspectBootAt(id, wdt)
			if err != nil || info.ID != fixtureBootID || info.Reason != test.expected {
				t.Fatalf("incorrect evidence classification: %#v %v", info, err)
			}
		})
	}
}

// TestBootUUIDFailsWithoutInventingProcessIdentity 验证启动身份必须真实有效。
// 空值、占位文本、全零与超长输入都失败。
// 内核文件缺失也不能生成进程随机 ID。
// 错误不能退化成看似成功的替代证据。
func TestBootUUIDFailsWithoutInventingProcessIdentity(t *testing.T) {
	// 每类非法值都建独立文件。
	// 包含长度和格式都像 UUID 的全零占位。
	// 避免只校验字符串长度。
	for _, value := range []string{"", "process-start", "00000000-0000-0000-0000-000000000000", strings.Repeat("x", 100)} {
		path := filepath.Join(t.TempDir(), "id")
		os.WriteFile(path, []byte(value), 0600)
		if _, err := inspectBootAt(path, "/missing"); err == nil {
			t.Fatal("invalid boot identity accepted")
		}
	}
	// 文件缺失与文件格式错误分别覆盖。
	// 不能在缺失路径偷偷生成 UUID。
	// 此失败应传给正式运行入口。
	if _, err := inspectBootAt(filepath.Join(t.TempDir(), "missing"), "/missing"); err == nil {
		t.Fatal("missing kernel boot ID was replaced by a process UUID")
	}
}

// TestBootSnapshotStableAcrossReportsAndApplicationReads 验证启动快照。
// 同一内核 ID 多次读取必须一致。
// 后续报告复用已捕获快照。
// 模拟系统新启动后，重新检查应读到新 ID。
// 应用报告时间变化不等于系统重启。
func TestBootSnapshotStableAcrossReportsAndApplicationReads(t *testing.T) {
	dir := t.TempDir()
	id := filepath.Join(dir, "id")
	os.WriteFile(id, []byte(fixtureBootID), 0600)
	snapshot, err := inspectBootAt(id, filepath.Join(dir, "missing"))
	if err != nil {
		t.Fatal(err)
	}
	again, err := inspectBootAt(id, filepath.Join(dir, "missing"))
	if err != nil || again != snapshot {
		t.Fatal("application restart changed kernel boot ID")
	}
	// 修改底层文件模拟新的操作系统启动。
	// 旧快照仍代表原来那次系统启动。
	// 报告函数不得重新读取并替换它。
	nextID := "22222222-2222-4222-8222-222222222222"
	os.WriteFile(id, []byte(nextID), 0600)
	inv := Inventory{Hardware: Hardware{Model: "CB-CAM-001", ChipModel: "Hi3516CV610"}, Modules: []Module{{Code: "MAIN", ArtifactType: "FIRMWARE", Version: "0.1.0"}}}
	// 报告时间递增但 boot_id 固定。
	// 平台应把这些报告识别为同一次启动。
	for i := 0; i < 2; i++ {
		data, err := inv.telemetry(snapshot, time.Unix(1794800000+int64(i), 0))
		if err != nil {
			t.Fatal(err)
		}
		var report struct {
			Version versionInfo `json:"versionInfo"`
		}
		if err = json.Unmarshal(data, &report); err != nil {
			t.Fatal(err)
		}
		if report.Version.Boot != snapshot {
			t.Fatal("repeat report or reconnect replaced captured boot identity")
		}
	}
	// 新一次检查应看到变化后的内核证据。
	// 与原快照并存，用于区分读取与报告职责。
	// 应用自身不能杜撰新启动。
	next, err := inspectBootAt(id, filepath.Join(dir, "missing"))
	if err != nil || next.ID != nextID || next.ID == snapshot.ID {
		t.Fatal("new OS boot identity not observed")
	}
}

// TestFirmwareUpgradeObjectAndNumericReleaseVersion 验证固件合同。
// 应用与媒体进程共同属于 MAIN。
// 版本只接受纯数字的三段格式。
// 开发后缀和构建后缀不作为正式固件版本。
// 未提供发布包摘要时保持空值。
func TestFirmwareUpgradeObjectAndNumericReleaseVersion(t *testing.T) {
	path := filepath.Join(t.TempDir(), "installed.json")
	// 同一 FIRMWARE 类型使用不同模块名和版本后缀。
	// 合法 SemVer 不一定是合法正式固件版本。
	// MAIN 与纯数字三段是额外合同要求。
	for _, test := range []struct {
		code, version string
		valid         bool
	}{
		{"MAIN", "0.1.0", true}, {"MAIN", "1.2.0", true},
		{"CUBEE_IPC", "0.1.0", false}, {"CUBEE_MEDIA", "0.1.0", false}, {"MEDIA", "0.1.0", false},
		{"MAIN", "0.1.0-dev.20261116", false}, {"MAIN", "1.2.0+build", false},
	} {
		data, _ := json.Marshal(Inventory{Hardware: Hardware{Model: "CB-CAM-001", ChipModel: "Hi3516CV610"}, Modules: []Module{{Code: test.code, ArtifactType: "FIRMWARE", Version: test.version}}})
		os.WriteFile(path, data, 0600)
		inv, err := loadInventory(path)
		if (err == nil) != test.valid {
			t.Fatalf("incorrect firmware policy for %s %s: %v", test.code, test.version, err)
		}
		// 组件可执行文件摘要不是发布包摘要。
		// 清单省略发布包摘要时必须保持省略。
		// 测试防止自动填入不等价的文件哈希。
		if err == nil && inv.Modules[0].SHA256 != "" {
			t.Fatal("missing package checksum was invented")
		}
	}
}
