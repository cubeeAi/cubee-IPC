// RTP 测试只构造编码包身份，不把包到达当成真实扬声器播放成功。
package rtc

import (
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"testing"
	"time"
)

// TestOpusJitterReorderWrapAndDeadline 覆盖十六位序号回绕、重复及丢包期限。
// 六十毫秒前保持等待，超时后跳过缺失包，迟到的旧包不能重播。
// TestOpusJitterReorderWrapAndDeadline 从回绕前两包开始。
// 零序号在此是合法未来包。
// 先到的未来包要等待缺失前驱。
// 补齐后必须按正确序号交付。
// 重复包不能再次进入播放。
// 五十九毫秒不能提前跳空洞。
// 六十毫秒达到等待上限。
// 迟到旧包也不能重新播放。
// 大跳跃要丢弃旧窗口积压。
// 断言只针对包顺序，不宣称真实声学延时。
func TestOpusJitterReorderWrapAndDeadline(t *testing.T) {
	now := time.Now()
	var j opusJitter
	push := func(seq uint16) { j.push(opusPacket{sequence: seq, arrived: now, payload: []byte{0xf8, 0xff, 0xfe}}) }
	push(65534)
	p, ok := j.pop(now)
	if !ok || p.sequence != 65534 {
		t.Fatal(p, ok)
	}
	push(0)
	push(65535)
	for _, want := range []uint16{65535, 0} {
		p, ok := j.pop(now)
		if !ok || p.sequence != want {
			t.Fatal(p, ok)
		}
	}
	push(0)
	if _, ok := j.pop(now); ok {
		t.Fatal("duplicate replayed")
	}
	push(2)
	if _, ok := j.pop(now.Add(59 * time.Millisecond)); ok {
		t.Fatal("gap skipped early")
	}
	p, ok = j.pop(now.Add(60 * time.Millisecond))
	if !ok || p.sequence != 2 {
		t.Fatal(p, ok)
	}
	push(1)
	if _, ok := j.pop(now.Add(time.Second)); ok {
		t.Fatal("late packet replayed")
	}
	push(100)
	p, ok = j.pop(now)
	if !ok || p.sequence != 100 {
		t.Fatal("new window not bounded")
	}
}

// TestOpusTOCDurations 检查 RTP 时钟与实际包时长分别处理。
// 这些头只用于时长解析，完整编码合法性由 C 标准 libopus 回归覆盖。
// TestOpusTOCDurations 覆盖三类标准 TOC 模式。
// 短帧从二点五毫秒开始。
// 最长聚合包达到一百二十毫秒。
// 缺帧数字节不是有效模式三包。
// 零帧不能被当成 DTX。
// 超过标准时长必须拒绝。
// 这些包头不用于证明完整编码合法。
// 完整码流由另一 C 回归真正生成。
// 返回时长使用微秒单位。
// SDP 的声道数不参与本解析。
// 输入为空要明确失败。
// 解析不会触发网络或硬件。
// 测试不使用真实媒体素材。
func TestOpusTOCDurations(t *testing.T) {
	cases := []struct {
		packet []byte
		want   uint32
	}{{[]byte{128}, 2500}, {[]byte{136}, 5000}, {[]byte{144}, 10000}, {[]byte{152}, 20000}, {[]byte{16}, 40000}, {[]byte{24}, 60000}, {[]byte{27, 2}, 120000}}
	for _, c := range cases {
		got, err := media.OpusDuration(c.packet)
		if err != nil || got != c.want {
			t.Fatal(c, got, err)
		}
	}
	for _, packet := range [][]byte{nil, {3}, {3, 0}, {27, 3}} {
		if _, err := media.OpusDuration(packet); err == nil {
			t.Fatal("invalid duration accepted", packet)
		}
	}
}
