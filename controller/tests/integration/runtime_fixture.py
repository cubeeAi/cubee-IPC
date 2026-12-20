"""核对真实常驻入口的配置申请、可靠回执、普通遥测和正常退出。"""
import json
import os
from pathlib import Path
import secrets
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import time

from mqtt_fixture import field, handshake, packet, publish


# argv 可在实际主控路径前附加模拟器与目标运行库。
# 始终从外部启动被测进程，避免跳过命令行初始化。
def run(base, argv):
    # 设备只信任本次临时证书。测试连接不与开发机或实机共享任何身份。
    cert, key = base / "cert.pem", base / "key.pem"
    # 证书的名称约束与后续 broker 地址严格一致。
    # 只在本临时目录生成密钥，进程退出后随目录清除。
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", key, "-out", cert, "-days", "1", "-subj", "/CN=localhost",
                    "-addext", "subjectAltName=DNS:localhost"], check=True,
                   stderr=subprocess.DEVNULL, timeout=10)
    # 服务端走完整 TLS 握手，不为测试关闭证书检查。
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    # 每次生成独立认证材料，不读取开发机的设备密钥。
    secret = secrets.token_hex(24)
    # 使用最小的有效安装清单，验证启动后可靠版本上报。
    inv = base / "inventory.json"
    inv.write_text(json.dumps({"hardware": {"model": "fixture"}, "modules": [
        {"moduleCode": "MAIN", "artifactType": "FIRMWARE", "version": "1.0.1"}]}))
    cfg = base / "config.json"
    # 操作系统分配端口，允许主机与模拟器并行运行。
    # 绑定回环地址，临时服务无法从外部访问。
    with socket.socket() as broker:
        broker.bind(("127.0.0.1", 0))
        broker.listen(1)
        # 与诊断不同，常驻进程在启动时有至多三十秒随机延时。
        broker.settimeout(37)
        # 主控从本次环境变量读取认证材料。
        # 省略媒体执行路径，避免访问采集器、真实存储和系统时区。
        cfg.write_text(json.dumps({"device_id": "camera_test", "installed_inventory_file": str(inv),
            "mqtt": {"broker": f"ssl://localhost:{broker.getsockname()[1]}",
                     "secret_env": "TEST_SECRET", "ca_cert_file": str(cert)},
            "media": {"socket_path": str(base / "no-media"), "max_payload_bytes": 524288}}))
        # 常驻模式才覆盖接单分发和主动上报，短时探测不会走这些逻辑。
        with subprocess.Popen([*argv, "--config", cfg, "--connect"],
                              env=dict(os.environ, TEST_SECRET=secret)) as child:
            try:
                # 单次测试只有一个主控连接。
                # 异常重连应表现为超时或断流，不能悄悄进入新会话。
                raw, _ = broker.accept()
                # 首次完整遥测延迟在一分钟内，另留握手与调度时间。
                raw.settimeout(68)
                with tls.wrap_socket(raw, server_side=True) as conn, conn.makefile("rb") as stream:
                    # 与短时探测共用主题和身份校验。
                    cmd, resp = handshake(conn, stream, secret, "runtime")
                    check(conn, stream, cmd, resp)
                    # 先发退出信号，避免测试断开套接字触发设备新一轮重连。
                    child.send_signal(signal.SIGTERM)
                    # 常规关闭需要返回零，避免把信号强杀当作正常退出。
                    assert child.wait(timeout=8) == 0
            finally:
                # 仅回收本次启动的子进程。
                # 协议断言失败也不能遗留仍在尝试连接的主控。
                if child.poll() is None:
                    child.kill()
                    child.wait()


# conn 用于写入，stream 只负责按报文边界读取。
# 不同方向的包编号和业务进度分别断言。
def check(conn, stream, cmd, resp):
    # 允许全量状态定时器和命令在同一轮到期，按真实主题核对结果。
    seen = set()
    # 单个数据包的等待与整个业务流程分别设置截止时间。
    end = time.monotonic()+70
    while time.monotonic() < end:
        kind, data = packet(stream)
        # 无业务流量时仍须响应保活，以免随机延迟触发掉线。
        if kind == 0xc0:
            conn.sendall(b"\xd0\0")
            continue
        # 单独记录传输确认，不能把它当作直播接单成功。
        if kind == 0x40:
            seen.add(int.from_bytes(data, "big"))
        else:
            # 只允许本场景中实际会使用的两种发布等级。
            assert kind in (0x30, 0x32)
            topic, payload = field(data)
            if kind == 0x32:
                # 先应答 MQTT 包编号，再解析独立的业务正文。
                # 后续业务响应故意复用请求身份。
                conn.sendall(b"\x40\2"+payload[:2])
                payload = payload[2:]
            obj = json.loads(payload)
            # 首次上线的所有 JSON 都必须符合相同的信封版本。
            assert obj["schemaVersion"] == 1
            if topic.endswith(b"/req"):
                # 收到业务响应后不能再重试同一操作。
                assert obj["type"] == "getConfig" and "config" not in seen
                # 业务响应使用平台下发的配置周期，真实字段与设备身份都要匹配。
                # 可选字段为 null 是实板发现的合法响应形态。
                # 该分支用于回归误判空值导致的配置超时。
                response = dict(obj, ok=True, code="DONE", message=None, payload={"model": None,"deviceId": "camera_test",
                    "schemaVersion": 1, "productKey": "RNHLKVOHWCHQ", "telemetryIntervalSec": 10})
                # 响应和命令连续到达，验证同连接多主题分发。
                publish(conn, resp, response, 51)
                # 未配置媒体时仍需明确拒绝命令，不能创建真正的直播。
                publish(conn, cmd, {"schemaVersion": 1, "type": "startLive", "reqId": "trial",
                                    "ts": int(time.time()), "payload": {}}, 52)
                seen.add("config")
            elif topic == cmd+b"/ack":
                # 拒绝回执必须保留原始业务编号。
                assert not obj["ok"] and obj["code"] == "UNSUPPORTED" and obj["reqId"] == "trial"
                seen.add("ack")
            elif "versionInfo" in obj:
                # 断言版本来自临时安装清单，防止误用构建目录的版本文件。
                assert kind == 0x32 and obj["versionInfo"]["modules"][0]["version"] == "1.0.1"
                seen.add("version")
            else:
                # 普通属性使用无需确认的发布等级。
                assert kind == 0x30 and obj["notificationMode"] == "off"
                seen.add("full")
        # 必须收齐传输确认、业务结果和两种上报。
        # 不得依赖到达顺序或被测程序的日志字符串。
        if {"config", 51, 52, "full", "version", "ack"} <= seen:
            print("runtime control, subscriptions, inventory and telemetry passed")
            return
    raise TimeoutError("missing control or telemetry messages")


if __name__ == "__main__":
    # 临时数据的生存期覆盖子进程启动、握手、关闭的全部阶段。
    with tempfile.TemporaryDirectory() as directory:
        run(Path(directory), sys.argv[1:])
