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

VERSION = "1.38.0"
SHA256 = "34f9ea6ff8636f2c9241153b9114eefa9e65674a45318ae1ef95bb5f31c53bb2"
URL = f"https://www.busybox.net/downloads/busybox-{VERSION}.tar.bz2"
ROOT = Path(__file__).resolve().parent.parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=["host", "armv7"], required=True)
    args = parser.parse_args()
    archive = ROOT / "downloads" / f"busybox-{VERSION}.tar.bz2"
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        with urllib.request.urlopen(URL, timeout=60) as source:
            archive.write_bytes(source.read(8 * 1024 * 1024))
    if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256:
        raise SystemExit("BusyBox source checksum mismatch")
    parent = ROOT / "third_party" / "busybox-startup"
    source = parent / f"busybox-{VERSION}"
    if not source.exists():
        parent.mkdir(parents=True, exist_ok=True)
        with tarfile.open(archive) as tar:
            tar.extractall(parent, filter="data")
    output = ROOT / "build" / "startup-net-tools" / args.target
    output.mkdir(parents=True, exist_ok=True)
    cross = os.environ.get("CROSS_COMPILE", "") if args.target == "armv7" else ""
    if args.target == "armv7" and not cross:
        raise SystemExit("source scripts/dev-env.sh before ARM build")
    os.environ["SOURCE_DATE_EPOCH"] = "1778630400"
    os.environ["KBUILD_BUILD_TIMESTAMP"] = "2026-05-13 00:00:00 +0000"
    make = ["make", "-C", str(source), f"O={output}", f"CROSS_COMPILE={cross}"]
    log_path = output / "build.log"
    with log_path.open("w") as log:
        subprocess.run(make + ["allnoconfig"], check=True, stdout=log, stderr=subprocess.STDOUT)
        config = output / ".config"
        replacements = {}
        for line in (ROOT / "tools/board-startup/net-tools.config").read_text().splitlines():
            if line.startswith("CONFIG_"):
                key, value = line.split("=", 1)
                replacements[key] = value
        lines = config.read_text().splitlines()
        for index, line in enumerate(lines):
            key = line.split("=", 1)[0] if line.startswith("CONFIG_") else line.removeprefix("# ").removesuffix(" is not set")
            if key in replacements:
                lines[index] = key + "=" + replacements.pop(key)
        lines.extend(key + "=" + value for key, value in replacements.items())
        config.write_text("\n".join(lines) + "\n")
        subprocess.run(make + ["oldconfig"], input="\n" * 4096, text=True, check=True, stdout=log, stderr=subprocess.STDOUT)
        subprocess.run(make + ["-j4"], check=True, stdout=log, stderr=subprocess.STDOUT)
    binary = output / "busybox"
    result = {"source": URL, "sourceSha256": SHA256, "target": args.target,
              "bytes": binary.stat().st_size, "sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
              "configSha256": hashlib.sha256(config.read_bytes()).hexdigest(), "license": "GPL-2.0-only"}
    (output / "manifest.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))


if __name__ == "__main__":
    main()