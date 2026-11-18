// Opus 时长从标准 TOC 推导，RTP 时钟仍为固定 48 kHz。
// 真正解码器另外校验完整包结构，不把头部时长推导当解码成功。
package media

import "errors"

// OpusDuration 接受 2.5 至 120 毫秒标准包，拒绝空包和超长时长。
// 模式三的帧数量需要第二字节；厂商私有封装不能作为合法输入。
// OpusDuration 不访问网络或硬件。
// 它只解析标准包的时长字段。
// CELT 支持二点五毫秒起的帧长。
// 混合模式与 SILK 使用不同帧长表。
// 聚合数量由包模式决定。
// 模式三必须有第二字节帧数。
// 零个帧不能作为静默包。
// 标准上限是一百二十毫秒。
// DTX 仍是有效标准包。
// 完整包结构另由真实解码器校验。
// 调用者不能据此宣布解码成功。
// 返回单位是微秒。
// RTP 采样时钟固定四十八千赫。
// 两种时间单位不能直接互换。
func OpusDuration(packet []byte) (uint32, error) {
	if len(packet) == 0 || len(packet) > 65536 {
		return 0, errors.New("Opus packet length invalid")
	}
	toc := packet[0]
	config := toc >> 3
	var duration uint32
	switch {
	case config >= 16:
		duration = 2500 << uint(config&3)
	case config >= 12:
		duration = 10000 << uint(config&1)
	default:
		duration = 10000 << uint(config&3)
		if config&3 == 3 {
			duration = 60000
		}
	}
	frames := uint32(1)
	switch toc & 3 {
	case 1, 2:
		frames = 2
	case 3:
		if len(packet) < 2 {
			return 0, errors.New("Opus frame count missing")
		}
		frames = uint32(packet[1] & 63)
	}
	duration *= frames
	if frames == 0 || duration > 120000 {
		return 0, errors.New("Opus packet duration invalid")
	}
	return duration, nil
}
