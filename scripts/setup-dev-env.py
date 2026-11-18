#!/usr/bin/env python3
"""Install pinned development tools inside the ignored third_party directory."""

import argparse
import hashlib
from pathlib import Path
import tarfile
import subprocess
import urllib.request

# 开发环境固定版本和完整摘要，下载来源与实际内容双重核对。
# 工具仅安装在被忽略的 third_party，不能作为源码产物提交。
GO_VERSION = "go1.27.4"
GO_SHA256 = "7226736c2339719cda28fbf3a54d71aa63bcefe376e98cef00034268dab24840"
TOOLCHAIN_NAME = "gcc-20250305-arm-v01c02-linux-musleabi"
TOOLCHAIN_SHA256 = "a1c21ff28e3e5ac38fa99c27fe7368010c675d092ff434df78c1ed0c4334f5ab"


# verify 流式计算归档摘要，与固定值逐字比较。
# 校验失败立即退出，不允许继续解包或执行。
# 输出只有文件名和校验结论，不打印文件内容。
def verify(path, expected):
    with path.open("rb") as source:
        actual = hashlib.file_digest(source, "sha256").hexdigest()
    # 归档存在不能代替完整内容核对。
    if actual != expected:
        raise SystemExit(f"SHA-256 mismatch: {path}")
    print(f"SHA-256 verified: {path.name}")


# extract 验证归档顶层布局并使用安全数据解包过滤。
# 目标已存在时保持原目录，并明确说明未重新验证。
# 本函数不替换已有工具链，也不自动接受厂商 EULA。
def extract(archive, destination, top_level):
    # 按固定顶层目录定位目标，不混用不同版本。
    target = destination / top_level
    if target.exists():
        print(f"Keeping existing directory (not revalidated): {target}")
        return
    destination.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, "r:gz") as source:
        # 压缩包布局异常时先拒绝，避免写出预期根目录。
        if any(Path(member.name).parts[0] != top_level for member in source.getmembers()):
            raise SystemExit(f"Unexpected archive layout: {archive}")
        source.extractall(destination, filter="data")
    print(f"Extracted: {target}")


# main 从用户提供的厂商归档和固定 Go 来源准备开发工具。
# 厂商归档先校验后解包，Go 下载先进入 .part。
# 只有完整校验成功的下载才改名为可安装归档。
# 最后通过官方命令禁用本 WSL 用户的 Go 遥测。
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--toolchain-archive", required=True, type=Path)
    args = parser.parse_args()
    # 安装根目录取自脚本位置，而非调用工作目录。
    root = Path(__file__).resolve().parent.parent
    verify(args.toolchain_archive, TOOLCHAIN_SHA256)
    extract(args.toolchain_archive, root / "third_party/toolchains", TOOLCHAIN_NAME)

    # Go 归档选择固定 Linux amd64 版本，不取 latest。
    # 已有下载也必须重新校验，缓存存在不能绕过内容验证。
    filename = f"{GO_VERSION}.linux-amd64.tar.gz"
    archive = root / "downloads" / filename
    if not archive.exists():
        archive.parent.mkdir(parents=True, exist_ok=True)
        # 失败的下载只保留 .part，不会被下次误认为正式缓存。
        # 独占创建避免意外覆盖另一轮下载留下的文件。
        partial = archive.with_suffix(archive.suffix + ".part")
        # A failed download remains a .part file and is never installed.
        with urllib.request.urlopen(f"https://go.dev/dl/{filename}", timeout=60) as response:
            with partial.open("xb") as output:
                # 下载以固定分块流式写入，限制临时内存。
                while block := response.read(1024 * 1024):
                    output.write(block)
        verify(partial, GO_SHA256)
        # 只有下载完整且摘要匹配才进入正式缓存。
        partial.rename(archive)
    # 下载后与缓存复用路径都经过同一摘要检查。
    # 安装完成仍不自动改动当前 shell，需要显式 source 环境脚本。
    verify(archive, GO_SHA256)
    extract(archive, root / "third_party/_go" / GO_VERSION, "go")
    # Explicitly disable collection/upload for this WSL user via the supported CLI.
    go = root / "third_party/_go" / GO_VERSION / "go/bin/go"
    # 遥测设置使用工具支持的正式入口。
    subprocess.run([str(go), "telemetry", "off"], check=True)
    print("Next: source scripts/dev-env.sh")


# 导入不会自动下载、解包或修改开发环境。
if __name__ == "__main__":
    main()
