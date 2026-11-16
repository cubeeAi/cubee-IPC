#!/usr/bin/env python3
"""Install pinned development tools inside the ignored third_party directory."""

import argparse
import hashlib
from pathlib import Path
import tarfile
import subprocess
import urllib.request

GO_VERSION = "go1.27.4"
GO_SHA256 = "7226736c2339719cda28fbf3a54d71aa63bcefe376e98cef00034268dab24840"
TOOLCHAIN_NAME = "gcc-20250305-arm-v01c02-linux-musleabi"
TOOLCHAIN_SHA256 = "a1c21ff28e3e5ac38fa99c27fe7368010c675d092ff434df78c1ed0c4334f5ab"


def verify(path, expected):
    with path.open("rb") as source:
        actual = hashlib.file_digest(source, "sha256").hexdigest()
    if actual != expected:
        raise SystemExit(f"SHA-256 mismatch: {path}")
    print(f"SHA-256 verified: {path.name}")


def extract(archive, destination, top_level):
    target = destination / top_level
    if target.exists():
        print(f"Keeping existing directory (not revalidated): {target}")
        return
    destination.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, "r:gz") as source:
        if any(Path(member.name).parts[0] != top_level for member in source.getmembers()):
            raise SystemExit(f"Unexpected archive layout: {archive}")
        source.extractall(destination, filter="data")
    print(f"Extracted: {target}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--toolchain-archive", required=True, type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    verify(args.toolchain_archive, TOOLCHAIN_SHA256)
    extract(args.toolchain_archive, root / "third_party/toolchains", TOOLCHAIN_NAME)

    filename = f"{GO_VERSION}.linux-amd64.tar.gz"
    archive = root / "downloads" / filename
    if not archive.exists():
        archive.parent.mkdir(parents=True, exist_ok=True)
        partial = archive.with_suffix(archive.suffix + ".part")
        # A failed download remains a .part file and is never installed.
        with urllib.request.urlopen(f"https://go.dev/dl/{filename}", timeout=60) as response:
            with partial.open("xb") as output:
                while block := response.read(1024 * 1024):
                    output.write(block)
        verify(partial, GO_SHA256)
        partial.rename(archive)
    verify(archive, GO_SHA256)
    extract(archive, root / "third_party/_go" / GO_VERSION, "go")
    # Explicitly disable collection/upload for this WSL user via the supported CLI.
    go = root / "third_party/_go" / GO_VERSION / "go/bin/go"
    subprocess.run([str(go), "telemetry", "off"], check=True)
    print("Next: source scripts/dev-env.sh")


if __name__ == "__main__":
    main()
