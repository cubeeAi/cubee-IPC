// 测试对端提供的是本地协议 ACK，不是真实采音设备。
// 能力位明确包含测试所支持的 AAC 控制扩展。
// 两个引用必须复用一次物理连接建立。
// 录像引用和观看引用分别设置自己的方向意图。
// 关闭观看之后检查录像意图仍在对端保留。
// 这个断言不能只检查 Go 结构体里的布尔值。
// 全局关闭要从线上停止事实反映到两个采音方向。
// 重新许可本身不能重新开启旧临时意图。
// 旧逻辑代际必须在到达硬件之前被拒绝。
// 物理连接结束需要等待测试服务端读到 EOF。
// 超时用来发现工作者或描述符未释放。
// Unix 路径放入私有短目录，避免平台长度限制干扰协议断言。
// 目录由本测试创建并在结束时清理。
// 测试不会操作真实声卡、MPP 或摄像头 GPIO。
// 共享音频测试使用真正 Unix socket 和人工状态回复，不接触 AI/AO。
// 目标是验证引用、许可和清理，不以 ACK 替身证明真实编解码通过。
package media

import (
	"context"
	"net"
	"os"
	"path/filepath"
	"sync/atomic"
	"testing"
	"time"
)

// TestSharedAudioOwnershipAndPermission 验证观看关闭不会切断录像引用。
// 物理连接只建立一次，全局关闭立即撤销两个采音方向。
func TestSharedAudioOwnershipAndPermission(t *testing.T) {
	directory, err := os.MkdirTemp("/tmp", "cubee-audio-")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if err := os.RemoveAll(directory); err != nil {
			t.Error(err)
		}
	})
	path := filepath.Join(directory, "a.sock")
	listener, err := net.Listen("unix", path)
	if err != nil {
		t.Fatal(err)
	}
	defer listener.Close()
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	var connections atomic.Int32
	var microphone, recording atomic.Bool
	finished := make(chan struct{})
	go func() {
		defer close(finished)
		conn, err := listener.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		connections.Add(1)
		stop := context.AfterFunc(ctx, func() { _ = conn.Close() })
		defer stop()
		for {
			frame, err := ReadFrame(conn, 65540)
			if err != nil {
				return
			}
			if frame.Kind != AudioControl || len(frame.Payload) != 12 {
				return
			}
			op := frame.Payload[8]
			enabled := frame.Payload[9] != 0
			if op == 1 {
				microphone.Store(enabled)
			} else if op == 3 {
				recording.Store(enabled)
			}
			reply := make([]byte, 16)
			copy(reply[:10], frame.Payload[:10])
			reply[10] = 15
			if WriteFrame(conn, Frame{Kind: AudioStatus, Payload: reply}) != nil {
				return
			}
		}
	}()
	hub := NewSharedAudio(ctx, func(root context.Context) (*Audio, error) { return DialAudio(root, path) })
	recorder, err := hub.Open(ctx)
	if err != nil {
		t.Fatal(err)
	}
	viewer, err := hub.Open(ctx)
	if err != nil {
		recorder.Close()
		t.Fatal(err)
	}
	recorder.Invalidate("record", 1)
	if err = recorder.Set(ctx, "record", true, 1); err != nil {
		t.Fatal(err)
	}
	viewer.Invalidate("mic", 7)
	if err = viewer.Set(ctx, "mic", true, 7); err != nil {
		t.Fatal(err)
	}
	viewer.Close()
	if connections.Load() != 1 || !recording.Load() || microphone.Load() {
		t.Fatal("viewer close changed recorder hardware ownership")
	}
	work, stop := context.WithTimeout(ctx, time.Second)
	err = hub.SetMicrophoneAllowed(work, false)
	stop()
	if err != nil || recording.Load() || microphone.Load() {
		t.Fatal("global microphone permission not enforced", err)
	}
	recorder.Invalidate("record", 2)
	if recorder.Set(ctx, "record", true, 2) == nil {
		t.Fatal("recording bypassed persistent microphone disable")
	}
	if err = hub.SetMicrophoneAllowed(ctx, true); err != nil {
		t.Fatal(err)
	}
	if recording.Load() {
		t.Fatal("permission automatically restored old capture intent")
	}
	recorder.Invalidate("record", 5)
	if recorder.Set(ctx, "record", true, 4) == nil {
		t.Fatal("stale reference generation reenabled hardware")
	}
	recorder.Close()
	select {
	case <-finished:
	case <-time.After(3 * time.Second):
		t.Fatal("physical audio connection leaked")
	}
}

// TestSharedAudioRejectsFailedBase 防止旧连接故障后清理窗口接入无消费者的新引用。
// 使用已取消的物理上下文，不打开 Unix socket 或启动任何硬件。
func TestSharedAudioRejectsFailedBase(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	shared := NewSharedAudio(context.Background(), nil)
	shared.base = &Audio{ctx: ctx}
	// 分发者已经退出，新的逻辑对象不能借用这个已失效的物理连接。
	// 旧引用释放后才允许下一次真正 open，不把失效能力当作可用音源。
	if _, err := shared.Open(context.Background()); err == nil {
		t.Fatal("failed physical source admitted a new audio reference")
	}
}

// TestRecordingGenerationAtDistribution 覆盖录音重新锚定时仍滞留在物理队列的旧帧与故障。
// 同一队列中先投旧再投新，以收到的新记录作为处理旧记录的同步屏障。
func TestRecordingGenerationAtDistribution(t *testing.T) {
	hub := NewSharedAudio(context.Background(), nil)
	base := &Audio{aac: make(chan AudioFrame, 2), events: make(chan AudioEvent, 2)}
	base.record.Store(8)
	ctx, cancel := context.WithCancel(context.Background())
	client := &Audio{ctx: ctx, cancel: cancel, aac: make(chan AudioFrame, 2), events: make(chan AudioEvent, 2)}
	client.active[2] = true
	client.record.Store(1)
	hub.base = base
	hub.clients[client] = struct{}{}
	for _, gen := range []uint64{7, 8} {
		base.aac <- AudioFrame{Frame: Frame{TimestampUS: gen}, Generation: gen}
		base.events <- AudioEvent{Direction: "record", Generation: gen, Code: -int32(gen)}
	}
	// 物理连接关闭时分发工作者自行退出，本用例没有启动设备或控制协程。
	done := make(chan struct{})
	go func() { hub.distribute(base); close(done) }()
	defer func() { close(base.aac); <-done; cancel() }()
	select {
	case frame := <-client.aac:
		if frame.TimestampUS != 8 || frame.Generation != 1 {
			t.Fatal("wrong AAC generation", frame)
		}
	case <-time.After(time.Second):
		t.Fatal("current AAC frame missing")
	}
	select {
	case event := <-client.events:
		if event.Code != -8 || event.Generation != 1 {
			t.Fatal("wrong recording error generation", event)
		}
	case <-time.After(time.Second):
		t.Fatal("current recording fault missing")
	}
}
