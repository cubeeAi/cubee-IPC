#!/usr/bin/env python3
"""Write MAIN install metadata and executable checksums; does not package or install."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat


# digest_executable 校验 ARM32 小端 ELF 并流式计算文件摘要。
# 只接受普通文件和可执行/动态 ELF 类型，避免把主机产物写入清单。
# ELF 头也参与摘要，不仅校验后续内容。
def digest_executable(path):
    if not stat.S_ISREG(path.stat().st_mode):
        raise ValueError("executable must be a regular file")
    # 摘要覆盖完整 ELF 文件，不只包含代码段。
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        # 先核对魔数、位宽、字节序和 ARM machine 字段。
        # 类型检查允许常规可执行文件及 PIE，不接受普通目标文件。
        header = stream.read(52)
        if len(header) != 52 or header[:6] != b"\x7fELF\x01\x01" or int.from_bytes(header[18:20], "little") != 40 or int.from_bytes(header[16:18], "little") not in (2, 3):
            raise ValueError("expected a Linux ARM32 little-endian executable")
        # 被验证过的文件头同样属于内容身份。
        digest.update(header)
        # 按 1 MiB 分块计算，避免为整个可执行文件分配同等内存。
        while block := stream.read(1024 * 1024):
            digest.update(block)
    # 返回完整 SHA-256，不省略高位或截断。
    return digest.hexdigest()


# main 生成 MAIN 版本元数据与各可执行文件校验记录。
# 版本只能是无后缀的三段数字，模块不能按进程拆分。
# 本脚本不打包、不安装，也不把文件摘要冒充发布包摘要。
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--controller-binary", type=Path, required=True)
    parser.add_argument("--media-binary", type=Path, required=True)
    parser.add_argument("--version-file", type=Path, default=Path(__file__).resolve().parent.parent / "VERSION")
    parser.add_argument("--output-directory", type=Path, required=True)
    args = parser.parse_args()
    # 版本来自项目 VERSION，而非当前日期。
    version = args.version_file.read_text().strip()
    if len(version) > 100 or not re.fullmatch(r"(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)", version):
        raise ValueError("VERSION must be numeric MAJOR.MINOR.PATCH without suffixes")
    # 两个可执行文件属于同一 MAIN 发布对象。
    # 分别记录文件摘要用于实际安装校验，不能增加虚构模块。
    components = [
        {"path": "bin/cubee-ipc", "sha256": digest_executable(args.controller_binary)},
        {"path": "bin/cubee-media", "sha256": digest_executable(args.media_binary)},
    ]
    # 组件校验记录独立于平台模块清单。
    checksum_record = {
        "schemaVersion": 1,
        "moduleCode": "MAIN",
        "artifactType": "FIRMWARE",
        "version": version,
        "components": components,
    }
    # 构建标识来自规范化校验记录，同一组版本与文件得到稳定身份。
    # buildId 便于关联安装记录，不是 OTA 包签名。
    identity = hashlib.sha256(json.dumps(checksum_record, sort_keys=True, separators=(",", ":")).encode()).hexdigest()
    # 构建标识由稳定内容摘要派生。
    checksum_record["buildId"] = "files-" + identity[:16]
    # 上报清单只包含已核实的产品及芯片型号。
    # 未核实 PCB 版本和不存在的发布包摘要均不自行填入。
    inventory = {
        "hardware": {"model": "CB-CAM-001", "chipModel": "Hi3516CV610"},
        "modules": [{
            "moduleCode": "MAIN",
            "artifactType": "FIRMWARE",
            "version": version,
            "buildId": checksum_record["buildId"],
        }],
    }
    # No OTA package exists. Do not substitute a binary/config archive digest
    # for the optional module-level release-package sha256.
    args.output_directory.mkdir(parents=True, exist_ok=True)
    # 两个输出的职责与字段分别固定。
    targets = {"installed-inventory.json": inventory, "component-checksums.json": checksum_record}
    # 输出必须使用新文件，保留之前安装记录供审查或回退。
    # 每个 JSON 文件独占创建且权限 0600，不覆盖已有元数据。
    if any((args.output_directory / name).exists() for name in targets):
        raise ValueError("metadata output already exists; preserve the previous record")
    # 每份记录单独以独占方式创建。
    for name, value in targets.items():
        descriptor = os.open(args.output_directory / name, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(descriptor, "w") as stream:
            # 只写入非秘密安装元数据。
            json.dump(value, stream, indent=2)
            stream.write("\n")
    # 成功输出仍明确标记未安装。
    print(json.dumps({"version": version, "moduleCode": "MAIN", "model": "CB-CAM-001", "packageCreated": False, "installed": False}))


# 命令行入口只报告经过上下文整理的文件或参数错误。
# 导入该模块不会读取二进制、写输出或执行安装。
if __name__ == "__main__":
    try:
        main()
    # 失败以非零状态返回调用者。
    except (OSError, ValueError) as error:
        raise SystemExit(str(error))
