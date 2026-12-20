#!/usr/bin/env python3
"""Install pinned development tools inside the ignored third_party directory."""

import argparse
import hashlib
from pathlib import Path
import tarfile

# 开发环境固定版本和完整摘要，下载来源与实际内容双重核对。
# 工具仅安装在被忽略的 third_party，不能作为源码产物提交。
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


# 开发机和实板共用的交叉编译前缀由 dev-env.sh 从固定目录读取。
# 安装只处理用户提供的厂商归档，离线也能验证。
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--toolchain-archive", required=True, type=Path)
    args = parser.parse_args()
    # 安装根目录取自脚本位置，而非调用工作目录。
    root = Path(__file__).resolve().parent.parent
    verify(args.toolchain_archive, TOOLCHAIN_SHA256)
    extract(args.toolchain_archive, root / "third_party/toolchains", TOOLCHAIN_NAME)

    print("Next: source scripts/dev-env.sh")


# 导入不会自动下载、解包或修改开发环境。
if __name__ == "__main__":
    main()
