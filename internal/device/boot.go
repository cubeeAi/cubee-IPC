package device

import (
	"errors"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"
)

const BootReasonUnknown = "UNKNOWN"
const BootReasonWatchdog = "WATCHDOG_RESET"

type BootInformation struct {
	ID     string `json:"bootId"`
	Reason string `json:"bootReason"`
}

// InspectBoot reads OS evidence only. It never opens /dev/watchdog, writes a
// reset register, derives a power-on cause from missing data, or creates a UUID.
func InspectBoot() (BootInformation, error) {
	return inspectBootAt("/proc/sys/kernel/random/boot_id", "/sys/class/watchdog")
}

func validBootID(id string) bool {
	if len(id) != 36 {
		return false
	}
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
	return id != "00000000-0000-0000-0000-000000000000"
}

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

func inspectBootAt(idPath, watchdogPath string) (BootInformation, error) {
	b, err := bootEvidence(idPath, 64)
	if err != nil {
		return BootInformation{}, errors.New("cannot read actual Linux boot ID")
	}
	info := BootInformation{ID: strings.TrimSpace(string(b)), Reason: BootReasonUnknown}
	if !validBootID(info.ID) {
		return BootInformation{}, errors.New("invalid actual Linux boot UUID")
	}
	directory, err := os.Open(watchdogPath)
	if err != nil {
		return info, nil
	}
	defer directory.Close()
	entries, err := directory.ReadDir(17)
	if (err != nil && err != io.EOF) || len(entries) > 16 {
		return info, nil
	}
	for _, entry := range entries {
		suffix, ok := strings.CutPrefix(entry.Name(), "watchdog")
		if !ok || !numeric(suffix) || len(suffix) > 4 {
			continue
		}
		raw, err := bootEvidence(filepath.Join(watchdogPath, entry.Name(), "bootstatus"), 32)
		if err != nil {
			continue
		}
		status, err := strconv.ParseUint(strings.TrimSpace(string(raw)), 10, 32)
		// Linux WDIOF_CARDRESET=0x20. Zero, all-ones, absent and malformed
		// status cannot distinguish power-on, software reset or OTA restart.
		if err == nil && status != 0xffffffff && status&0x20 != 0 {
			info.Reason = BootReasonWatchdog
			break
		}
	}
	return info, nil
}
