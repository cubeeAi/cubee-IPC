// 使用真实本地字节流验证 Go 音频 IPC，服务端替身不代表驱动通过。
package media

import (
	"context"
	"encoding/binary"
	"net"
	"path/filepath"
	"testing"
	"time"
)

// TestAudioWireGate 确认能力、首帧、播放事实与代际过滤经过真实编解码边界。
// 服务器始终按生产帧格式回复，不能直接调用客户端内部回调制造成功。
// TestAudioWireGate 使用真正 Unix stream socket。
// 长度与分帧走生产 ReadFrame/WriteFrame。
// 能力必须来自线上的状态回复。
// 没有直接调用客户端内部就绪方法。
// 测试只验证协议边界，不模拟声学结果。
// 所有媒体字节都是固定虚构包。
// 服务端按客户端真实请求顺序回复。
// 退出时等待连接工作结束。
// 超时会失败而非默认为通过。
func TestAudioWireGate(t *testing.T) {
	path := filepath.Join(t.TempDir(), "a.sock")
	listener, err := net.Listen("unix", path)
	if err != nil {
		t.Fatal(err)
	}
	defer listener.Close()
	finished := make(chan struct{})
	down := make(chan Frame, 4)
	requests := make(chan Frame, 8)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	// 服务端生命周期由测试上下文控制。
	// 监听者先创建再启动客户端。
	// 接入失败会关闭完成信号。
	// 每次读的是完整生产帧。
	// 下行观察与控制回复分别记录。
	// 没有无限缓存测试输入。
	go func() {
		defer close(finished)
		conn, err := listener.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		// 父取消关闭流使 ReadFull 退出；该任务寿命受服务器退出同步。
		exit := make(chan struct{})
		defer close(exit)
		go func() {
			select {
			case <-ctx.Done():
				_ = conn.Close()
			case <-exit:
			}
		}()
		// 此处只处理同一个客户端连接。
		// 意外 EOF 结束服务端任务。
		// 未知类型不继续猜测帧边界。
		// 固定体长必须与控制合同吻合。
		// 回复沿用原请求编号与代际。
		// 发现能力不产生硬件动作。
		for {
			frame, err := ReadFrame(conn, 65540)
			if err != nil {
				return
			}
			if frame.Kind == AudioDown {
				down <- frame
				continue
			}
			if frame.Kind != AudioControl || len(frame.Payload) != 12 {
				return
			}
			select {
			case requests <- frame:
			default:
			}
			p := make([]byte, 16)
			copy(p[:10], frame.Payload[:10])
			p[10] = 7
			if WriteFrame(conn, Frame{Kind: AudioStatus, Payload: p}) != nil {
				return
			}
			// 上行注入故意包含一个旧代际包。
			// 旧包的 Opus 字节本身是正常形态。
			// 因此被丢弃应由代际保护导致。
			// 紧随的当前包必须可以交付。
			// 不能通过关闭整个连接让两包都消失。
			// 首帧时间字段使用明确非零测试值。
			if frame.Payload[8] == 1 && frame.Payload[9] == 1 {
				// 同时注入旧代际和当前代际，只有后者能交付上行消费者。
				generation := binary.LittleEndian.Uint32(frame.Payload[4:])
				for _, g := range []uint32{generation - 1, generation} {
					payload := make([]byte, 7)
					binary.LittleEndian.PutUint32(payload, g)
					copy(payload[4:], []byte{0xf8, 0xff, 0xfe})
					if WriteFrame(conn, Frame{Kind: AudioUp, Payload: payload, DurationUS: 20000, TimestampUS: 123456}) != nil {
						return
					}
				}
			}
			// 播放事件使用零请求编号。
			// 它与普通命令 ACK 分离。
			// 事件类型必须经过客户端校验。
			// 代际仍来自实际控制请求。
			// 本事件只模拟 AO 写入事实的协议字段。
			if frame.Payload[8] == 2 && frame.Payload[9] == 1 {
				event := append([]byte(nil), p...)
				binary.LittleEndian.PutUint32(event, 0)
				event[11] = 1
				if WriteFrame(conn, Frame{Kind: AudioStatus, Payload: event}) != nil {
					return
				}
			}
		}
	}()
	// 客户端从真实端点发现能力。
	// 能力查询本身也经过控制关联表。
	// 初始化失败不能继续执行后续断言。
	// 清理确保 reader 被连接关闭唤醒。
	// 不会留下测试后台影响其他用例。
	a, err := DialAudio(ctx, path)
	if err != nil {
		t.Fatal(err)
	}
	defer func() {
		a.Close()
		cancel()
		select {
		case <-finished:
		case <-time.After(time.Second):
			t.Error("server leaked")
		}
	}()
	if c := a.Capabilities(); !c.Listen || !c.Talk || !c.FullDuplex {
		t.Fatal(c)
	}
	// 所有操作共享一个有限测试截止时间。
	// 不能每次等待都重新延长整个用例。
	// 取消会关闭本地连接而非访问板卡。
	operation, stop := context.WithTimeout(ctx, time.Second)
	defer stop()
	// mic 门禁先推进到目标代际。
	// 随后发送明确启用目标。
	// 只允许这一代际交付上行。
	// 等待受同一操作期限限制。
	// 断言帧中已剥除本地代际标签。
	a.Invalidate("mic", 4)
	if err := a.Set(operation, "mic", true, 4); err != nil {
		t.Fatal(err)
	}
	select {
	case frame := <-a.Frames():
		if frame.Generation != 4 || len(frame.Payload) != 3 {
			t.Fatal(frame)
		}
	case <-operation.Done():
		t.Fatal("missing current frame")
	}
	select {
	case <-a.Frames():
		t.Fatal("stale frame leaked")
	default:
	}
	// talk 与 mic 的代际独立。
	// 开启播放不修改采集资格。
	// 首写事实需从事件通道取得。
	// 不能用 Set 返回成功代替 playing。
	// 事件关联必须保持当前代际。
	a.Invalidate("talk", 3)
	if err := a.Set(operation, "talk", true, 3); err != nil {
		t.Fatal(err)
	}
	select {
	case event := <-a.Events():
		if !event.Playing || event.Generation != 3 {
			t.Fatal(event)
		}
	case <-operation.Done():
		t.Fatal("missing playback fact")
	}
	// 下行使用一个完整标准 Opus 包形态。
	// 时长与 TOC 必须一致。
	// 服务端观察到的载荷应包含本地标签。
	// 标签后的标准包长度不能变化。
	// RTC 层不能把本地标签送给远端。
	frame := AudioFrame{Frame: Frame{Payload: []byte{0xf8, 0xff, 0xfe}, DurationUS: 20000}, Generation: 3}
	if err := a.SendOpus(frame); err != nil {
		t.Fatal(err)
	}
	select {
	case received := <-down:
		if binary.LittleEndian.Uint32(received.Payload) != 3 || len(received.Payload) != 7 {
			t.Fatal(received)
		}
	case <-operation.Done():
		t.Fatal("downlink missing")
	}
	// 新停止先失效门禁，之后再次交付旧帧不得产生 socket 写入。
	// 停止先失效软件门禁再发送 C 控制。
	// 控制 ACK 表示服务端已经接到停止。
	// 之后旧代际数据不应再写入 socket。
	// 本用例没有依靠切换 SID 绕过停止。
	// 断言窗口只辅助观察已撤销的队列。
	// 真实路径的超时策略由生产实现约束。
	// 整个测试结束仍等待所有连接退出。
	a.Invalidate("talk", 4)
	if err := a.Set(operation, "talk", false, 4); err != nil {
		t.Fatal(err)
	}
	if err := a.SendOpus(frame); err != nil {
		t.Fatal(err)
	}
	select {
	case <-down:
		t.Fatal("retired generation sent")
	case <-time.After(20 * time.Millisecond):
	}
}
