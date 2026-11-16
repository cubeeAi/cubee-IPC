#!/usr/bin/env python3
"""Prepare a reviewable iTOP 64/64 boot-script patch, without deploying it."""
import argparse
import difflib
import hashlib
import json
from pathlib import Path
import tarfile

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--startup",type=Path,required=True)
    parser.add_argument("--loader",type=Path,required=True)
    parser.add_argument("--output",type=Path,required=True)
    args=parser.parse_args()
    old_startup=args.startup.read_bytes()
    old_loader=args.loader.read_bytes()
    sha=lambda data:hashlib.sha256(data).hexdigest()
    expected=("a22d44076c593ce599674d96a813e99f01c60f0264b7efff4539f358199a0103","2aa61350e2f8629a058be771b6a7bd71583a4a675986c4531dbe2ca15160c582")
    if (sha(old_startup),sha(old_loader))!=expected:
        raise SystemExit("Factory script digest differs; inspect instead of patching")
    call=b"./load3516cv610_20s_debug -i -sensor0 sc4336p"
    if old_startup.count(call)!=1 or old_loader.count(b"mmz_start=0x42000000;")!=1 or old_loader.count(b"mmz_size=96M;")!=1:
        raise SystemExit("Unexpected loader configuration")
    guard=b'''# Cubee iTOP profile: refuse overlapping Linux/MMZ ranges.
case " $(cat /proc/cmdline) " in
    *" mem=64m "*) ;;
    *) echo "Cubee: expected mem=64m; MPP startup refused" >&2; exit 1 ;;
esac

'''
    startup=old_startup.replace(b"#! /bin/sh\n\n",b"#! /bin/sh\n\n"+guard,1)
    startup=startup.replace(call,call+b" -mmz_start 0x44000000 -mmz_size 64M || exit 1",1)
    loader=old_loader.replace(b"0x42000000",b"0x44000000").replace(b"0x2000000(OS)",b"0x4000000(OS)").replace(b"32M, os mem",b"64M, os mem").replace(b"96M",b"64M").replace(b"128M-32M",b"128M-64M")
    args.output.mkdir(parents=True,exist_ok=True)
    manifest={}
    for name,old,new in [("S50_autorun",old_startup,startup),("load3516cv610_20s_debug",old_loader,loader)]:
        (args.output/name).write_bytes(new)
        diff="".join(difflib.unified_diff(old.decode().splitlines(keepends=True),new.decode().splitlines(keepends=True),fromfile=name+".original",tofile=name+".64m"))
        (args.output/(name+".patch")).write_text(diff)
        manifest[name]={"original_sha256":sha(old),"patched_sha256":sha(new),"bytes":len(new)}
    (args.output/"manifest.json").write_text(json.dumps(manifest,indent=2)+"\n")
    with tarfile.open(args.output/"memory-layout-64m.tar.gz","w:gz") as archive:
        for name in manifest:
            archive.add(args.output/name,arcname=name)
    print(json.dumps(manifest,indent=2))

if __name__=="__main__":
    main()
