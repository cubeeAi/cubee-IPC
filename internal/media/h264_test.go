// 本文件使用本机测试输入验证协议与生命周期边界。
// 测试替身不代表真实硬件或平台已经通过验收。
package media

import (
	"bytes"
	"testing"
)

// TestAnnexBRecoveryParameters 验证混合起始码与恢复参数。
// SPS、PPS、IDR 拼为完整关键帧。
// profile 必须来自实际 SPS。
// 裸 IDR、单参数集和坏头必须拒绝。
// 普通 P 帧可解析，但不能标成关键帧。
func TestAnnexBRecoveryParameters(t *testing.T) {
	sps := []byte{0, 0, 0, 1, 0x67, 0x42, 0xe0, 0x1f, 0x80}
	pps := []byte{0, 0, 1, 0x68, 0x80}
	idr := []byte{0, 0, 0, 1, 0x65, 0x80}
	key, profile, err := InspectH264(bytes.Join([][]byte{sps, pps, idr}, nil))
	if err != nil || !key || profile != "42e01f" {
		t.Fatalf("invalid recovery parsing: %v %v %v", key, profile, err)
	}
	// 这些输入各自缺少完整性或恢复条件。
	// 解析失败必须发生在发布之前。
	for _, data := range [][]byte{idr, sps, {0, 0, 0, 1}, {1, 2, 3}, append([]byte{0, 0, 1}, 0xff, 0x80)} {
		if _, _, err := InspectH264(data); err == nil {
			t.Fatal("accepted malformed/partial access unit")
		}
	}
	// 增量帧本身合法。
	// 不能因没有本帧 SPS/PPS 就把所有 P 帧拒绝。
	key, _, err = InspectH264([]byte{0, 0, 1, 0x41, 0x80})
	if err != nil || key {
		t.Fatal("P-frame parsing failed")
	}
}
