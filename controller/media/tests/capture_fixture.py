# 模拟独占媒体服务，仅在测试私有目录监听，不访问 MPP。
# 参数与板端可执行程序一致，第一参数是脚本本身，第二参数是 socket。
import os
import selectors
import signal
import socket
import struct
import sys
import time

# 测试只接收由父进程创建的私有目录。
# 三个端点由同一目录和同一个基名派生。
path = sys.argv[1]
# 一个事件循环模拟三种协议。
# 没有持有硬件或后台常驻服务。
selector = selectors.DefaultSelector()
# 测试只允许一个主连接和一个声音连接。
# 额外控制连接按次关闭。
audio = video = None
done = False
idr = True
mic = record = 0


# 验证监督者只向子进程传递最小环境。
assert "CUBEE_TEST_SECRET" not in os.environ
assert os.getpgrp() == os.getpid()


# 只在信号处理器里设置退出条件。
# 套接字和目录由主循环集中回收。
def stop(*_):
    # 父进程发 TERM 后退出主循环，清理套接字，允许下一次申请。
    global done
    done = True


# 真实端点使用固定三十二字节小端头。
# 载荷长度不包含头部。
# 音频和视频使用不同的字段组合。
def packet(kind, payload, pts=0, duration=0, key=0):
    # 同步复用视频和声音帧头，非视频没有宽高。
    return struct.pack("<4sBBHQIIHHI", b"CIPC", 1, kind, key, pts, duration,
                       len(payload), 1280 if kind == 1 else 0, 720 if kind == 1 else 0, 0) + payload


# 接收端设置了超时，不能假设 MSG_WAITALL 一次取得完整命令。
# 分段写入时保留之前收到的前缀。
def receive(conn, size):
    # 测试端也处理流式短读，防止依赖一次写入对应一次读取。
    data = bytearray()
    while len(data) < size:
        chunk = conn.recv(size - len(data))
        # 空读代表连接终结。
        # 不能拿部分音频头解码下一条控制。
        if not chunk:
            raise EOFError
        data.extend(chunk)
    return bytes(data)


# 控制通道为一次性连接。
# 主路和声音端点则注册到共享事件循环，直到测试退出。
def dispatch(conn, suffix):
    global audio, video, idr, mic, record
    if suffix == ".control":
        with conn:
            # 模拟硬件快照和检测，不输出真实用户媒体。
            # 头部保留三个空字节。
            # 长度使用小端，测试只消费本次明确给出的参数。
            magic, op, size = struct.unpack("<4sB3xI", receive(conn, 12))
            assert magic == b"CCP1"
            payload = receive(conn, size)
            if op == 4 and payload == b"busy":
                # 暂停一次模拟的硬件取帧，直到测试确认普通档位无需等待本次采样。
                # 超时必须使测试失败，防止重新引入锁饥饿后被误判为正常返回。
                marker = path + ".busy"
                with open(marker, "xb"):
                    pass
                deadline = time.monotonic() + 2
                while os.path.exists(marker):
                    assert time.monotonic() < deadline
                    time.sleep(0.005)
            # 截图只包含测试标记和采集时刻。
            # 检测应答故意比合法最大值多一字节。
            result = struct.pack("<Q", 555) + b"\xff\xd8\xff\xd9" if op == 2 else bytes(333 if op == 4 else 0)
            conn.sendall(struct.pack("<iI", 0, len(result)) + result)
    elif suffix == ".audio":
        audio = conn
        selector.register(conn, selectors.EVENT_READ, "sound")
    else:
        video = conn
        selector.register(conn, selectors.EVENT_READ, "camera")


# 状态回执和样本在同一连接发送。
# 要求主控按类型区分，不依赖返回次序。
def command(conn):
    global mic, record
    # 模拟控制应答和硬件播放事件，确保服务能区分两个阶段。
    header = receive(conn, 32)
    kind, size = header[5], struct.unpack_from("<I", header, 20)[0]
    body = receive(conn, size)
    if kind == 5:
        # 监听和 AAC 分别持有最后一次有效世代。
        # 关闭命令必须停止相应输出。
        seq, gen, op, active = struct.unpack("<IIBB2x", body)
        if op == 1:
            mic = gen if active else 0
        if op == 3:
            record = gen if active else 0
        conn.sendall(packet(6, struct.pack("<IIBBBBi", seq, gen, op, active, 15, 0, 0)))
    else:
        # 下行包只通过明确的专用类型进入。
        # 播放事件回显上一次命令携带的世代号。
        assert kind == 8
        conn.sendall(packet(6, struct.pack("<IIBBBBi", 0, struct.unpack_from("<I", body)[0], 2, 1, 15, 1, 0)))


# 父进程通过 TERM 请求清理。
# 套接字不会遗留到后续诊断。
signal.signal(signal.SIGTERM, stop)
# 先建立辅助端点再允许主连接成功。
# 避免首帧一到，测试因为初始化次序而误报控制失败。
for suffix in (".control", ".audio", ""):
    listener = socket.socket(socket.AF_UNIX)
    listener.bind(path + suffix)
    listener.listen(1)
    selector.register(listener, selectors.EVENT_READ, suffix)
pts = 1000
next_frame = time.monotonic()
try:
    while not done:
        # 定时发送主流。除首帧外，仅在收到明确关键帧请求后发送 IDR。
        # 所有连接按就绪状态处理。
        # 视频节拍不依赖控制请求数量。
        for item, _ in selector.select(0.01):
            conn = item.fileobj
            if item.data == "camera":
                assert receive(conn, 32)[5] == 4
                idr = True
            elif item.data == "sound":
                command(conn)
            else:
                client, _ = conn.accept()
                # 模拟端也必须具备有限输入等待。
                # 测试失败时不让残缺包导致服务进程挂起。
                client.settimeout(1)
                dispatch(client, item.data)
        if not video or time.monotonic() < next_frame:
            continue
        # 以单调时钟推进视频节拍。
        # 固定采集时间便于检查主控对倒退时间的拒绝。
        next_frame += .02
        pts += 20000
        payload = bytes.fromhex("0000016742e01f00000168010000016580" if idr else "0000014180")
        video.sendall(packet(1, payload, pts, 20000, int(idr)))
        idr = False
        # 静音包是合法的二十毫秒 Opus。
        # 当前世代号单独封装，不能作为语音内容发送。
        if mic:
            # AI 的硬件时间有小幅抖动，采样帧本身仍固定为 20 ms。
            mic_pts = pts + (300 if pts // 20000 % 2 else -200)
            audio.sendall(packet(7, struct.pack("<I", mic) + b"\xf8\xff\xfe", mic_pts, 20000))
        # 录音模拟只验证专用端点的数据边界。
        # 音频解码质量不属于本测试范围。
        if record:
            audio.sendall(packet(9, struct.pack("<I", record) + b"\xff\xf1\x60\x40\x01\x1f\xfc\x11", pts, 64000))
except (EOFError, BrokenPipeError, ConnectionResetError):
    # 最后租约先回收音频，取帧线程结束后内核才发送 TERM。
    # 模拟服务必须留下回收窗口，不能在 TERM 之前抢先退出。
    for _ in range(100):
        if done:
            break
        time.sleep(.01)
finally:
    for suffix in (".control", ".audio", ""):
        # 只清理本脚本在测试目录内创建的监听端点。
        # 由父进程最后确认并删除空目录。
        os.unlink(path + suffix)
