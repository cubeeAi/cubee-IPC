#!/usr/bin/env python3
"""Prepare a reviewable iTOP 64/64 boot-script patch, without deploying it."""
import argparse
import difflib
import hashlib
import json
from pathlib import Path
import tarfile

# main 只准备可审查的 Linux 64 MiB / MMZ 64 MiB 启动补丁。
# 先核对两份原始脚本的完整摘要，再确认预期替换点数量。
# 输出修改副本、差异、摘要清单和归档，不写入设备启动区。
# 实际部署与重启仍属于单独操作。
def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--startup",type=Path,required=True)
    parser.add_argument("--loader",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    # 两份输入独立保留，差异从原始字节生成。
    # 摘要用于绑定已核实的厂家脚本版本，拒绝套用到未知变体。
    old_startup=args.startup.read_bytes()
    old_loader=args.loader.read_bytes()
    sha=lambda data:hashlib.sha256(data).hexdigest()
    expected=("a22d44076c593ce599674d96a813e99f01c60f0264b7efff4539f358199a0103","2aa61350e2f8629a058be771b6a7bd71583a4a675986c4531dbe2ca15160c582")
    if (sha(old_startup),sha(old_loader))!=expected:
        raise SystemExit("Factory script digest differs; inspect instead of patching")
    # 固定 sensor 调用与 MMZ 起点、大小必须各出现一次。
    # 前提不匹配时停止，避免宽泛替换改变其他板型。
    call=b"./load3516cv610_20s_debug -i -sensor0 sc4336p"
    if old_startup.count(call)!=1 or old_loader.count(b"mmz_start=0x42000000;")!=1 or old_loader.count(b"mmz_size=96M;")!=1:
        raise SystemExit("Unexpected loader configuration")
    # 生成的启动保护会先检查内核 mem=64m，阻止重叠内存布局继续加载。
    # 模板内容属于待交付补丁，本脚本不会执行它。
    guard=b'''# Cubee iTOP profile: refuse overlapping Linux/MMZ ranges.
case " $(cat /proc/cmdline) " in
    *" mem=64m "*) ;;
    *) echo "Cubee: expected mem=64m; MPP startup refused" >&2; exit 1 ;;
esac

'''
    # 内核 Linux 范围与媒体 MMZ 范围必须配套。
    # 补丁将 MMZ 起点移到 0x44000000，并明确指定 64 MiB。
    startup=old_startup.replace(b"#! /bin/sh\n\n",b"#! /bin/sh\n\n"+guard,1)
    startup=startup.replace(call,call+b" -mmz_start 0x44000000 -mmz_size 64M || exit 1",1)
    # 同步更新加载器的布局值与对应说明，保持启动脚本可审查。
    # 不通过修改共享默认值影响其他设备。
    loader=old_loader.replace(b"0x42000000",b"0x44000000").replace(b"0x2000000(OS)",b"0x4000000(OS)").replace(b"32M, os mem",b"64M, os mem").replace(b"96M",b"64M").replace(b"128M-32M",b"128M-64M")
    # 所有产物写入调用者选择的目录，原始输入不覆盖。
    # 每份输出同时留下原始与修改后 SHA-256，便于部署前复核。
    args.output.mkdir(parents=True,exist_ok=True)
    # 记录实际修改前后摘要，便于部署前审查。
    manifest={}
    for name,old,new in [("S50_autorun",old_startup,startup),("load3516cv610_20s_debug",old_loader,loader)]:
        (args.output/name).write_bytes(new)
        diff="".join(difflib.unified_diff(old.decode().splitlines(keepends=True),new.decode().splitlines(keepends=True),fromfile=name+".original",tofile=name+".64m"))
        (args.output/(name+".patch")).write_text(diff)
        manifest[name]={"original_sha256":sha(old),"patched_sha256":sha(new),"bytes":len(new)}
    (args.output/"manifest.json").write_text(json.dumps(manifest,indent=2)+"\n")
    # 归档只包含修改后的两份脚本，差异和清单单独保留。
    # 生成成功不表示内存方案已经写入或经板卡重启验证。
    with tarfile.open(args.output/"memory-layout-64m.tar.gz","w:gz") as archive:
        for name in manifest:
            # 归档只包含明确列出的修改文件。
            archive.add(args.output/name,arcname=name)
    # 输出清单不是板卡执行结果。
    print(json.dumps(manifest,indent=2))

if __name__=="__main__":
    main()
