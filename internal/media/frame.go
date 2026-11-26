// Package media 定义与本机 C 采集服务通信的完整帧协议。
// 帧头固定为 32 字节小端布局，不依赖任何语言的结构体 ABI。
// TCP 或 Unix 流的读取块不代表一帧，读写必须处理部分完成。
package media

import (
	"encoding/binary"
	"errors"
	"io"
	"time"
)

// 协议版本、类型和预算必须与 media/include/cubee_frame.h 一致。
// H.264 和 H.265 均为完整 Annex B AU。kind=5 按视频与音频端点区分。
// 全局 2 MiB 是帧格式上限，实际视频消费侧可以采用更小预算。
// 视频 socket 不接收音频扩展。
// 两端同时升级后才连接独立音频端点。
const (
	HeaderSize             = 32
	Version         byte   = 1
	MaxPayload             = 2 * 1024 * 1024
	H264            byte   = 1
	OpusUplink      byte   = 2
	OpusDownlink    byte   = 3
	RequestKeyframe byte   = 4
	H265            byte   = 5
	AudioControl    byte   = 5
	AudioStatus     byte   = 6
	AudioUp         byte   = 7
	AudioDown       byte   = 8
	AudioAAC        byte   = 9
	FlagKeyframe    uint16 = 1
)

// Frame payload is owned by its caller; timestamps use the producer's monotonic clock.
// Frame 表示一个独立拥有载荷的媒体帧或控制请求。
// 时间戳以生产者单调时钟的微秒计，不是 Unix 时间。
// 读入的 Payload 由接收者拥有；发送时借用到 WriteFrame 返回。
type Frame struct {
	// Sequence 和 ObservedAt 仅为 Go 分发元数据，不编码进既有 32 字节协议。
	// Sequence 发现消费者丢帧；ObservedAt 保留完整 AU 接收时的 UTC/单调时钟。
	Sequence   uint64
	ObservedAt time.Time
	// RecorderOverflowAtUS 仅随录像恢复帧传递上一次分发溢出的主机时间，用于和磁盘提交对齐。
	// 该字段不进入媒体线协议，不写入视频或索引。
	RecorderOverflowAtUS int64
	// RecorderOverflowSequence 是首次无法入队的输入序号，零表示该帧未承载溢出诊断。
	RecorderOverflowSequence uint64
	// Kind 区分视频、音频方向和关键帧请求。
	Kind byte
	// Flags 的关键帧位须与相应视频编码的实际 IDR 内容一致。
	Flags uint16
	// TimestampUS 是采集时刻，供 RTC 映射到媒体时钟。
	TimestampUS uint64
	// DurationUS 是该完整帧的时长，单位为微秒。
	DurationUS uint32
	// Width 与 Height 描述视频尺寸；控制消息保持零值。
	Width  uint16
	Height uint16
	// Payload 不包含帧头，不得直接填入厂商私有封装。
	Payload []byte
}

// ReadFrame 先校验固定头，再按声明长度完整读取载荷。
// maxPayload 必须在全局预算内，分配前拒绝超限长度。
// 保留字段非零或未知类型表示不兼容输入，直接失败。
// 半帧读取失败返回错误，不把已读片段当作有效媒体。
func ReadFrame(r io.Reader, maxPayload uint32) (Frame, error) {
	var f Frame
	// 调用者也必须给出有效预算，不能以零表示无限。
	if maxPayload == 0 || maxPayload > MaxPayload {
		return f, errors.New("invalid payload limit")
	}
	// 固定大小的头先落在栈上，外部长度尚不能触发载荷分配。
	var h [HeaderSize]byte
	if _, err := io.ReadFull(r, h[:]); err != nil {
		return f, err
	}
	// 魔数和版本在读取载荷前核对。
	if string(h[:4]) != "CIPC" || h[4] != Version {
		return f, errors.New("unsupported media frame header")
	}
	if h[5] < H264 || h[5] > AudioAAC {
		return f, errors.New("unknown media frame kind")
	}
	// 保留位用于发现不兼容或损坏头。
	if binary.LittleEndian.Uint32(h[28:32]) != 0 {
		return f, errors.New("reserved header field is not zero")
	}
	// 线长度使用 uint32，先校验再转换分配大小。
	size := binary.LittleEndian.Uint32(h[20:24])
	if size > maxPayload {
		return f, errors.New("media payload exceeds limit")
	}
	// 字段逐项解码，与 C 端偏移一一对应。
	f.Kind = h[5]
	f.Flags = binary.LittleEndian.Uint16(h[6:8])
	f.TimestampUS = binary.LittleEndian.Uint64(h[8:16])
	f.DurationUS = binary.LittleEndian.Uint32(h[16:20])
	f.Width = binary.LittleEndian.Uint16(h[24:26])
	f.Height = binary.LittleEndian.Uint16(h[26:28])
	// 只有头和大小通过检查后才分配恰好需要的载荷。
	// ReadFull 跨越流读取边界，保证返回时完整一帧。
	f.Payload = make([]byte, int(size))
	// 半载荷不会返回部分有效帧。
	if _, err := io.ReadFull(r, f.Payload); err != nil {
		return Frame{}, err
	}
	return f, nil
}

// WriteFrame requires serialization by the owner when multiple goroutines share a socket.
// WriteFrame 显式编码固定帧头并完整发送载荷。
// 帧头先写、载荷后写，共享连接时须由所有者串行调用。
// 函数不取得 Payload 所有权，调用期间不能并发修改数据。
func WriteFrame(w io.Writer, f Frame) error {
	// 发送端也受全局预算约束。
	if len(f.Payload) > MaxPayload {
		return errors.New("media payload exceeds limit")
	}
	// 发送前拒绝未定义类型；音频可选类型只用于后缀端点。
	if f.Kind < H264 || f.Kind > AudioDown {
		return errors.New("unknown media frame kind")
	}
	// 零初始化保证保留字段写出为零。
	// 所有整数按小端逐字段编码，不拷贝本机结构体内存。
	var h [HeaderSize]byte
	copy(h[:4], "CIPC")
	h[4], h[5] = Version, f.Kind
	binary.LittleEndian.PutUint16(h[6:8], f.Flags)
	binary.LittleEndian.PutUint64(h[8:16], f.TimestampUS)
	binary.LittleEndian.PutUint32(h[16:20], f.DurationUS)
	binary.LittleEndian.PutUint32(h[20:24], uint32(len(f.Payload)))
	binary.LittleEndian.PutUint16(h[24:26], f.Width)
	binary.LittleEndian.PutUint16(h[26:28], f.Height)
	// 头失败后不再继续写载荷。
	if err := writeAll(w, h[:]); err != nil {
		return err
	}
	return writeAll(w, f.Payload)
}

// writeAll 循环处理短写，直到全部字节交付或发生错误。
// 零进展以及不合法的返回计数都视为短写。
// 不在零写入时空转，避免实时线程无限消耗 CPU。
func writeAll(w io.Writer, data []byte) error {
	for len(data) > 0 {
		n, err := w.Write(data)
		// 防御违反 Writer 约定的返回计数。
		if n < 0 || n > len(data) {
			return io.ErrShortWrite
		}
		if err != nil {
			return err
		}
		// 零进展及时失败，不形成无限循环。
		if n == 0 {
			return io.ErrShortWrite
		}
		// 仅推进实际交付部分，处理合法短写。
		data = data[n:]
	}
	return nil
}

// SupportedCameraSize 核对主采集和历史录像使用的码流尺寸。
func SupportedCameraSize(width, height uint16) bool {
	return width == 1280 && height == 720 || width == 2560 && height == 1440
}

// SupportedLiveSize 另接受副路硬编的省流和高清尺寸。
func SupportedLiveSize(width, height uint16) bool {
	return SupportedCameraSize(width, height) || width == 640 && height == 360 || width == 1920 && height == 1080
}
