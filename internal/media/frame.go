package media

import (
	"encoding/binary"
	"errors"
	"io"
)

const (
	HeaderSize = 32
	Version byte = 1
	MaxPayload = 2 * 1024 * 1024
	H264 byte = 1
	OpusUplink byte = 2
	OpusDownlink byte = 3
	RequestKeyframe byte = 4
	FlagKeyframe uint16 = 1
)

// Frame payload is owned by its caller; timestamps use the producer's monotonic clock.
type Frame struct {
	Kind byte
	Flags uint16
	TimestampUS uint64
	DurationUS uint32
	Width uint16
	Height uint16
	Payload []byte
}

func ReadFrame(r io.Reader, maxPayload uint32) (Frame, error) {
	var f Frame
	if maxPayload == 0 || maxPayload > MaxPayload { return f, errors.New("invalid payload limit") }
	var h [HeaderSize]byte
	if _, err := io.ReadFull(r, h[:]); err != nil { return f, err }
	if string(h[:4]) != "CIPC" || h[4] != Version { return f, errors.New("unsupported media frame header") }
	if h[5] < H264 || h[5] > RequestKeyframe { return f, errors.New("unknown media frame kind") }
	if binary.LittleEndian.Uint32(h[28:32]) != 0 { return f, errors.New("reserved header field is not zero") }
	size := binary.LittleEndian.Uint32(h[20:24])
	if size > maxPayload { return f, errors.New("media payload exceeds limit") }
	f.Kind = h[5]
	f.Flags = binary.LittleEndian.Uint16(h[6:8])
	f.TimestampUS = binary.LittleEndian.Uint64(h[8:16])
	f.DurationUS = binary.LittleEndian.Uint32(h[16:20])
	f.Width = binary.LittleEndian.Uint16(h[24:26])
	f.Height = binary.LittleEndian.Uint16(h[26:28])
	f.Payload = make([]byte, int(size))
	if _, err := io.ReadFull(r, f.Payload); err != nil { return Frame{}, err }
	return f, nil
}

// WriteFrame requires serialization by the owner when multiple goroutines share a socket.
func WriteFrame(w io.Writer, f Frame) error {
	if len(f.Payload) > MaxPayload { return errors.New("media payload exceeds limit") }
	if f.Kind < H264 || f.Kind > RequestKeyframe { return errors.New("unknown media frame kind") }
	var h [HeaderSize]byte
	copy(h[:4], "CIPC")
	h[4], h[5] = Version, f.Kind
	binary.LittleEndian.PutUint16(h[6:8], f.Flags)
	binary.LittleEndian.PutUint64(h[8:16], f.TimestampUS)
	binary.LittleEndian.PutUint32(h[16:20], f.DurationUS)
	binary.LittleEndian.PutUint32(h[20:24], uint32(len(f.Payload)))
	binary.LittleEndian.PutUint16(h[24:26], f.Width)
	binary.LittleEndian.PutUint16(h[26:28], f.Height)
	if err := writeAll(w, h[:]); err != nil { return err }
	return writeAll(w, f.Payload)
}

func writeAll(w io.Writer, data []byte) error {
	for len(data) > 0 {
		n, err := w.Write(data)
		if n < 0 || n > len(data) { return io.ErrShortWrite }
		if err != nil { return err }
		if n == 0 { return io.ErrShortWrite }
		data = data[n:]
	}
	return nil
}
