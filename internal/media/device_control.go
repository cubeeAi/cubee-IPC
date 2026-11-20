// 控制端点与视频处于同一个私有目录，不暴露 TCP 监听。
// 每次 RPC 使用单独有限寿命的 Unix stream 连接。
// 请求由固定头和最多三十二字节载荷构成。
// 响应长度在分配内存之前检查。
// 半包、超限或错误码均被作为失败处理。
// 整个请求共享同一个截止时间，短读不能延长预算。
// 调用方取消时主动关闭连接，以打断阻塞读取。
// SDK 的采集等待仍有 C 端独立上限。
// 图片响应前八字节是实际采集 PTS，不属于 JPEG。
// 上传之前必须去掉该本地前缀。
// JPEG 首尾标记只提供第一层检查，缓存侧还会解析实际图片头。
// 本接口不把媒体服务正在运行当作属性操作已完成。
// 没有真实后端时必须返回明确不支持。
// 属性 RPC 仅访问已运行 C 服务的私有 Unix 端点。
// 该接口不建立网络服务，不启动第二个 MPP 所有者。
package media

import (
	"context"
	"encoding/binary"
	"errors"
	"io"
	"net"
	"time"
)

// DeviceClock 和 DeviceSnapshot 属于本地协议，不是 MQTT 消息类型。
// 响应固定上限为 512KiB，不能由对端长度触发无界分配。
const (
	DeviceClock    byte = 1
	DeviceSnapshot byte = 2
	DeviceNight    byte = 3
	// DeviceDetect 从同一个控制服务取得一帧实际分析数据；Stop 释放独占的分析通道。
	DeviceDetect     byte = 4
	DeviceDetectStop byte = 5
	// DeviceOSD 载荷为模式字节加可选时间；旧 CLOCK 操作保持原编号。
	DeviceOSD byte = 6
)

// DeviceControl 在一个有限寿命连接中完成一次命令。
// SDK 失败保留显式错误码，不打印请求内容或 JPEG。
// 只能连接当前已运行实例的后缀端点。
// 输入操作类型与载荷长度先在 Go 检查。
// 同一绝对截止时间覆盖写头、写体、读头和读体。
// 上下文取消通过关闭描述符使阻塞 I/O 返回。
// 响应错误码非零时不能读取为成功数据。
// 响应长度先与固定上限比较再转换成 int。
// ARMv7 上也不会通过长度截断分配缓冲。
// 每次调用只拥有一个连接并负责关闭。
// Go 端不执行厂商 SDK 或硬件寄存器操作。
// 没有媒体服务时返回明确失败，不创建模拟响应。
func (p *Process) DeviceControl(ctx context.Context, operation byte, input []byte) ([]byte, error) {
	if !p.Running() || operation < 1 || operation > DeviceOSD || len(input) > 32 {
		return nil, errors.New("media device operation unavailable")
	}
	dialer := net.Dialer{}
	conn, err := dialer.DialContext(ctx, "unix", p.options.SocketPath+".control")
	if err != nil {
		return nil, errors.New("device control endpoint unavailable")
	}
	defer conn.Close()
	until := time.Now().Add(3 * time.Second)
	if deadline, ok := ctx.Deadline(); ok && deadline.Before(until) {
		until = deadline
	}
	if err = conn.SetDeadline(until); err != nil {
		return nil, err
	}
	stop := context.AfterFunc(ctx, func() { _ = conn.Close() })
	defer stop()
	packet := make([]byte, 12+len(input))
	copy(packet, "CCP1")
	packet[4] = operation
	binary.LittleEndian.PutUint32(packet[8:], uint32(len(input)))
	copy(packet[12:], input)
	for len(packet) > 0 {
		count, e := conn.Write(packet)
		if e != nil {
			return nil, errors.New("device control write failed")
		}
		if count == 0 {
			return nil, io.ErrShortWrite
		}
		packet = packet[count:]
	}
	var header [8]byte
	if _, err = io.ReadFull(conn, header[:]); err != nil {
		return nil, errors.New("device control response failed")
	}
	code := int32(binary.LittleEndian.Uint32(header[:]))
	size := binary.LittleEndian.Uint32(header[4:])
	if code != 0 {
		return nil, &AudioError{Code: code}
	}
	// 检测端点每个结果最多 32 个框；损坏长度不能触发 JPEG 级别分配。
	if operation == DeviceDetect && size > 12+32*10 || (operation == DeviceDetectStop || operation == DeviceOSD) && size != 0 || size > 512*1024 {
		return nil, errors.New("device control response exceeds budget")
	}
	result := make([]byte, int(size))
	if _, err = io.ReadFull(conn, result); err != nil {
		return nil, errors.New("device control payload incomplete")
	}
	return result, nil
}

// Snapshot 返回标准 JPEG 与实际 VPSS 帧的采集 PTS。
// 图片只能关联覆盖该 PTS 的录像，不能拿当前画面冒充旧段。
// 仅接受带原始 PTS 的完整 JPEG 响应。
// 本地 PTS 前缀不能被当作图像内容上传。
// 实际图片字节归调用者独立持有。
// 头尾标记不足以证明图片有效，缓存层继续解析 JPEG。
// 没有真实 PTS 时拒绝关联任何录像。
// 返回错误不附带图片载荷。
func (p *Process) Snapshot(ctx context.Context) (uint64, []byte, error) {
	data, err := p.DeviceControl(ctx, DeviceSnapshot, nil)
	if err != nil {
		return 0, nil, err
	}
	if len(data) < 12 || data[8] != 0xff || data[9] != 0xd8 || data[len(data)-2] != 0xff || data[len(data)-1] != 0xd9 {
		return 0, nil, errors.New("invalid JPEG capture")
	}
	pts := binary.LittleEndian.Uint64(data)
	if pts == 0 {
		return 0, nil, errors.New("snapshot capture timestamp missing")
	}
	return pts, data[8:], nil
}
