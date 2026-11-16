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

type Hardware struct {
	Model     string `json:"model"`
	Revision  string `json:"revision,omitempty"`
	ChipModel string `json:"chipModel,omitempty"`
}
type Module struct {
	Code         string `json:"moduleCode"`
	ArtifactType string `json:"artifactType"`
	Version      string `json:"version"`
	BuildID      string `json:"buildId,omitempty"`
	SHA256       string `json:"sha256,omitempty"`
}

// Inventory is trusted installation metadata, not desired hardware state.
// It must describe every installed managed module with its actual version.
type Inventory struct {
	Hardware Hardware `json:"hardware"`
	Modules  []Module `json:"modules"`
}
type boot struct {
	ID string `json:"bootId"`
}
type versionInfo struct {
	SchemaVersion int      `json:"schemaVersion"`
	Hardware      Hardware `json:"hardware"`
	Boot          boot     `json:"boot"`
	Modules       []Module `json:"modules"`
	ReportedAt    string   `json:"reportedAt"`
}

func textValid(s string, max int, required bool) bool {
	if !utf8.ValidString(s) || utf8.RuneCountInString(s) > max || (required && strings.TrimSpace(s) == "") {
		return false
	}
	for _, r := range s {
		if unicode.IsControl(r) {
			return false
		}
	}
	return true
}
func numeric(s string) bool {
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
func identifiers(s string, noLeadingZero bool) bool {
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
func semver(s string) bool {
	core, build, hasBuild := strings.Cut(s, "+")
	if hasBuild && !identifiers(build, false) {
		return false
	}
	core, pre, hasPre := strings.Cut(core, "-")
	if hasPre && !identifiers(pre, true) {
		return false
	}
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
func readLimited(path string) ([]byte, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, errors.New("cannot open installed inventory")
	}
	defer f.Close()
	stat, err := f.Stat()
	if err != nil || !stat.Mode().IsRegular() {
		return nil, errors.New("installed inventory must be a regular file")
	}
	data, err := io.ReadAll(io.LimitReader(f, 16*1024+1))
	if err != nil || len(data) > 16*1024 {
		return nil, errors.New("installed inventory exceeds limit")
	}
	return data, nil
}
func loadInventory(path string) (Inventory, error) {
	var inv Inventory
	if path == "" {
		return inv, errors.New("installed_inventory_file with actual hardware and module versions is required for --connect")
	}
	data, err := readLimited(path)
	if err != nil {
		return inv, err
	}
	if err = cubee.DecodeJSON(data, &inv); err != nil {
		return inv, err
	}
	if !textValid(inv.Hardware.Model, 100, true) || !textValid(inv.Hardware.Revision, 100, false) ||
		!textValid(inv.Hardware.ChipModel, 100, false) || len(inv.Modules) < 1 || len(inv.Modules) > 64 {
		return Inventory{}, errors.New("invalid installed hardware or module inventory")
	}
	seen := make(map[string]bool)
	for _, m := range inv.Modules {
		validType := m.ArtifactType == "FIRMWARE" || m.ArtifactType == "MODEL" || m.ArtifactType == "RESOURCE" ||
			m.ArtifactType == "CONFIG" || m.ArtifactType == "FACTORY_IMAGE" || m.ArtifactType == "CREDENTIAL"
		if !textValid(m.Code, 50, true) || !textValid(m.Version, 100, true) || !semver(m.Version) ||
			!textValid(m.BuildID, 100, false) || !validType {
			return Inventory{}, errors.New("invalid installed module metadata")
		}
		if m.SHA256 != "" {
			if len(m.SHA256) != 64 {
				return Inventory{}, errors.New("invalid installed module digest")
			}
			for _, r := range m.SHA256 {
				if !(r >= '0' && r <= '9' || r >= 'a' && r <= 'f' || r >= 'A' && r <= 'F') {
					return Inventory{}, errors.New("invalid installed module digest")
				}
			}
		}
		key := m.Code + "\x00" + m.ArtifactType
		if seen[key] {
			return Inventory{}, errors.New("duplicate installed module identity")
		}
		seen[key] = true
	}
	return inv, nil
}
func readBootID() (string, error) {
	// Kernel boot ID remains stable across application restarts in one OS boot.
	f, err := os.Open("/proc/sys/kernel/random/boot_id")
	if err != nil {
		return "", errors.New("cannot read actual Linux boot ID")
	}
	defer f.Close()
	raw, err := io.ReadAll(io.LimitReader(f, 102))
	id := strings.TrimSpace(string(raw))
	if err != nil || !textValid(id, 100, true) || len(raw) > 101 {
		return "", errors.New("invalid Linux boot ID")
	}
	return id, nil
}
func (inv Inventory) telemetry(bootID string, now time.Time) ([]byte, error) {
	data, err := json.Marshal(struct {
		SchemaVersion int         `json:"schemaVersion"`
		Timestamp     int64       `json:"ts"`
		VersionInfo   versionInfo `json:"versionInfo"`
	}{1, now.Unix(), versionInfo{1, inv.Hardware, boot{bootID}, inv.Modules, now.UTC().Format(time.RFC3339)}})
	if err != nil {
		return nil, err
	}
	if len(data) > 16*1024 {
		return nil, errors.New("versionInfo exceeds MQTT payload budget")
	}
	return data, nil
}
