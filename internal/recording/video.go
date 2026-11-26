// 录像和回放共享对 avcC/hvcC 中视频恢复参数的解释。
// 视频采集、文件和 RTP 三者采用不同封装，转换保持压缩内容不变。
// 本文件处理文件轨道的编码事实，发布和会话授权由各自调用层负责。
package recording

import (
	"bytes"
	"errors"

	"github.com/bluenviron/mediacommon/v2/pkg/codecs/h264"
	"github.com/bluenviron/mediacommon/v2/pkg/codecs/h265"
	"github.com/bluenviron/mediacommon/v2/pkg/formats/mp4/codecs"
	"github.com/cubeeAi/cubee-IPC/internal/media"
)

// videoParameters 按编码保存容器初始化需要的恢复参数。
// 从 AU 提取时暂借输入，提交到 Engine 后由 Engine 保存独立副本。
// 回放只使用当前文件的初始化段参数。
type videoParameters struct {
	kind          byte   // 复用生产视频帧类型，写回时仍能经过同一媒体校验。
	vps, sps, pps []byte // 独立解码所需参数，H.264 不携带 VPS。
}

// splitVideoSample 将参数集留给初始化段，样本保留原顺序的切片和 SEI。
// 两种编码使用相同的四字节 NAL 长度前缀，复用现有 AVCC 封装器。
// 调用前必须核对 AU 的编码、NAL 边界与恢复标志。
func splitVideoSample(kind byte, nalus h264.AnnexB) (videoParameters, h264.AVCC) {
	// 样本索引标记由真实 IDR 决定，过滤只处理容器里的初始化配置和 AUD。
	p := videoParameters{kind: kind}
	sample := make(h264.AVCC, 0, len(nalus))
	for _, nalu := range nalus {
		// HEVC 类型字段与 AVC 位宽不同，不能按共同的低位掩码提取。
		if kind == media.H265 {
			switch (nalu[0] >> 1) & 63 {
			case 32:
				p.vps = nalu
			case 33:
				p.sps = nalu
			case 34:
				p.pps = nalu
			case 35:
				// AUD 是 Annex B 访问单元边界提示。写入后由容器样本保留边界。
			default:
				sample = append(sample, nalu)
			}
			continue
		}
		switch nalu[0] & 31 {
		case 7:
			p.sps = nalu
		case 8:
			p.pps = nalu
		case 9:
			// AUD 不进入长度前缀样本。
		default:
			sample = append(sample, nalu)
		}
	}
	return p, sample
}

// equal 核对本次 IDR 与当前初始化段的恢复配置。
// 相同参数集的 GOP 继续写入现有轨道，尺寸或配置变化由 Engine 收口文件。
func (p videoParameters) equal(other videoParameters) bool {
	return p.kind == other.kind && bytes.Equal(p.vps, other.vps) &&
		bytes.Equal(p.sps, other.sps) && bytes.Equal(p.pps, other.pps)
}

// mp4Codec 按实际参数集创建对应的 avcC 或 hvcC 轨道配置。
// 参数集由当前写者在调用期间持有。调用方在缓存配置前负责复制。
func (p videoParameters) mp4Codec() codecs.Codec {
	if p.kind == media.H265 {
		return &codecs.H265{VPS: p.vps, SPS: p.sps, PPS: p.pps}
	}
	return &codecs.H264{SPS: p.sps, PPS: p.pps}
}

// storedVideo 从已解封装的初始化段取得编码和参数集，不信任外部索引指定编码。
// 返回值引用当前初始化中的参数集，Reader 在打开另一个物理段时替换。
// 未实现的容器类型用零 kind 表示，调用方区分不支持与索引损坏。
func storedVideo(c codecs.Codec) videoParameters {
	switch v := c.(type) {
	case *codecs.H264:
		return videoParameters{kind: media.H264, sps: v.SPS, pps: v.PPS}
	case *codecs.H265:
		return videoParameters{kind: media.H265, vps: v.VPS, sps: v.SPS, pps: v.PPS}
	default:
		return videoParameters{}
	}
}

// dimensions 读取文件 SPS 的真实尺寸，并拒绝超过设备读取预算的参数。
// 包含 SPS 裁剪后的尺寸，不能直接从编码 CTU 或宏块大小猜测轨道像素。
// 返回值仅用于当前文件，一旦跨物理段就重新读取初始化。
func (p videoParameters) dimensions() (uint16, uint16, error) {
	// 轨道恢复会把参数集放回首样本，每种参数集不得超出媒体协议预算。
	if len(p.sps) > 4096 || len(p.pps) < 2 || len(p.pps) > 4096 {
		return 0, 0, errors.New("invalid stored video parameter size")
	}
	var width, height int
	switch p.kind {
	case media.H264:
		var sps h264.SPS
		if err := sps.Unmarshal(p.sps); err != nil {
			return 0, 0, err
		}
		width, height = sps.Width(), sps.Height()
	case media.H265:
		// hvcC 需要三个恢复参数，HEVC 的 NAL 负载起点位于两字节头之后。
		var sps h265.SPS
		if len(p.vps) < 3 || len(p.vps) > 4096 || len(p.pps) < 3 {
			return 0, 0, errors.New("invalid stored HEVC parameter size")
		}
		if err := sps.Unmarshal(p.sps); err != nil {
			return 0, 0, err
		}
		width, height = sps.Width(), sps.Height()
	}
	// 先约束原始整数，再缩窄到 CIPC 尺寸字段。
	if width < 1 || width > 4096 || height < 1 || height > 4096 {
		return 0, 0, errors.New("unsupported stored video size")
	}
	return uint16(width), uint16(height), nil
}

// recoveryNALs 恢复完整 Annex B IDR 时按解码依赖顺序补齐参数集。
// 每次使用新列表，追加样本的切片不会污染缓存的参数集。
func (p videoParameters) recoveryNALs() h264.AnnexB {
	if p.kind == media.H265 {
		return h264.AnnexB{p.vps, p.sps, p.pps}
	}
	return h264.AnnexB{p.sps, p.pps}
}

// effectiveVideoCodec 仅用于读取已有索引和发件箱。保持缺省字段原样以重建冻结包。
// 老版设备只写 H.264，升级后不能因填充默认值而改变相同 messageId 的正文。
func effectiveVideoCodec(codec media.VideoCodec) media.VideoCodec {
	if codec == "" {
		return media.CodecH264
	}
	return codec
}
