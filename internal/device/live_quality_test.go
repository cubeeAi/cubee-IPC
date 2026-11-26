// 验证设备端 WebRTC 画质控制的信封、发送权限和请求重投。
// 测试传输仅捕获定向 ACK。板端编码、LiveKit 与手机解码需要另行验证。
package device

import (
	"bytes"
	"context"
	"encoding/json"
	"testing"
	"time"

	"github.com/cubeeAi/cubee-IPC/internal/audio"
	"github.com/cubeeAi/cubee-IPC/internal/media"
	"github.com/cubeeAi/cubee-IPC/internal/rtc"
)

// qualityTestTransport 只实现控制所需的方法，确保拒绝的请求不会触发视频操作。
// 只实现当前代码需要的身份检查和发送路径。
// 若失败请求或同档重投误调用 ReplaceVideo，测试会立即发现。
// 包从同步工作者发出，可以保存完整字节用于逐条检查。
type qualityTestTransport struct {
	rtc.Client
	// SDK 模拟身份独立于正文，测试必须同时校验这两类输入。
	viewer  string
	packets [][]byte
}

// LiveViewerPresent 模拟正在当前房间的唯一合法发送者。
func (t *qualityTestTransport) LiveViewerPresent(id string) bool { return id == t.viewer }

// SendLiveData 捕获设备的实际 ACK 字节，便于检查是否原样重放。
func (t *qualityTestTransport) SendLiveData(_ context.Context, _ string, body []byte) error {
	t.packets = append(t.packets, body)
	return nil
}

// TestLiveQualityControlReplayAndAuthorization 覆盖切档前的授权、过期与幂等检查。
func TestLiveQualityControlReplayAndAuthorization(t *testing.T) {
	// 只有当前房间的实际 viewer 身份可请求切档。
	// 直接建控制器是为了验证它的独立授权和信封边界。
	transport := &qualityTestTransport{viewer: "viewer:1:fixture"}
	// 预置一条已完成的标准档轨道，迟到切档不应修改它的 SID。
	// 用只有主路的配置验证标准档可用、高档被显式拒绝。
	control := liveQualityControl{
		state: liveQualityState{Quality: media.QualityStandard, Width: 1280, Height: 720, FPS: 30,
			VideoTrackSID: "TR_current", VideoCodec: media.CodecH265, Generation: 1},
		viewers: make(map[string]uint64),
		replies: make(map[[2]string]liveQualityReply),
	}
	// 复用 SDK 之外的生产信封解码，构造有限有效期并为重放保留原始字节。
	// 请求完整重用既有 IPC 信封格式，防止测试只依赖内部函数的字段校验。
	// 同一时间基准用于正常请求和故意过期的输入。
	// 每个用例用确定的 reqId 和序号，便于验证 ACK 中的关联值。
	request := func(id, kind, session string, seq uint64, payload string, now time.Time) []byte {
		t.Helper()
		// 设备和会话分别注入，测试可以独立构造看似授权但目标不符的请求。
		wire := audio.ControlEnvelope{Schema: 1, Topic: audio.Topic, Type: kind, ID: id, Session: session, Device: "dev",
			Source: "viewer", Target: "device", Payload: json.RawMessage(payload)}
		// 用标准 JSON 数字生成与 SDK 一致的序号，不用字符串模拟。
		// 若协议从安全数值改错成字符串，先在实际解析一道失败。
		wire.Seq, _ = json.Marshal(seq)
		sec := float64(now.UnixNano()) / 1e9
		// 小数 Unix 秒与正式五秒窗口均用真实格式。
		wire.TS, _ = json.Marshal(sec)
		wire.Expires, _ = json.Marshal(sec + 5)
		// 所有输入都经过实际 JSON 解析，不调用私有状态更新方法绕过信任边界。
		body, err := json.Marshal(wire)
		if err != nil {
			t.Fatal(err)
		}
		return body
	}
	video := &liveVideo{}
	// 多个用例共享同一观看状态，使缓存命中可能和高水位发生冲突。
	// 测试显式传入模拟 SDK 采到的 sender。
	receive := func(sender string, body []byte) {
		t.Helper()
		if err := control.receive(context.Background(), liveQualityPacket{sender, body}, "dev", "fixture", video, transport); err != nil {
			t.Fatal(err)
		}
	}
	// 回执字节不同于内部请求结构，本断言只读取客户端能观察到的字段。
	assertACK := func(code, ackOf string) {
		t.Helper()
		// 只核对线字段，不依赖实现内部的缓存或计数布局。
		var ack struct {
			Type, Topic, AckOf, Source, Target string
			Payload                            struct {
				OK    bool
				Code  string
				State liveQualityState
			}
		}
		// 同档切换及切换失败保留当前 SID，回执只描述实际生效的档位。
		body := transport.packets[len(transport.packets)-1]
		if bytes.Contains(body, []byte(`"availableQualities"`)) {
			t.Fatal("quality ACK includes a retired capability list")
		}
		if err := json.Unmarshal(body, &ack); err != nil {
			t.Fatal(err)
		}
		if ack.Type != "ack" || ack.Topic != audio.Topic || ack.AckOf != ackOf ||
			ack.Source != "device" || ack.Target != "viewer" || ack.Payload.Code != code ||
			ack.Payload.OK != (code == "COMPLETED") || ack.Payload.State.VideoTrackSID != "TR_current" ||
			ack.Payload.State.VideoCodec != media.CodecH265 {
			t.Fatalf("unexpected ACK: %+v", ack)
		}
	}
	// 以同一瞬间构建整个测试序列，正常输入一定在五秒内。
	now := time.Now()
	// 退役的查询不会发送画质回执，也不会改变下一次切档的序号水位。
	receive(transport.viewer, request("retired", "live.quality.get", "fixture", 1, "{}", now))
	if len(transport.packets) != 0 {
		t.Fatal("retired quality query received a quality ACK")
	}
	// 用选择已生效的档位验证幂等，不需要硬件重新发布轨道。
	first := request("first", "live.quality.set", "fixture", 1, `{"quality":"standard"}`, now)
	// 不同真实参与者不能使用同一份合规 JSON 取得状态。
	receive("agent:1", first)
	// 错误发送者的报文不会回给真正的 viewer 或泄露会话事实。
	if len(transport.packets) != 0 {
		t.Fatal("untrusted sender received an ACK")
	}
	// 合法参与者的错误会话返回失败，但不前移其序号水位。
	receive(transport.viewer, request("wrong", "live.quality.set", "other", 1, `{"quality":"standard"}`, now))
	assertACK("SESSION_MISMATCH", "wrong")
	// 过期请求也不消费序号，因此后一个新 seq=1 仍应接受。
	receive(transport.viewer, request("late", "live.quality.set", "fixture", 1, `{"quality":"standard"}`, now.Add(-time.Minute)))
	assertACK("EXPIRED", "late")
	receive(transport.viewer, first)
	assertACK("COMPLETED", "first")
	// 字节比较还能确认设备自己的时间戳和序号在重放时没有被改写。
	// 只保存最早成功请求的结果，用来测试多个请求后仍能回放。
	original := transport.packets[len(transport.packets)-1]
	// 已知请求到达后明确回复不支持目标档，不会尝试打开 C 媒体服务。
	receive(transport.viewer, request("second", "live.quality.set", "fixture", 2, `{"quality":"uhd"}`, now))
	assertACK("UNSUPPORTED_QUALITY", "second")
	receive(transport.viewer, first)
	// 证明缓存覆盖最近多条请求，不能仅保存每用户最后一条结果。
	if !bytes.Equal(original, transport.packets[len(transport.packets)-1]) {
		t.Fatal("completed request did not replay its original ACK")
	}
	// 重投沿用原档位，同 ID 的不同切档意图明确报冲突。
	receive(transport.viewer, request("first", "live.quality.set", "fixture", 1, `{"quality":"economy"}`, now))
	assertACK("BAD_PAYLOAD", "first")
	// 换一个请求 ID 不能绕过当前观看者已经推进的序号门禁。
	// 最终状态仍关联旧轨，证明迟到操作没有执行。
	receive(transport.viewer, request("stale", "live.quality.set", "fixture", 1, `{"quality":"standard"}`, now))
	assertACK("STALE_SEQ", "stale")
}
