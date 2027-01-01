"""开发机专用。隔离运行官方 LiveKit Server，设备程序仅接收临时授权。"""
# 该脚本只在开发机执行。
# 签发凭据的逻辑不会编译进任何设备产物。
import asyncio
import json
import os
from pathlib import Path
import secrets
import ssl
import socket
import struct
import subprocess
import sys
import tempfile
import time

# 仅集成测试需要 PyJWT。
# 普通主机构建和板端运行均不加载此依赖。
import jwt
import mqtt_fixture


async def copy(reader, writer):
    """双向透明转发，不解析或记录信令、鉴权和 SDP。"""
    try:
        # 分块转发使用流控。
        # 大段 SDP 不需要在代理内完整拼装。
        while chunk := await reader.read(16384):
            writer.write(chunk)
            # 下游不能及时消费时让出事件循环，避免把连接内容无界积压。
            await writer.drain()
    except ConnectionError:
        # 观看者主动断开也会走到这里。
        # 发布成败仍由客户端退出码判定。
        pass
    finally:
        # 任一方向到达 EOF 都通知另一端释放连接。
        writer.close()


async def forward(reader, writer):
    """测试机终止 WSS，后端仅可访问同一隔离环境内的 HTTP 服务。"""
    # 使用固定回环地址，避免代理连接外部目标。
    upstream, dest = await asyncio.open_connection("127.0.0.1", 17880)
    # 同时转发请求与回复。
    # 单向顺序转发会卡住异步 ICE 通知。
    await asyncio.gather(copy(reader, dest), copy(upstream, writer))


async def source(reader, writer):
    """本机模拟 cubee-media，生成单调采集时间和不包含真实画面的 Annex B 包。"""
    try:
        # 低七位必须选择标准档。
        # 本测试分别检查 AVC 和 HEVC 的编码选择位。
        mode = await reader.readexactly(1)
        if mode not in (bytes([2]), bytes([130])):
            return
        hevc = mode[0] == 130
        # 各 NAL 使用四字节起始码。
        # 这里的短码流仅用于协议传输，不用于解码。
        # 首帧与主动恢复点提供参数集，普通帧不能用于新发布的起点。
        key = bytes.fromhex("00000001400101000000014201010000000144010100000001260180" if hevc
                            else "000000016742e01f000000016801000000016580")
        # 普通帧故意省略参数集。
        # 若发布端未请求 IDR，后续不会自然出现可用恢复点。
        delta = bytes.fromhex("00000001020180" if hevc else "000000014180")
        request = True
        # 设置帧数硬上限。
        # 即使测试进程异常停顿，数据源也不会无限发送。
        for tick in range(1000):
            payload = key if request else delta
            # 时间戳高位非零，便于检查 ARMv7 的帧头解析。
            header = struct.pack("<4sBBHQIIHHI", b"CIPC", 1, 5 if hevc else 1, int(request),
                                 (1 << 33) + tick * 33333, 33333, len(payload), 1280, 720, 0)
            # 头部与载荷在同一个流中传输。
            # 客户端不能依赖 write 和 read 一一对应。
            writer.write(header + payload)
            await writer.drain()
            # 等待下一帧的间隔同时用于接收关键帧请求。
            # 只有零字节命令可以触发恢复。
            try:
                cmd = await asyncio.wait_for(reader.read(1), 0.033)
                if cmd != bytes([0]):
                    return
                request = True
            except TimeoutError:
                # 没有请求时维持连续普通帧。
                # 不能把短等待结束判为连接断开。
                request = False
    except ConnectionError:
        pass
    finally:
        # 副路退出后释放连接，下一档位使用新的独立流。
        writer.close()


def deliver(listener, context, password, message):
    """只在隔离网络向已认证的客户端交付观看信封。"""
    sock, _ = listener.accept()
    sock.settimeout(8)
    with context.wrap_socket(sock, server_side=True) as conn, conn.makefile("rb") as stream:
        cmd, _ = mqtt_fixture.handshake(conn, stream, password, "live")
        def receive_ack(code, command=message, ok=True):
            """检查主题、请求身份和阶段，返回原始字节用于核对重投。"""
            kind, data = mqtt_fixture.packet(stream)
            # 主题来自已完成认证的连接，不能由设备任意选择。
            # 检查发布 QoS 和命令回执的独立主题。
            dest, ack = mqtt_fixture.field(data)
            assert kind == 0x32 and dest == cmd + b"/ack"
            body = json.loads(ack[2:])
            assert body["reqId"] == command["reqId"] and body["ok"] is ok
            assert body["code"] == code and body["schemaVersion"] == 1
            # 返回的包号必须匹配这一条上行。
            # 不能沿用下发命令时的包号。
            conn.sendall(b"\x40\2" + ack[:2])
            return ack[2:]

        # 首先下发一个和客户端设备不匹配的房间，不能因此启动媒体。
        # 两条拒绝请求各自使用独立身份。
        # 否则缓存会将其识别成同一请求的内容冲突。
        wrong = dict(message, reqId="wrong", mediaConnection=dict(message["mediaConnection"], room="wrong"))
        mqtt_fixture.publish(conn, cmd, wrong, 1)
        assert mqtt_fixture.packet(stream) == (0x40, b"\0\1")
        receive_ack("BAD_PAYLOAD", wrong, False)
        # 未授权明文信令必须在请求摄像头之前被拒绝。
        # 这个地址只出现在错误分支中，不允许尝试实际连接。
        cleartext = dict(message, reqId="cleartext", mediaConnection=dict(message["mediaConnection"], livekitUrl="ws://localhost"))
        mqtt_fixture.publish(conn, cmd, cleartext, 3)
        assert mqtt_fixture.packet(stream) == (0x40, bytes([0, 3]))
        receive_ack("BAD_PAYLOAD", cleartext, False)
        # 该测试从同一设备的认证主题连续投递三次。
        # 消息类型相同，房间和协议约束必须各自独立生效。
        # 先核对正式接单，再等待建轨后的完成回执。
        # 两个阶段共用一个 reqId，每条可靠消息独立确认。
        mqtt_fixture.publish(conn, cmd, message, 2)
        assert mqtt_fixture.packet(stream) == (0x40, b"\0\2")

        receive_ack("ACCEPTED")
        # 在模拟器上也给真实 DTLS 和建轨留出有限的协商窗口。
        conn.settimeout(22)
        done = receive_ack("DONE")
        # 已完成结果应当只重发一次，不能产生新的接单阶段。
        # 改变外层传输包号，保持业务身份和授权不变。
        mqtt_fixture.publish(conn, cmd, message, 4)
        assert mqtt_fixture.packet(stream) == (0x40, bytes([0, 4]))
        # 直接比较原始编码字节，可发现重投时重新生成时间戳的错误。
        assert receive_ack("DONE") == done
        # 正常终止也必须走真实 MQTT 消息，不能由测试进程直接销毁房间。
        stop = dict(schemaVersion=1, reqId="stop", type="stopLive", ts=int(time.time()),
                    payload={"sessionId": "local"})
        mqtt_fixture.publish(conn, cmd, stop, 5)
        assert mqtt_fixture.packet(stream) == (0x40, bytes([0, 5]))
        receive_ack("ACCEPTED", stop)
        receive_ack("DONE", stop)


async def run(folder):
    """临时 CA、API key 和服务端配置随隔离目录回收。"""
    # 调用脚本必须经 unshare 创建全新网络，不能更改宿主机路由或接口。
    # 父命名空间标识由 Makefile 在 unshare 前读取。
    # 二次核对隔离环境只有回环接口。
    parent = os.environ["CUBEE_PARENT_NET"]
    if os.readlink("/proc/self/ns/net") == parent or socket.if_nameindex() != [(1, "lo")]:
        raise RuntimeError("requires isolated network")
    # 没有通往外部的默认路由。
    relay = os.environ.get("CUBEE_TEST_TURN_TLS") == "1"
    # SDK 过滤文档网段的中继候选。在无出口的独立网络模拟可路由的 TURN 端点。
    import ipaddress
    node = str(ipaddress.IPv4Address(os.environ["CUBEE_TEST_PUBLIC_NODE"])) if relay else "192.0.2.10"
    for cmd in ("link set lo up", "link add test0 type dummy",
                f"address add {node}/24 dev test0", "link set test0 up"):
        # 任何一步失败均退出。
        # 不能更改为使用宿主机的正常网络。
        subprocess.run(["ip", *cmd.split()], check=True, timeout=4)

    if relay and os.environ.get("CUBEE_TEST_DELAY_SIGNAL") == "1":
        # 强制对端的 UDP 检查先于信令候选到达，验证仍能通过 TURN 建立权限。
        # 仅延迟私有回环里的两条 TCP 链路，SFU 内部媒体转发保留原路径。
        def tc(rule):
            subprocess.run(["tc", *rule.split()], check=True, timeout=4)

        tc("qdisc add dev lo root handle 1: prio bands 3 priomap" + " 0" * 16)
        tc("qdisc add dev lo parent 1:3 handle 30: netem delay 50ms")
        for port in (18443, int(os.environ.get("CUBEE_TEST_TURN_TLS_PORT", "443"))):
            for direction in ("sport", "dport"):
                tc("filter add dev lo protocol ip parent 1: prio 1 u32 match ip protocol 6 0xff "
                   f"match ip {direction} {port} 0xffff flowid 1:3")

    # 仅供隔离的信令与 TURN 端点，测试不修改系统证书库。
    cert, key = folder / "cert.pem", folder / "key.pem"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1", "-subj", "/CN=localhost",
                    "-addext", "subjectAltName=DNS:localhost,DNS:turn.cubee.test"], check=True,
                   stderr=subprocess.DEVNULL, timeout=10)
    # 临时密钥只在服务端读取。
    # 设备测试程序接收公开证书作为本轮信任根。
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    # 每次运行生成不同的服务端密钥。
    # 测试结果无需保存任何长期身份信息。
    api, secret = secrets.token_hex(12), secrets.token_hex(32)
    # 配置中的密钥仅供本次主机模拟授权方使用，禁止将其传入设备。
    config = folder / "server.yaml"
    # 显式配置本地候选和 STUN 地址。
    # 避免默认主机名在离线环境中引起解析失败。
    config.write_text("port: 17880\nbind_addresses: ['127.0.0.1']\n"
                      f"rtc:\n  node_ip: {node}\n  use_external_ip: false\n"
                      f"  stun_servers: ['{node}:17882']\n  udp_port: 17882\n  tcp_port: 17881\n"
                      f"keys:\n  '{api}': '{secret}'\n")
    # 配置位于仅当前用户可访问的临时目录中。
    # 文件也仅向所有者开放。
    if relay:
        # 测试根和解析仅挂到本进程的私有挂载命名空间，绝不改写宿主文件。
        if os.readlink("/proc/self/ns/mnt") == os.environ["CUBEE_PARENT_MNT"]:
            raise RuntimeError("private mount namespace required")
        hosts = folder / "hosts"
        hosts.write_text(f"127.0.0.1 localhost\n{node} turn.cubee.test\n")
        subprocess.run(["mount", "--bind", hosts, "/etc/hosts"], check=True)
        subprocess.run(["mount", "--bind", cert, "/etc/ssl/certs/ca-certificates.crt"], check=True)
        with config.open("a") as out:
            # 项目与上游均默认通告 443，隔离测试应让 TLS 监听端口与通告一致。
            port = int(os.environ.get("CUBEE_TEST_TURN_TLS_PORT", "443"))
            out.write(f"turn:\n  enabled: true\n  domain: turn.cubee.test\n  tls_port: {port}\n"
                      f"  cert_file: {cert}\n  key_file: {key}\n")
    config.chmod(0o600)
    # 服务端输出不落盘，测试结果仅由 C 客户端实际握手和发布状态判定。
    proc = await asyncio.create_subprocess_exec(sys.argv[1], "--config", config,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        # 先确认服务可接受连接，再签发短期授权。
        # 启动耗时不应消耗客户端的握手预算。
        for _ in range(100):
            if proc.returncode is not None:
                raise RuntimeError("local SFU exited early")
            try:
                # 仅探测本轮启动的回环监听端口。
                # 连接无需携带令牌，确认后立即关闭。
                _, probe = await asyncio.open_connection("127.0.0.1", 17880)
                probe.close()
                break
            except ConnectionRefusedError:
                await asyncio.sleep(0.05)
        else:
            raise TimeoutError("local SFU startup")
        # 只允许测试程序发布和发送数据，不向设备授予参与者管理权限。
        # Unix socket 与 TLS 证书共用本轮临时目录。
        # 两个档位顺序执行，不能同时占用副路。
        path = str(folder / "media.sock")
        # 独立模拟 MQTT Broker，使用本地任意端口并限制等待时间。
        broker = socket.socket()
        broker.bind(("127.0.0.1", 0))
        broker.listen(1)
        broker.settimeout(8)
        password = secrets.token_hex(24)
        env = dict(os.environ, CUBEE_TEST_SECRET=password)
        endpoint = f"tls://localhost:{broker.getsockname()[1]}"
        async with (await asyncio.start_server(forward, "127.0.0.1", 18443, ssl=ctx),
                    await asyncio.start_unix_server(source, path + ".live")):
            # 同时覆盖仅视频和音视频两种轨道集合。
            # 每次入房使用新连接。
            # 双端测试在同一隔离环境内建立两个独立的 C 客户端。
            # 只通过一次性环境交付令牌，进程参数和日志不包含身份凭据。
            if Path(sys.argv[-1]).name == "cubee-room-pair-test":
                # 两个独立身份处于同一测试房间，必须通过真实 SFU 交换媒体。
                # 不能用同一个参与者的本地回调冒充远端接收。
                for index in (1, 2):
                    grant = {"iss": api, "sub": f"viewer:{index}:local", "exp": int(time.time()) + 90,
                             "video": {"roomJoin": True, "room": "ipc/camera_test/local",
                                       "canPublish": True, "canSubscribe": True, "canPublishData": True}}
                    env[f"CUBEE_CLIENT_{index}"] = jwt.encode(grant, secret, algorithm="HS256")
                # 可执行文件之前可以带 QEMU 和 SDK 的 sysroot。
                # 只向测试子进程传入证书路径，目标端按主机名验证。
                pair = await asyncio.create_subprocess_exec(*sys.argv[2:], cert, env=env)
                try:
                    # 整个进程共享一次超时预算，某一代切档停住也会结束测试。
                    if await asyncio.wait_for(pair.wait(), timeout=50):
                        raise RuntimeError("room pair failed")
                finally:
                    if pair.returncode is None:
                        pair.kill()
                        await pair.wait()
                return
            for codec, audio in (("h264", "video"), ("h265", "audio")):
                # 房间名和设备身份必须与 C 端的授权快照完全一致。
                name = "ipc/camera_test/local"
                expiry = int(time.time()) + 60
                claims = {"iss": api, "sub": "device:camera_test", "exp": expiry,
                          "video": {"roomJoin": True, "room": name, "canPublish": True,
                                    "canSubscribe": True, "canPublishData": True}}
                # 只有主机模拟平台能签发 Token，设备程序只能从认证下行接收。
                grant = {"identity": claims["sub"], "purpose": "live", "sessionId": "local",
                         "room": name, "livekitUrl": "wss://localhost:18443",
                         "expiresAt": time.strftime("%Y-%m-%dT%H:%M:%S.000Z", time.gmtime(expiry)),
                         "token": jwt.encode(claims, secret, algorithm="HS256")}
                command = {"schemaVersion": 1, "reqId": secrets.token_hex(16), "type": "startLive",
                           "ts": int(time.time()), "mediaConnection": grant,
                           "payload": {"sessionId": "local", "supportedVideoCodecs": [codec]}}
                child = await asyncio.create_subprocess_exec(*sys.argv[2:], cert, codec, audio, path,
                                                            endpoint, folder / (codec + ".state"), env=env)
                try:
                    # 代理线程异步投递，WSS 服务和 Unix 媒体源可以同时运行。
                    await asyncio.to_thread(deliver, broker, ctx, password, command)
                    await asyncio.wait_for(child.wait(), timeout=35)
                    # 两个发布者各自拥有私有日志，不能把令牌写入历史操作。
                    # 完成传输确认后，持久发件箱必须为空。
                    saved = (folder / (codec + ".state")).read_text()
                    assert grant["token"] not in saved
                    state = json.loads(saved)
                    assert state["outbox"] == [] and state["closed"] == ["local"]
                    assert len(state["commands"]) == 4 and all(not c["pending"] for c in state["commands"])
                    assert [c["ack"]["code"] for c in state["commands"]] == [
                        "BAD_PAYLOAD", "BAD_PAYLOAD", "DONE", "DONE"]
                    if child.returncode:
                        raise RuntimeError(f"{codec} test exited {child.returncode}")
                finally:
                    # 只在退出路径中回收本次仍然存活的测试子进程。
                    if child.returncode is None:
                        child.kill()
                        await child.wait()
    finally:
        if "broker" in locals():
            broker.close()
        # 只终止本次创建的服务，不能按进程名清理其他工作。
        if proc.returncode is None:
            proc.terminate()
            try:
                # 优先等待服务正常清理。
                # 超时后再回收仍属于本轮验证的进程。
                await asyncio.wait_for(proc.wait(), 4)
            except TimeoutError:
                proc.kill()
                await proc.wait()


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("Python assertions must be enabled")
    with tempfile.TemporaryDirectory() as tmp:
        # 退出时自动清理生成的证书及服务配置。
        # 无须操作系统的全局配置。
        asyncio.run(run(Path(tmp)))
