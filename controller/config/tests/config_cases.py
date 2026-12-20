"""离线检查配置合同。可选的迁移对照程序与被测程序读取同一份临时配置。"""
import argparse
import copy
import json
import pathlib
import subprocess
import tempfile


# 正例沿用仓库实际示例，保证默认部署文件可以通过解析。
# 生成器逐项交给被测进程，当前结果不跨下一次迭代保存。
def cases(base):
    # 一个 case 只修改一项，防止另一个字段提前触发失败。
    yield base, True
    for key, value, allowed in (
        # 主题中的分隔符会改变消息路由，设备编号只允许单个合法片段。
        # 相邻的两个长度样例检查边界是否包含 128 字节。
        ("device_id", "bad/device", False),
        ("device_id", "a"*128, True),
        ("device_id", "b"*129, False),
        ("mqtt.ca_cert_file", True, False),
        # 连接已运行媒体服务时依然需要可用的套接字名。
        # 帧上限既不能关闭限制，也不能超过 2 MiB。
        ("media.socket_path", "", False),
        ("media.max_payload_bytes", 0, False),
        ("media.max_payload_bytes", 2097153, False),
        # 示例未提供实际采集命令，单独打开录像必须失败。
        # 录像时长、预留容量和片段数量都有各自独立的范围。
        ("recording.enabled", True, False),
        ("recording.segment_seconds", 901, False),
        ("recording.reserve_bytes", 4194303, False),
        # 总容量允许超过 32 位，在 ARM 模拟器上也不能截断成小整数。
        ("recording.max_bytes", 1 << 40, True),
        ("recording.max_segments", 16385, False),
        ("recording.usage_percent", 99, False),
        # 同步周期的零表示采用默认值，和上面的帧上限语义不同。
        ("recording.sync_seconds", 0, True),
        # 路径在接触文件系统前就必须规范，且挂载点不能指向系统根目录。
        # 仅有相同的字符串前缀不足以证明录像目录属于该分区。
        ("recording.device", "/dev/../dev/mmcblk0p1", False),
        ("recording.mount_point", "/", False),
        ("recording.auto_mount", {}, False),
        ("storage.recording_root", "/mnt/mmcblk0p10/outside", False),
        # 桶名单要求完整的精确域名。
        # 重复列出已有主机也应报错，避免掩盖配置合并错误。
        ("thumbnail_upload.allowed_hosts", ["*.cos.ap-shanghai.myqcloud.com"], False),
        ("thumbnail_upload.allowed_hosts", base["thumbnail_upload"]["allowed_hosts"]*2, False),
        # 拼写错误的键不能被忽略，避免部署时误以为限制已生效。
        ("recording.unknown", 1, False),
    ):
        # 嵌套对象也须独立，否则前一项对媒体参数的修改会改变后面录像用例的结果。
        data = copy.deepcopy(base)
        obj = data
        for component in key.split(".")[:-1]:
            obj = obj[component]
        obj[key.split(".")[-1]] = value
        yield data, allowed
    # 配置检查不启动媒体。即使指定的可执行文件不存在也可校验合法规则。
    # 有效与无效示例共用一套坐标，修改几何边界和规则唯一性。
    data = copy.deepcopy(base)
    data["media"]["executable"] = "/not-an-executable"
    recording = data["recording"]
    recording.update(enabled=True, mode="events")
    # 竖直线段允许两个横坐标相等，端点完全重合时属于无效规则。
    # 一组规则中不能用同一标识重复声明检测对象。
    line = dict(id="door", behavior="lineCrossing", x1=0, x2=0, y1=0, y2=500)
    # 区域用例只相差一个坐标单位，用于验证面积阈值的开闭区间。
    # 调用方在下一次修改规则之前完成当前用例的序列化。
    for rules, allowed in (([line], True), ([line, line], False), ([dict(line, y2=0)], False),
                           ([dict(line, behavior="regionIntrusion", x2=201)], True),
                           ([dict(line, behavior="regionIntrusion", x2=200)], False)):
        recording["detection"].update(enabled=True, rules=rules)
        yield data, allowed
    # 介质身份必须完整，验证阶段不能去打开真实的分区。
    recording["detection"]["rules"] = []
    recording["auto_mount"] = dict(card_cid="a"*32, volume_id="AB123DEF",
                                    start_sector=2048, sectors=1048576)
    yield data, True
    # 保留同一张卡的 CID 和卷号，单独验证分区扇区数下限。
    recording["auto_mount"]["sectors"] = 65535
    yield data, False


# 主机和交叉编译测试共用入口。
# 模拟器及其参数由调用方和被测程序一起传入。
def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--reference")
    parser.add_argument("program", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    # 从脚本位置查找示例，避免依赖构建工具选择的当前目录。
    # 每轮覆写临时副本，源配置保持只读。
    base = pathlib.Path(__file__).resolve().parents[3] / "configs/device.example.json"
    with tempfile.TemporaryDirectory() as folder:
        path = pathlib.Path(folder) / "device.json"
        count = 0
        # 退出成功只代表离线配置有效。此处不连接任何平台。
        for count, (value, allowed) in enumerate(cases(json.loads(base.read_text())), 1):
            path.write_text(json.dumps(value))
            # 可选的对照程序接收完全相同的字节。
            # 每个程序都与预期比较，不能用两者同时失败表示兼容。
            for command in (args.program, [args.reference] if args.reference else []):
                if command:
                    # 显式限制子进程执行时间，避免意外进入常驻模式。
                    # 异常只关联用例编号和退出码，不转发完整配置。
                    result = subprocess.run([*command, "--config", path], capture_output=True, timeout=5)
                    assert result.returncode == (0 if allowed else 1), (count, command, result.returncode)
        print("configuration cases passed", count)


# 导入生成器不会启动任何本地进程。
if __name__ == "__main__":
    main()
