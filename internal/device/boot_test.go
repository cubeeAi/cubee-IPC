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

func TestBootReasonUsesPositiveEvidenceOnly(t *testing.T) {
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
			info, err := inspectBootAt(id, wdt)
			if err != nil || info.ID != fixtureBootID || info.Reason != test.expected {
				t.Fatalf("incorrect evidence classification: %#v %v", info, err)
			}
		})
	}
}
func TestBootUUIDFailsWithoutInventingProcessIdentity(t *testing.T) {
	for _, value := range []string{"", "process-start", "00000000-0000-0000-0000-000000000000", strings.Repeat("x", 100)} {
		path := filepath.Join(t.TempDir(), "id")
		os.WriteFile(path, []byte(value), 0600)
		if _, err := inspectBootAt(path, "/missing"); err == nil {
			t.Fatal("invalid boot identity accepted")
		}
	}
	if _, err := inspectBootAt(filepath.Join(t.TempDir(), "missing"), "/missing"); err == nil {
		t.Fatal("missing kernel boot ID was replaced by a process UUID")
	}
}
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
	nextID := "22222222-2222-4222-8222-222222222222"
	os.WriteFile(id, []byte(nextID), 0600)
	inv := Inventory{Hardware: Hardware{Model: "CB-CAM-001", ChipModel: "Hi3516CV610"}, Modules: []Module{{Code: "MAIN", ArtifactType: "FIRMWARE", Version: "0.1.0"}}}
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
	next, err := inspectBootAt(id, filepath.Join(dir, "missing"))
	if err != nil || next.ID != nextID || next.ID == snapshot.ID {
		t.Fatal("new OS boot identity not observed")
	}
}
func TestFirmwareUpgradeObjectAndNumericReleaseVersion(t *testing.T) {
	path := filepath.Join(t.TempDir(), "installed.json")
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
		if err == nil && inv.Modules[0].SHA256 != "" {
			t.Fatal("missing package checksum was invented")
		}
	}
}
