#!/usr/bin/env python3
"""生成 CB-CAM-001 的 MAIN 应用包。仅写入清单允许的两个 ARM ELF。"""
import argparse
import hashlib
from pathlib import Path
import re
import struct


# 头部及两个程序的总长度必须能放入设备端暂存区。
# 不接受用户提供的压缩包或目录枚举结果，避免把授权文件和调试材料带入产物。
LIMIT = 8 * 1024 * 1024


def program(path):
    """逐个核对 ELF32 的字节序、文件类型和目标架构，拒绝链接及主机产物。"""
    if path.is_symlink() or not path.is_file() or not 52 <= path.stat().st_size <= LIMIT:
        raise ValueError("需要常规 ARM 可执行文件")
    data = path.read_bytes()
    # 允许 ET_EXEC 和 PIE，拒绝可重定位目标文件。
    kind, machine = struct.unpack_from("<HH", data, 16)
    if data[:6] != b"\x7fELF\x01\x01" or kind not in (2, 3) or machine != 40:
        raise ValueError("需要小端 ARM32 ELF")
    return data


def main():
    """用项目 VERSION 编码固定头，输出用于和服务端签名清单核对的摘要。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arm", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    version = (Path(__file__).resolve().parents[1] / "VERSION").read_text().strip()
    # 与 MAIN 实装清单使用相同的三段正式版本，设备端单段上限为九位。
    if not re.fullmatch(r"(?:0|[1-9]\d{0,8})(?:\.(?:0|[1-9]\d{0,8})){2}", version, re.ASCII):
        raise ValueError("VERSION 必须使用三段正式版本")
    ipc = program(args.arm / "cubee-ipc")
    media = program(args.arm / "cubee-media")
    # 不写时间戳、SN、路径和配置；相同输入产生相同字节。
    header = struct.pack("<8s32sII", b"CBIPC01", version.encode("ascii"), len(ipc), len(media))
    size = len(header) + len(ipc) + len(media)
    if size > LIMIT:
        raise ValueError("超过设备端单包上限")
    # 独占创建，防止覆盖已在平台签名的包。
    digest = hashlib.sha256()
    with args.output.open("xb") as stream:
        for block in (header, ipc, media):
            digest.update(block)
            stream.write(block)
    print(version, size, digest.hexdigest())


if __name__ == "__main__":
    main()
