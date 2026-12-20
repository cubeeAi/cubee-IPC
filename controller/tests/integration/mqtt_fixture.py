"""用本机 TLS 和 MQTT 线报文验证设备诊断，测试不加载真实配置。"""
# 测试端独立编解码 MQTT，避免与实现共用同一个编码错误。
# 临时凭据使用随机值，无需系统中已有的用户或代理。
import json
import os
from pathlib import Path
import secrets
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time


def packet(stream):
    """读取一条有明确长度的 MQTT 控制报文，拒绝过长或中途断开的输入。"""
    # 对端在包头前断开表示本轮协议未完成。
    # 测试不能忽略该错误。
    kind = stream.read(1)
    assert kind
    length = 0
    # 测试报文均远小于协议的四字节上限。
    # 仍按实际的 Remaining Length 编码处理跨字节长度。
    for offset in (0, 7, 14, 21):
        octet = stream.read(1)[0]
        # 取七位长度，最高位只表示后续还有长度字节。
        # 允许合法的零长度控制帧。
        length |= (octet & 127) << offset
        if octet < 128:
            assert length <= 17408
            # 只有读满声明的字节数才把消息交给业务断言。
            # 终止时不能将残片拼接到后续测试。
            data = stream.read(length)
            assert len(data) == length
            return kind[0], data
    raise ValueError("bad MQTT length")


def field(data):
    """MQTT 的字符串及二进制字段使用大端双字节长度。"""
    # 长度前缀独立于 MQTT 的变长报文头。
    # 字段中可以包含零字节。
    size = int.from_bytes(data[:2], "big")
    assert size + 2 <= len(data)
    return data[2:2+size], data[2+size:]


def publish(conn, topic, body, number):
    """下发非保留的 QoS 1 包，故意把固定头和正文分开发送。"""
    # 主题和报文号位于可变头，后面才是 UTF-8 的业务信封。
    # 主题长度不含两字节前缀。
    data = struct.pack("!H", len(topic)) + topic + struct.pack("!H", number) + json.dumps(body).encode()
    length = len(data)
    h = bytearray([0x32])
    # 先编码最低有效组。
    # 最后一个长度字节不设置延续位。
    while length > 127:
        h.append((length & 127) | 128)
        length >>= 7
    h.append(length)
    # 两次写入不保证 TCP 分段方式。
    # 设备接收函数仍须正确处理短读。
    conn.sendall(h)
    conn.sendall(data)


def handshake(conn, stream, secret, case):
    """两个集成用例共用设备侧的真实认证与主题授权检查。"""
    kind, data = packet(stream)
    # 版本四、持久会话和四十秒 keepalive。
    # 设备 ID 同时充当 client ID 和用户名。
    assert kind == 0x10 and data[:10] == b"\0\4MQTT\4\xc0\0\x28"
    # 依次解析客户端标识、用户名和认证口令。
    # 各字段由前面的固定标志声明。
    client, rest = field(data[10:])
    user, rest = field(rest)
    password, rest = field(rest)
    assert user == client == b"camera_test" and not rest
    # 认证失败只报告类别。
    # 断言输出不包含测试密钥。
    if password != secret.encode():
        raise RuntimeError("incorrect test credentials")
    # 允许本轮持久会话从空状态开始。
    # 不测试现有平台的任何真实离线队列。
    conn.sendall(b"\x20\2\0\0")
    kind, data = packet(stream)
    assert kind == 0x82
    # 要求两个下行主题均属于本次设备，且均被请求为 QoS 1。
    # 每个订阅条目包含主题名和一个独立的 QoS 字节。
    # 第二个条目不能从上一个 QoS 字节开始。
    cmd, rest = field(data[2:])
    resp, tail = field(rest[1:])
    assert rest[0] == 1 and tail == b"\1"
    assert cmd == b"cubee/camera_test/cmd" and resp == b"cubee/camera_test/resp"
    # 原样回传订阅报文号。
    # 在降级用例里只改变第二个返回码。
    # 旧的持久订阅可能在本次订阅确认之前就交付。
    # 设备仍应按原来的报文号确认，且不得把它当作本轮 getConfig。
    if case == "success":
        publish(conn, resp, {"reqId": "old", "type": "getConfig", "ts": 1, "schemaVersion": 1}, 41)
    conn.sendall(b"\x90\4" + data[:2] + (b"\1\0" if case == "downgrade" else b"\1\1"))
    return cmd, resp


def session(conn, stream, secret, case):
    """检查连接、订阅与业务信封。鉴权失败时不输出任何原始报文。"""
    cmd, resp = handshake(conn, stream, secret, case)
    if case == "downgrade":
        return
    # 已接纳的两个主题不能被用作上行请求目标。
    # getConfig 只能发往当前设备的 req。
    kind, data = packet(stream)
    topic, rest = field(data)
    assert kind == 0x32 and topic == b"cubee/camera_test/req"
    # 消息正文明确排除 MQTT 报文号。
    # 解析的 JSON 不能包含密码。
    if case == "success":
        assert packet(stream) == (0x40, b"\0)")
    operation = json.loads(rest[2:])
    assert operation["type"] == "getConfig" and operation["payload"] == {}
    assert operation["schemaVersion"] == 1 and len(bytes.fromhex(operation["reqId"])) == 16
    # 先完成传输确认，不代表设备收到业务配置。
    conn.sendall(b"\x40\2" + rest[:2])
    if case == "oversize":
        # 不发送巨大的虚假正文，要求客户端在解析头部时立即失败。
        # 这个长度超过设备预算。
        # 客户端应在正文等待期限前退出。
        conn.sendall(b"\x32\xff\xff\x7f")
        return
    if case == "retry":
        # 等待业务超时后的下一次请求。
        # 必须重新分配 MQTT 报文号，但禁止生成新的 reqId 或时间戳。
        kind, data = packet(stream)
        # 关联操作只比较同一测试连接内的两个请求。
        # 切换进程之后必须产生新的身份。
        again, retry = field(data)
        assert kind == 0x32 and again == topic
        assert retry[:2] != rest[:2] and retry[2:] == rest[2:]
        # 单独确认重试的 MQTT 包。
        # 后面的 getConfig 响应仍属于首次生成的操作。
        conn.sendall(b"\x40\2" + retry[:2])
    if case == "success":
        # 诊断时不得执行真实操作。重复下发同一请求应收到字节一致的拒绝。
        # 请求标识包含引号。
        # 验证客户端拒绝回执中的字符串被正确转义。
        body = {"schemaVersion": 1, "type": "test", "reqId": 'test"key',
                "payload": {}, "ts": str(int(time.time()))}
        previous = None
        # 改变传输包号模拟重新投递。
        # 设备端应根据业务标识而非这个包号去重。
        for number in (13, 14):
            publish(conn, cmd, body, number)
            kind, data = packet(stream)
            # 拒绝回执不得发往请求或遥测主题。
            # 它也必须拥有自己的可靠传输编号。
            dest, ack = field(data)
            assert kind == 0x32 and dest == cmd + b"/ack"
            result = json.loads(ack[2:])
            assert result["reqId"] == body["reqId"] and result["code"] == "UNSUPPORTED"
            # 完整比较两次 JSON 字节。
            # 禁止重放时刷新业务时间戳。
            assert result["ok"] is False and (previous is None or previous == ack[2:])
            previous = ack[2:]
            # 测试服务对拒绝回执发出 PUBACK。
            # 同时检查设备对原始下行命令的接纳。
            conn.sendall(b"\x40\2" + ack[:2])
            assert packet(stream) == (0x40, struct.pack("!H", number))
    # 合同允许十进制字符串秒。配置必须属于本设备并在周期上限内。
    response = dict(operation, ok=True, code="DONE", ts=str(int(time.time())))
    # 正常请求与越界用例只有周期值不同。
    # 其余字段均为协议允许的测试输入。
    response["payload"] = {"productKey": "RNHLKVOHWCHQ", "model": "test",
                           "deviceId": "camera_test", "schemaVersion": 1,
                           "telemetryIntervalSec": 86401 if case == "range" else 17}
    # 先到的过期请求不允许提前完成本轮。
    publish(conn, resp, dict(response, reqId="unrelated"), 42)
    # 不匹配响应仍由客户端在传输层确认。
    # 只有匹配本次请求的响应才完成诊断。
    assert packet(stream) == (0x40, b"\0*")
    publish(conn, resp, response, 43)
    assert packet(stream) == (0x40, b"\0+")
    if case == "hold":
        # 观察阶段不能接受第二份配置，也不能创建第二条连接。
        # 新的命令仍应被显式拒绝，避免留在持久会话内。
        other = dict(response, payload=dict(response["payload"], telemetryIntervalSec=29))
        publish(conn, resp, other, 44)
        assert packet(stream) == (0x40, bytes([0,44]))
        body = dict(operation, type="unexpected", reqId="late")
        publish(conn, cmd, body, 45)
        kind, data = packet(stream)
        name, ack = field(data)
        assert kind == 0x32 and name == cmd+b"/ack"
        assert json.loads(ack[2:])["code"] == "UNSUPPORTED"
        conn.sendall(b"\x40\2"+ack[:2])
        assert packet(stream) == (0x40, bytes([0,45]))
        # 不能在观察期内再次发起业务操作。
        # 关闭时客户端可以先发送 MQTT DISCONNECT。
        tail = stream.read(2)
        assert tail in (b"", b"\xe0\0")


def run(tmp):
    """每个用例在新进程中运行，避免旧的连接状态影响后续判定。"""
    cert, key = tmp / "ca.pem", tmp / "key.pem"
    # 信任根只在临时配置中指定，不修改系统 CA。
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1", "-subj", "/CN=localhost",
                    "-addext", "subjectAltName=DNS:localhost"], check=True,
                   stderr=subprocess.DEVNULL, timeout=10)
    # 由证书和私钥创建测试服务端上下文。
    # 客户端只获得公开根证书文件的位置。
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    # 每次运行都重新生成本地认证值。
    # 配置正文只含环境变量名。
    secret = secrets.token_hex(24)
    config = tmp / "device.json"
    with socket.socket() as listener:
        # 端口由内核分配，避免占用开发机已有 Broker 的监听地址。
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(8)
        # 随机端口只接受回环连接。设备看不到测试端持有的私钥。
        url = f"tls://localhost:{listener.getsockname()[1]}"
        # 临时配置使用设备实际的字段名。
        # 测试目录中不创建任何真实媒体端点。
        config.write_text(json.dumps({"device_id": "camera_test", "mqtt": {
            "broker": url, "ca_cert_file": str(cert), "secret_env": "CUBEE_TEST_SECRET"},
            "media": {"socket_path": str(tmp / "media"), "max_payload_bytes": 524288}}))
        # 越界参数必须在连接前被拒绝。较长数字也不能回绕到合法时长。
        for bad in ("10m1ms", "-2s", "4294967296ms", "10"):
            run_bad = subprocess.run([*sys.argv[1:], "--probe-mqtt", "--probe-hold", bad],
                                     timeout=4, capture_output=True)
            assert run_bad.returncode == 2
        for case in ("success", "retry", "downgrade", "oversize", "range", "hold", "lost"):
            # 将随机值只传给本次启动的客户端。
            # 不会写入用户环境或其他测试进程。
            env = dict(os.environ, CUBEE_TEST_SECRET=secret)
            # lost 模拟观察期间由 Broker 断开，必须直接失败。
            opts = ["--probe-hold", "1s100ms"] if case in ("hold","lost") else []
            started = time.monotonic()
            with subprocess.Popen([*sys.argv[1:], "--config", config, "--probe-mqtt", *opts], env=env,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
                try:
                    # 接收和客户端退出分别设置超时。
                    # 握手失败不能让测试服务无限等待。
                    sock, _ = listener.accept()
                    sock.settimeout(8)
                    with ctx.wrap_socket(sock, server_side=True) as conn, conn.makefile("rb") as stream:
                        session(conn, stream, secret, case)
                    # 捕获输出只为检查状态和隐私约束。
                    # 不要将可能包含授权字段的内容打印到日志。
                    output, error = child.communicate(timeout=8)
                    if secret.encode() in output + error:
                        raise RuntimeError("diagnostic exposed test credentials")
                    # 任何无效订阅、异常长度或非法配置都必须使诊断失败。
                    # 成功用例还需核对平台下发的具体周期。
                    # 只返回退出码零不足以证明配置已经应用。
                    if case == "hold":
                        assert time.monotonic()-started >= 1.1
                    if case in ("success", "retry", "hold"):
                        assert child.returncode == 0 and b"telemetryIntervalSec=17" in output
                    else:
                        assert child.returncode == 1 and not output
                finally:
                    # 失败路径只结束本轮直接创建的进程。
                    if child.poll() is None:
                        child.kill()


if __name__ == "__main__":
    # Python 优化模式会移除必要的协议断言，因此拒绝以该模式执行。
    if not __debug__:
        raise RuntimeError("Python assertions must be enabled")
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
