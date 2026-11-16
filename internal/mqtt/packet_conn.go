package mqtt

import (
	"io"
	"net"
)

// Paho v1.5.1 has no inbound allocation limit. Validate Remaining Length before
// handing its header to the library, so an oversized packet cannot allocate it.
// One goroutine (Paho's reader) owns this state.
type packetConn struct {
	net.Conn
	abort      func() error
	header     [5]byte
	headerSize int
	headerPos  int
	remaining  int
}

func (c *packetConn) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	if c.headerPos < c.headerSize {
		n := copy(p, c.header[c.headerPos:c.headerSize])
		c.headerPos += n
		return n, nil
	}
	if c.remaining > 0 {
		if len(p) > c.remaining {
			p = p[:c.remaining]
		}
		n, err := c.Conn.Read(p)
		c.remaining -= n
		return n, err
	}
	if _, err := io.ReadFull(c.Conn, c.header[:1]); err != nil {
		return 0, err
	}
	c.headerSize = 1
	c.headerPos = 0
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
		if b&128 == 0 {
			return c.Read(p)
		}
		factor *= 128
	}
	return 0, ErrPacketTooLarge
}

// Abort the underlying socket directly: callbacks must not wait for a TLS close alert.
func (c *packetConn) Close() error {
	if c.abort != nil {
		return c.abort()
	}
	return c.Conn.Close()
}
