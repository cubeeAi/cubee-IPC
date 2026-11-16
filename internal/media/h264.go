package media

import (
	"bytes"
	"encoding/hex"
	"errors"
)

// InspectH264 validates the Annex B access-unit boundary supplied by the media
// producer. It requires VCL data; every IDR must carry SPS/PPS for recovery.
func InspectH264(data []byte) (key bool, profile string, err error) {
	if len(data) == 0 || len(data) > 512*1024 {
		return false, "", errors.New("invalid H264 access unit size")
	}
	prefix := func(at int) int {
		if at+4 <= len(data) && bytes.Equal(data[at:at+4], []byte{0, 0, 0, 1}) {
			return 4
		}
		if at+3 <= len(data) && bytes.Equal(data[at:at+3], []byte{0, 0, 1}) {
			return 3
		}
		return 0
	}
	if prefix(0) == 0 {
		return false, "", errors.New("H264 access unit is not Annex B")
	}
	var sps, pps, vcl bool
	for pos := 0; pos < len(data); {
		n := prefix(pos)
		if n == 0 || pos+n >= len(data) {
			return false, "", errors.New("invalid Annex B NAL boundary")
		}
		start := pos + n
		end := start + 1
		for end < len(data) && prefix(end) == 0 {
			end++
		}
		nal := data[start:end]
		kind := nal[0] & 31
		if nal[0]&128 != 0 || kind == 0 || kind >= 24 {
			return false, "", errors.New("invalid H264 NAL type")
		}
		switch kind {
		case 1:
			vcl = true
		case 5:
			key = true
			vcl = true
		case 7:
			if len(nal) < 4 || len(nal) > 4096 {
				return false, "", errors.New("invalid SPS size")
			}
			sps = true
			profile = hex.EncodeToString(nal[1:4])
		case 8:
			if len(nal) < 2 || len(nal) > 4096 {
				return false, "", errors.New("invalid PPS size")
			}
			pps = true
		}
		pos = end
	}
	if !vcl || key && (!sps || !pps) {
		return false, "", errors.New("H264 access unit lacks VCL or recovery parameters")
	}
	return key, profile, nil
}
