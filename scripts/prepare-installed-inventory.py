#!/usr/bin/env python3
"""Write MAIN install metadata and executable checksums; does not package or install."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat


def digest_executable(path):
    if not stat.S_ISREG(path.stat().st_mode):
        raise ValueError("executable must be a regular file")
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        header = stream.read(52)
        if len(header) != 52 or header[:6] != b"\x7fELF\x01\x01" or int.from_bytes(header[18:20], "little") != 40 or int.from_bytes(header[16:18], "little") not in (2, 3):
            raise ValueError("expected a Linux ARM32 little-endian executable")
        digest.update(header)
        while block := stream.read(1024 * 1024):
            digest.update(block)
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--go-binary", type=Path, required=True)
    parser.add_argument("--media-binary", type=Path, required=True)
    parser.add_argument("--version-file", type=Path, default=Path(__file__).resolve().parent.parent / "VERSION")
    parser.add_argument("--output-directory", type=Path, required=True)
    args = parser.parse_args()
    version = args.version_file.read_text().strip()
    if len(version) > 100 or not re.fullmatch(r"(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)", version):
        raise ValueError("VERSION must be numeric MAJOR.MINOR.PATCH without suffixes")
    components = [
        {"path": "bin/cubee-ipc", "sha256": digest_executable(args.go_binary)},
        {"path": "bin/cubee-media", "sha256": digest_executable(args.media_binary)},
    ]
    checksum_record = {
        "schemaVersion": 1,
        "moduleCode": "MAIN",
        "artifactType": "FIRMWARE",
        "version": version,
        "components": components,
    }
    identity = hashlib.sha256(json.dumps(checksum_record, sort_keys=True, separators=(",", ":")).encode()).hexdigest()
    checksum_record["buildId"] = "files-" + identity[:16]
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
    targets = {"installed-inventory.json": inventory, "component-checksums.json": checksum_record}
    if any((args.output_directory / name).exists() for name in targets):
        raise ValueError("metadata output already exists; preserve the previous record")
    for name, value in targets.items():
        descriptor = os.open(args.output_directory / name, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(descriptor, "w") as stream:
            json.dump(value, stream, indent=2)
            stream.write("\n")
    print(json.dumps({"version": version, "moduleCode": "MAIN", "model": "CB-CAM-001", "packageCreated": False, "installed": False}))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        raise SystemExit(str(error))
