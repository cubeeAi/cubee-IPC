package media

import (
	"bytes"
	"testing"
)

func TestAnnexBRecoveryParameters(t *testing.T) {
	sps := []byte{0, 0, 0, 1, 0x67, 0x42, 0xe0, 0x1f, 0x80}
	pps := []byte{0, 0, 1, 0x68, 0x80}
	idr := []byte{0, 0, 0, 1, 0x65, 0x80}
	key, profile, err := InspectH264(bytes.Join([][]byte{sps, pps, idr}, nil))
	if err != nil || !key || profile != "42e01f" {
		t.Fatalf("invalid recovery parsing: %v %v %v", key, profile, err)
	}
	for _, data := range [][]byte{idr, sps, {0, 0, 0, 1}, {1, 2, 3}, append([]byte{0, 0, 1}, 0xff, 0x80)} {
		if _, _, err := InspectH264(data); err == nil {
			t.Fatal("accepted malformed/partial access unit")
		}
	}
	key, _, err = InspectH264([]byte{0, 0, 1, 0x41, 0x80})
	if err != nil || key {
		t.Fatal("P-frame parsing failed")
	}
}
