#!/usr/bin/env python3
"""Build the separately installed DHCP/NTP/runit utility; never replaces /bin/busybox."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tarfile
import urllib.request

# 独立构建启动服务所需 BusyBox 工具，不替换板端 /bin/busybox。
# 版本、归档摘要与源地址固定，许可信息随 manifest 记录。
VERSION = "1.38.0"
SHA256 = "34f9ea6ff8636f2c9241153b9114eefa9e65674a45318ae1ef95bb5f31c53bb2"
URL = f"https://www.busybox.net/downloads/busybox-{VERSION}.tar.bz2"
ROOT = Path(__file__).resolve().parent.parent


# main 根据显式目标构建主机或 ARMv7 网络与监督工具。
# 源代码、下载和输出分别放入独立忽略目录。
# 本脚本只产出文件，不连接板卡、安装服务或修改网络。
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=["host", "armv7"], required=True)
    # 目标必须由调用者显式选择。
    args = parser.parse_args()
    # 下载有体积和超时限制，缓存归档同样必须通过固定 SHA-256。
    # 校验失败不继续解包，防止错误源码进入构建。
    archive = ROOT / "downloads" / f"busybox-{VERSION}.tar.bz2"
    archive.parent.mkdir(parents=True, exist_ok=True)
    # 已有缓存仍在后续重新校验。
    if not archive.exists():
        with urllib.request.urlopen(URL, timeout=60) as source:
            archive.write_bytes(source.read(8 * 1024 * 1024))
    if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256:
        raise SystemExit("BusyBox source checksum mismatch")
    # 第三方解包目录与输出分离，源码不存在时才解包。
    # data 过滤限制归档条目的路径和特殊文件类型。
    parent = ROOT / "third_party" / "busybox-startup"
    source = parent / f"busybox-{VERSION}"
    if not source.exists():
        parent.mkdir(parents=True, exist_ok=True)
        # 解包不修改系统工具目录。
        with tarfile.open(archive) as tar:
            tar.extractall(parent, filter="data")
    # host 与 armv7 使用不同输出目录，避免混用对象文件。
    # ARM 构建要求明确的 CROSS_COMPILE，不回退到主机编译器。
    output = ROOT / "build" / "startup-net-tools" / args.target
    output.mkdir(parents=True, exist_ok=True)
    cross = os.environ.get("CROSS_COMPILE", "") if args.target == "armv7" else ""
    # 缺少交叉前缀时不能自动构建主机版本。
    if args.target == "armv7" and not cross:
        raise SystemExit("source scripts/dev-env.sh before ARM build")
    # 固定构建时间输入，减少同版源码构建中的时间漂移。
    # 这只是可复现构建参数，不代表实际安装或上板时间。
    os.environ["SOURCE_DATE_EPOCH"] = "1778630400"
    os.environ["KBUILD_BUILD_TIMESTAMP"] = "2026-05-13 00:00:00 +0000"
    make = ["make", "-C", str(source), f"O={output}", f"CROSS_COMPILE={cross}"]
    log_path = output / "build.log"
    # 从 allnoconfig 开始，只启用仓库明确列出的工具与能力。
    # 完整命令输出进入构建日志，失败由 subprocess 直接终止。
    with log_path.open("w") as log:
        subprocess.run(make + ["allnoconfig"], check=True, stdout=log, stderr=subprocess.STDOUT)
        # 只修改独立输出配置，不覆盖上游源码默认值。
        config = output / ".config"
        # 配置覆盖仅接受 CONFIG_ 条目，不把说明注释当成配置。
        # 已有禁用项和已启用项都按键名替换，剩余键追加到末尾。
        replacements = {}
        for line in (ROOT / "tools/board-startup/net-tools.config").read_text().splitlines():
            if line.startswith("CONFIG_"):
                key, value = line.split("=", 1)
                replacements[key] = value
        # 保留未覆盖项的 allnoconfig 基线。
        lines = config.read_text().splitlines()
        for index, line in enumerate(lines):
            key = line.split("=", 1)[0] if line.startswith("CONFIG_") else line.removeprefix("# ").removesuffix(" is not set")
            if key in replacements:
                lines[index] = key + "=" + replacements.pop(key)
        # 配置清单中新键也须显式写入。
        lines.extend(key + "=" + value for key, value in replacements.items())
        config.write_text("\n".join(lines) + "\n")
        # oldconfig 统一补全依赖默认值，再进行实际编译。
        # 交叉验证不能运行 ARM 产物来冒充主机测试。
        subprocess.run(make + ["oldconfig"], input="\n" * 4096, text=True, check=True, stdout=log, stderr=subprocess.STDOUT)
        subprocess.run(make + ["-j4"], check=True, stdout=log, stderr=subprocess.STDOUT)
    # 产物摘要只对实际构建结果计算。
    binary = output / "busybox"
    # manifest 记录实际二进制和最终配置的摘要与产物体积。
    # 数据来自本次输出，不填入理论资源数字或部署结论。
    result = {"source": URL, "sourceSha256": SHA256, "target": args.target,
              "bytes": binary.stat().st_size, "sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
              "configSha256": hashlib.sha256(config.read_bytes()).hexdigest(), "license": "GPL-2.0-only"}
    (output / "manifest.json").write_text(json.dumps(result, indent=2) + "\n")
    # 结构化输出可供后续打包器核对。
    print(json.dumps(result))


if __name__ == "__main__":
    main()