package mqtt

import (
	"io"
	"net"
)

// Paho v1.5.1 has no inbound allocation limit. Validate Remaining Length before
// handing its header to the library, so an oversized packet cannot allocate it.
// One goroutine (Paho's reader) owns this state.
// packetConn 在 SDK 看到头部前验证 MQTT Remaining Length。
// 底层读取状态由 Paho 唯一读协程拥有，不支持并发 Read。
// 先保留最多五字节固定头，再放行受预算约束的正文。
type packetConn struct {
	net.Conn
	// abort 直接关闭原始 TCP socket，避免回调阻塞于 TLS 关闭通知。
	abort func() error
	// header 保存控制字节和最多四字节可变长度编码。
	header [5]byte
	// headerSize 是当前已验证头部的总长度。
	headerSize int
	// headerPos 记录已经交付给 SDK 的头部字节数。
	headerPos int
	// remaining 只统计当前包尚未交付的正文长度。
	remaining int
}

// Read 将底层流拆成已验证头部与有界正文。
// SDK 可以任意分块读取，但不能越过当前包的正文边界。
// 下一包必须先解析完整长度，超限立即返回 ErrPacketTooLarge。
// 四字节仍未结束的长度编码也会被拒绝。
func (c *packetConn) Read(p []byte) (int, error) {
	// 空读取不推进协议状态。
	if len(p) == 0 {
		return 0, nil
	}
	// 先回放已检查过的头部；此时库才能按其中长度分配缓冲区。
	if c.headerPos < c.headerSize {
		n := copy(p, c.header[c.headerPos:c.headerSize])
		c.headerPos += n
		return n, nil
	}
	// 把本次底层读取截断到包边界，不把下一包头混进当前正文。
	if c.remaining > 0 {
		if len(p) > c.remaining {
			p = p[:c.remaining]
		}
		n, err := c.Conn.Read(p)
		// 只扣除真实读到的字节。
		c.remaining -= n
		return n, err
	}
	if _, err := io.ReadFull(c.Conn, c.header[:1]); err != nil {
		return 0, err
	}
	c.headerSize = 1
	c.headerPos = 0
	// Remaining Length 每字节贡献七位，最高位表示仍有后续字节。
	// 预算在每步累加后检查，不等最终长度全部读完才拒绝。
	factor := 1
	for i := 1; i <= 4; i++ {
		if _, err := io.ReadFull(c.Conn, c.header[i:i+1]); err != nil {
			return 0, err
		}
		c.headerSize++
		b := c.header[i]
		c.remaining += int(b&127) * factor
		if c.remaining > MaxPayload+1024 {
			return 0, ErrPacketTooLarge
		}
		// 长度已完整且未超预算，才允许回放头部。
		if b&128 == 0 {
			return c.Read(p)
		}
		// 七位分组按 128 的幂展开。
		factor *= 128
	}
	// 未完成的四字节长度视为非法，不读取巨大正文。
	return 0, ErrPacketTooLarge
}

// Abort the underlying socket directly: callbacks must not wait for a TLS close alert.
// Close 优先中止原始连接，快速解除 SDK 回调中的阻塞。
// 未配置原始关闭函数时退回嵌入连接的 Close。
func (c *packetConn) Close() error {
	if c.abort != nil {
		return c.abort()
	}
	return c.Conn.Close()
}
