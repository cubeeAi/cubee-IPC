// SDK 的信令 WebSocket 写入没有默认期限，使用公开 Dialer 入口约束底层连接。
// 不修改下载依赖、不绕过 TLS；只限制一次阻塞写，避免停止被网络永久卡住。
package rtc

import (
	"context"
	"github.com/gorilla/websocket"
	"net"
	"sync/atomic"
	"time"
)

// signalConn 保留调用者期限，实际写入还受本进程七百五十毫秒上限约束。
// 读路径保持 SDK 行为；TLS 握手和证书校验仍由原 Dialer 执行。
// deadline 是外部指定期限，不把上次短写期限遗留到下一次发送。
// 同一连接的信令写仍由 SDK 原锁串行化。
// 本包装不读取或输出任何凭据与载荷。
type signalConn struct {
	net.Conn
	deadline atomic.Int64
	budget   time.Duration
}

// SetWriteDeadline 保存原调用者要求，不能因本地上限延长更早的期限。
// 零值表示原调用者没有额外截止时间。
// 底层错误直接返回，不把设置失败当成可继续发送。
func (c *signalConn) SetWriteDeadline(t time.Time) error {
	n := int64(0)
	if !t.IsZero() {
		n = t.UnixNano()
	}
	c.deadline.Store(n)
	return c.Conn.SetWriteDeadline(t)
}

// SetDeadline 同时保留握手阶段的读写期限。
// TLS 不会因包装而丢失握手超时。
// 后续 Write 只取更早值，不会取消原读超时。
func (c *signalConn) SetDeadline(t time.Time) error {
	n := int64(0)
	if !t.IsZero() {
		n = t.UnixNano()
	}
	c.deadline.Store(n)
	return c.Conn.SetDeadline(t)
}

// Write 为每次实际网络写建立新预算，不使用固定连接寿命作为写期限。
// 上游 WriteMessage 的真实错误因此能打断等待并触发既有断线收口。
// 不重试已经部分写入的 WebSocket 帧。
// 这里的成功仍不等于对方业务处理完成。
func (c *signalConn) Write(p []byte) (int, error) {
	until := time.Now().Add(c.budget)
	if n := c.deadline.Load(); n != 0 && time.Unix(0, n).Before(until) {
		until = time.Unix(0, n)
	}
	if err := c.Conn.SetWriteDeadline(until); err != nil {
		return 0, err
	}
	return c.Conn.Write(p)
}

// configureSignalDialer 在首次创建 RTC 客户端、任何 Join 之前执行一次。
// 后续观看只读取同一个不可变 Dialer，不能运行期反复修改全局指针。
// 保留代理、TLS 参数和原拨号器，其证书链及主机名检查完全沿用。
// 本应用只通过这一个构造入口使用 LiveKit 信令。
// 下层 TCP 连接由标准拨号器或已有显式拨号器取得。
// configureSignalDialer 保留原 TLS 校验策略。
// 包装的只是原始网络写入期限。
// 连接读写错误仍由 SDK 原生命周期处理。
// 初始化完成后不再修改共享 Dialer。
func configureSignalDialer() {
	dialer := *websocket.DefaultDialer
	original := dialer.NetDialContext
	if original == nil {
		original = (&net.Dialer{Timeout: 10 * time.Second, KeepAlive: 30 * time.Second}).DialContext
	}
	dialer.NetDialContext = func(ctx context.Context, network, address string) (net.Conn, error) {
		conn, err := original(ctx, network, address)
		if err != nil {
			return nil, err
		}
		return &signalConn{Conn: conn, budget: 750 * time.Millisecond}, nil
	}
	websocket.DefaultDialer = &dialer
}
