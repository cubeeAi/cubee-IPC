package media

import (
	"bytes"
	"encoding/hex"
	"errors"
)

// InspectH264 validates the Annex B access-unit boundary supplied by the media
// producer. It requires VCL data; every IDR must carry SPS/PPS for recovery.
// InspectH264 检查生产者提交的完整 Annex B access unit。
// 要求至少包含 VCL，关键帧还必须同时携带 SPS 和 PPS。
// 返回的 profile-level-id 来自 SPS 的三个实际字节。
// 本函数只检查封装与恢复参数，不是 H.264 解码器。
func InspectH264(data []byte) (key bool, profile string, err error) {
	// 视频检查采用比通用协议更小的 512 KiB 预算。
	if len(data) == 0 || len(data) > 512*1024 {
		return false, "", errors.New("invalid H264 access unit size")
	}
	// 每次调用只统计本 access unit 的恢复参数。
	// 不借用旧帧中的 SPS/PPS，把独立恢复能力作为关键帧边界。
	var sps, pps, vcl bool
	// 每轮只在已验证的 NAL 边界推进。
	for pos := 0; pos < len(data); {
		nal, next := nextAnnexBNAL(data, pos)
		if len(nal) == 0 {
			return false, "", errors.New("invalid Annex B NAL boundary")
		}
		// 拒绝聚合和分片 RTP 类型，输入应为 Annex B。
		// 类型仅取低五位，不把参考级别混入类型。
		kind := nal[0] & 31
		if nal[0]&128 != 0 || kind == 0 || kind >= 24 {
			return false, "", errors.New("invalid H264 NAL type")
		}
		// 普通切片与 IDR 都计为 VCL；只有 IDR 标记关键帧。
		// SPS/PPS 各自受 4 KiB 上限约束，防止异常参数块。
		switch kind {
		case 1:
			vcl = true
		// IDR 同时满足 VCL 和关键帧标记。
		case 5:
			key = true
			vcl = true
		// SPS 需包含 profile、约束与 level 三字节。
		case 7:
			if len(nal) < 4 || len(nal) > 4096 {
				return false, "", errors.New("invalid SPS size")
			}
			sps = true
			profile = hex.EncodeToString(nal[1:4])
		// PPS 也必须有有效数据，不能只有 NAL 头。
		case 8:
			if len(nal) < 2 || len(nal) > 4096 {
				return false, "", errors.New("invalid PPS size")
			}
			pps = true
		}
		// 完整消费当前 NAL 后再推进，不能按读取块分帧。
		pos = next
	}
	// 单独的参数集不构成可发布的视频帧。
	// 缺少本帧 SPS/PPS 的 IDR 不满足丢帧后恢复要求。
	if !vcl || key && (!sps || !pps) {
		return false, "", errors.New("H264 access unit lacks VCL or recovery parameters")
	}
	// profile 可在无 SPS 的增量帧中为空。
	// 调用者应从首个可恢复关键帧获取它。
	return key, profile, nil
}

// nextAnnexBNAL 从当前起始码取得借用的 NAL 和下一边界。
// 每次只搜索三字节后缀，检查前导零以兼容四字节起始码。
func nextAnnexBNAL(data []byte, pos int) ([]byte, int) {
	prefix := 0
	switch {
	case pos+4 <= len(data) && bytes.Equal(data[pos:pos+4], []byte{0, 0, 0, 1}):
		prefix = 4
	case pos+3 <= len(data) && bytes.Equal(data[pos:pos+3], []byte{0, 0, 1}):
		prefix = 3
	}
	if prefix == 0 || pos+prefix >= len(data) {
		return nil, len(data)
	}
	start := pos + prefix
	end := len(data)
	if next := bytes.Index(data[start+1:], []byte{0, 0, 1}); next >= 0 {
		end = start + 1 + next
		if next > 0 && data[end-1] == 0 {
			end--
		}
	}
	return data[start:end], end
}
