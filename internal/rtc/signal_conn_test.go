// 信令回归只使用本机内存连接，不访问 LiveKit 或关闭 TLS 校验。
package rtc

import (
	"errors"
	"net"
	"testing"
	"time"
)

// TestSignalWriteDeadline 验证无读者时写入确实退出，不能只看配置值。
// 较早的上层期限还必须优先于本地上限。
// 两种期限都通过 net.Pipe 的真实阻塞行为观察。
// 没有网络服务或设备状态变更。
// 连接另一端故意不读取。
// 因此成功写入不可能作为用例结果。
// 返回错误必须具有超时语义。
// 两个连接句柄最终都显式关闭。
// 每个子用例使用独立内存流。
// 时间窗口允许正常调度抖动。
// 测试不把本地等待等同网络延迟。
// 通过实际阻塞证明期限有效。
func TestSignalWriteDeadline(t *testing.T) {
	for _, earlier := range []bool{false, true} {
		t.Run(map[bool]string{false: "local-budget", true: "caller-budget"}[earlier], func(t *testing.T) {
			first, second := net.Pipe()
			defer first.Close()
			defer second.Close()
			c := &signalConn{Conn: first, budget: 25 * time.Millisecond}
			if earlier {
				c.budget = time.Second
				if err := c.SetWriteDeadline(time.Now().Add(20 * time.Millisecond)); err != nil {
					t.Fatal(err)
				}
			}
			started := time.Now()
			_, err := c.Write([]byte("fixture"))
			// 真正写入必须由超时返回，而非被另一端读取完成。
			// 上限留给调度抖动，不把预算误写成实测网络时延。
			var timeout net.Error
			if !errors.As(err, &timeout) || !timeout.Timeout() {
				t.Fatal(err)
			}
			if time.Since(started) > 500*time.Millisecond {
				t.Fatal("write ignored earlier deadline")
			}
		})
	}
}
