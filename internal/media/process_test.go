// 本文件使用本机测试输入验证协议与生命周期边界。
// 测试替身不代表真实硬件或平台已经通过验收。
package media

import (
	"context"
	"net"
	"testing"
)

// TestOldConnectionCannotCancelReplacement 验证旧读线程隔离。
// 用已断开的 net.Pipe 模拟迟到的旧连接。
// 管理器已经指向另一条新连接。
// 旧读取失败不得取消新生命周期。
// 也不得产生当前媒体失败通知。
func TestOldConnectionCannotCancelReplacement(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	old, peer := net.Pipe()
	peer.Close()
	defer old.Close()
	current, currentPeer := net.Pipe()
	defer current.Close()
	defer currentPeer.Close()
	// 先把当前连接替换完成。
	// 旧任务的错误已经不属于当前生命周期。
	// 故障隔离须同时保护取消与通知。
	p := &Process{connection: current, cancel: cancel, failures: make(chan error, 1)}
	p.readFrames(old, make(chan struct{}), make(chan struct{}), make(chan error, 1))
	if ctx.Err() != nil || len(p.failures) != 0 {
		t.Fatal("late old reader canceled or reported failure for replacement")
	}
}
