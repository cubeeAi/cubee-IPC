// 本文件使用本机测试输入验证协议与生命周期边界。
// 测试替身不代表真实硬件或平台已经通过验收。
package rtc

import (
	"context"
	"errors"
	"github.com/cubeeAi/cubee-IPC/internal/cubee"
	"testing"
	"time"
)

// TestCanceledJoinDoesNotStartNetwork 验证入房前取消。
// 凭据满足本地格式检查，但上下文已经取消。
// Join 必须返回 context.Canceled。
// room 仍为空，证明未创建网络房间。
// 该测试不连接真实 LiveKit。
func TestCanceledJoinDoesNotStartNetwork(t *testing.T) {
	c, err := New(Options{H264Profile: "42001f"})
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	// 先取消再调用 Join。
	// 返回值和房间未创建同时检查。
	// 避免仅返回取消错误但后台仍联网。
	cancel()
	err = c.Join(ctx, cubee.SessionCredentials{LiveKitURL: "wss://fixture.invalid", Token: "fictional", Identity: "device:fixture", Room: "fixture", ExpiresAt: time.Now().Add(time.Minute).UTC().Format(time.RFC3339)})
	if !errors.Is(err, context.Canceled) || c.(*client).room != nil {
		t.Fatal("canceled join started a room")
	}
}
