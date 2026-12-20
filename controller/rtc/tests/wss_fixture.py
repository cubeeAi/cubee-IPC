"""开发机本地 WSS 测试服务，只在随机回环端口接受两个有限时长的连接。"""
# 回环服务只覆盖 WebSocket 传输层。
# LiveKit 房间协商由独立的 SFU 测试覆盖。
import base64
import hashlib
import secrets
import socket
import ssl
import subprocess
import sys
import time
import tempfile
from pathlib import Path


def exchange(conn, marker):
    """检查实际 HTTP Upgrade 和掩码，发回夹有 Ping 的二进制分片。"""
    # 文件视图只服务本次测试连接，超限或断流直接失败。
    with conn.makefile("rb") as stream:
        # 比较原始请求行，确保令牌没有作为 URL 查询参数出现。
        assert stream.readline(1024) == b"GET /rtc?protocol=1&auto_subscribe=false HTTP/1.1\r\n"
        headers = {}
        # 限制请求头行数及每行长度。
        # 异常客户端不能无限延迟测试结束。
        for _ in range(32):
            line = stream.readline(1024)
            if line == b"\r\n":
                break
            # 保留值中的冒号，字段名使用小写比较。
            key, value = line.split(b":", 1)
            headers[key.lower()] = value.strip()
        # 临时标记只能出现在 Bearer 头部。
        # 验证失败不输出请求内容。
        assert headers[b"authorization"] == b"Bearer " + marker.encode()
        # RFC 6455 要求对挑战值和固定 GUID 计算 SHA-1。
        challenge = headers[b"sec-websocket-key"] + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
        accept = base64.b64encode(hashlib.sha1(challenge).digest())
        # 响应只用于本轮随机挑战。
        # 不得在多个连接间复用相同的握手结果。
        conn.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                     b"Connection: Upgrade\r\nSec-WebSocket-Accept: " + accept + b"\r\n\r\n")
        # 客户端发送的二进制帧必须掩码，实际正文包含零字节。
        assert stream.read(2) == b"\x82\x82"
        # 掩码是由客户端随机生成的。
        # 还原后比较实际二进制正文。
        mask = stream.read(4)
        assert bytes(a ^ b for a, b in zip(mask, stream.read(2))) == b"\x70\0"
        # 非末尾帧之后插入一个控制帧。
        # 最后的文本帧必须由客户端拒绝。
        conn.sendall(b"\x02\x02a\0\x89\x00")
        # 让首片跨过数个直播轮询周期，不能因单轮没有数据就丢弃前缀。
        time.sleep(0.09)
        conn.sendall(b"\x80\x02bc\x81\x01x")
        # 等待对端主动关闭，避免未读的 pong 提前复位 TLS 连接。
        # 读取有套接字超时上限。
        # 对端在非法类型后应结束会话。
        stream.read(32)


def run(directory):
    """证书和私钥仅存放在自动回收的隔离目录，不使用任何常驻测试凭据。"""
    cert, key = directory / "cert.pem", directory / "key.pem"
    # 临时自签证书只包含 localhost 身份。
    # 不能依赖机器已安装的业务证书。
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1", "-subj", "/CN=localhost",
                    "-addext", "subjectAltName=DNS:localhost"], check=True,
                   stderr=subprocess.DEVNULL, timeout=10)
    # 服务端上下文在两次连接中使用相同证书。
    # 这样可隔离客户端信任配置的差异。
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    with socket.socket() as listener:
        # 由系统分配空闲端口。
        # 仅绑定 IPv4 回环地址。
        listener.bind(("127.0.0.1", 0))
        listener.listen(2)
        # 第一轮验证失败不允许停止后续测试。
        # 监听等待本身也有期限。
        listener.settimeout(6)
        url = f"wss://localhost:{listener.getsockname()[1]}"
        # 仅作本次检查的随机标记，没有任何访问权限。
        marker = secrets.token_hex(12)
        # 参数列表允许测试直接运行主机程序或带 sysroot 的模拟器。
        # 标记仅在本地验证头格式。
        with subprocess.Popen([*sys.argv[1:], url, cert, marker]) as child:
            try:
                for attempt in range(2):
                    # 每轮都建立新的 TCP 连接。
                    # 第一轮 TLS 状态不会被第二轮复用。
                    sock, _ = listener.accept()
                    with sock:
                        sock.settimeout(4)
                        try:
                            with ctx.wrap_socket(sock, server_side=True) as conn:
                                # 只有第二个客户端提供了显式测试信任根。
                                # 第一轮被接纳就应使测试失败。
                                assert attempt == 1
                                exchange(conn, marker)
                        except (ssl.SSLError, ConnectionResetError):
                            # 只允许第一轮握手被拒绝。
                            # 第二轮的 TLS 错误必须向上报告。
                            if attempt == 1:
                                raise
                # 同时检查协议断言和客户端退出状态。
                # 不能只靠服务端写入成功判断结果。
                assert child.wait(timeout=5) == 0
            finally:
                # 异常路径只回收本次启动的直接子进程。
                if child.poll() is None:
                    child.kill()


if __name__ == "__main__":
    # 禁用优化时的 assert 裁剪，避免空测试误报成功。
    if not __debug__:
        raise RuntimeError("Python assertions must be enabled")
    with tempfile.TemporaryDirectory() as tmp:
        # 证书材料不会进入构建目录或用户信任库。
        run(Path(tmp))
