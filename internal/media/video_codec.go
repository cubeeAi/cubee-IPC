// 视频端点在同一 CIPC 帧头下传输两种 Annex B 编码。
// 这里处理完整访问单元的轻量校验，SPS 尺寸等容器信息按需在录像层解析。
// 只扫描输入切片，避免在每个实时订阅者上复制压缩字节。
// 编码名用于业务状态，kind 用于本机通道，帧内容决定是否能恢复参考链。
package media

import "errors"

// VideoCodec 是录像索引与直播回执中的编码名称。
type VideoCodec string

const (
	CodecH264 VideoCodec = "h264" // AVC Baseline 直播或历史录像。
	CodecH265 VideoCodec = "h265" // HEVC Main 硬编与录像。
)

// VideoCodecForKind 仅用于视频链路。独立音频端点的 kind=5 表示音频控制。
// 未映射的值返回空字符串，供读取边界在检查载荷前拒绝未知视频种类。
func VideoCodecForKind(kind byte) VideoCodec {
	switch kind {
	case H264:
		return CodecH264
	case H265:
		return CodecH265
	default:
		return ""
	}
}

// InspectVideo 验证完整 Annex B AU 和帧头的恢复标志。
// profile 仅随 H.264 的 SPS 返回，供 RTP 协商使用。
// 结果只表示完整封装与参考链入口已通过检查，消费方仍须核对尺寸和时钟。
// 输入 f.Payload 在同步检查期间借用，返回后不保存引用。
func InspectVideo(f Frame) (key bool, profile string, err error) {
	// 两种视频编码使用各自的 NAL 头。线标记只在内容通过校验后核对。
	switch f.Kind {
	case H264:
		key, profile, err = InspectH264(f.Payload)
	case H265:
		key, err = inspectH265(f.Payload)
	default:
		return false, "", errors.New("unknown video frame kind")
	}
	if err == nil && (f.Flags & ^FlagKeyframe != 0 || key != (f.Flags == FlagKeyframe)) {
		err = errors.New("video keyframe flag mismatch")
	}
	return key, profile, err
}

// inspectH265 检查单层 HEVC 的 NAL 边界。只有携带全部参数集的 IDR 是恢复点。
// 当前板级编码产生普通 P 帧 GOP，不用 CRA 或 RTP 聚合、分片表示本地 AU。
// 允许前置 AUD、SEI 及多切片图像，首个 VCL 决定整张图像的随机访问属性。
// 参数集限定在同一个恢复点，允许直播溢出、回放拖动后从该帧独立恢复。
func inspectH265(data []byte) (bool, error) {
	// 参数集和全部切片共用单帧预算，验证期间不复制负载。
	if len(data) == 0 || len(data) > 512*1024 {
		return false, errors.New("invalid H265 access unit size")
	}
	// 参数集仅属当前 AU。允许多切片，但只能有一个起始切片。
	var vps, sps, pps, vcl, idr bool
	for pos := 0; pos < len(data); {
		nal, next := nextAnnexBNAL(data, pos)
		// HEVC 使用两字节头。层号必须为零，temporal_id_plus1 必须非零。
		if len(nal) < 2 || nal[0]&0x81 != 0 || nal[1]&0xf8 != 0 || nal[1]&7 == 0 {
			return false, errors.New("invalid H265 NAL header")
		}
		kind := (nal[0] >> 1) & 63
		switch {
		case kind <= 9 || kind == 19 || kind == 20:
			// VCL 负载首位是 first_slice_segment_in_pic_flag。
			// 首切片必须存在且唯一。其余切片使用同一编码图像的 IDR 类型。
			// vcl 为真表示已经见到首切片，此时新的首切片属于下一张图像。
			isIDR := kind == 19 || kind == 20
			if len(nal) < 3 || (nal[2]&0x80 != 0) == vcl || vcl && isIDR != idr {
				return false, errors.New("invalid H265 picture boundary")
			}
			vcl, idr = true, isIDR
		case kind >= 32 && kind <= 34:
			// 参数集尺寸与 H.264 使用同一预算，且每个恢复 AU 必须自带三类。
			if len(nal) < 3 || len(nal) > 4096 {
				return false, errors.New("invalid H265 parameter set size")
			}
			vps = vps || kind == 32
			sps = sps || kind == 33
			pps = pps || kind == 34
		case kind >= 35 && kind <= 40:
			// AUD、结束标记、填充及 SEI 不改变参考链。
			// EOS/EOB 可以只有 NAL 头，视频帧是否完整仍由本 AU 的 VCL 决定。
		default:
			return false, errors.New("unsupported H265 NAL type")
		}
		pos = next
	}
	// 允许不含参数集的普通帧；所有实际 IDR 都可用于断流恢复。
	if !vcl || idr && (!vps || !sps || !pps) {
		return false, errors.New("H265 access unit lacks VCL or recovery parameters")
	}
	return idr, nil
}
