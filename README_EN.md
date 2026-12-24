# CubeeIPC

[简体中文](README.md) · [Quick start](#quick-start) · [Hardware](docs/board-baseline.md) · [Contributing](CONTRIBUTING.md) · [Security](SECURITY.md)

CubeeIPC is a C11 camera application for **HiSilicon Hi3516CV610 and SC4336P** on ARMv7 Linux with musl. It streams live audio and video over WebRTC, records continuously or on events to a microSD card, and supports timeline playback and clip export.

| Desktop enclosure | Camera and microphone |
| :---: | :---: |
| ![R3 enclosure with adjustable hinge](docs/images/r3.webp) | ![Rear view of camera board and microphone](docs/images/inside.webp) |

*R3 enclosure renders. Electronics and cable routing are illustrative.*

Start on a Linux host without a device or account. Running on hardware requires a working board OS, a matching vendor SDK and compatible services. The repository provides application source. It does not ship a flashable OS image, the detection model, a backend, device identities or credentials.

## Quick start

Use Bash on Linux or WSL2 with Git, Make, CMake 3.20+, Ninja, a C11 compiler, Python 3.12+ and the OpenSSL CLI. The first controller build downloads [pinned dependencies](scripts/prepare-controller-deps.sh). Subsequent builds can reuse verified checkouts.

```sh
git clone https://github.com/cubeeAi/cubee-IPC.git
cd cubee-IPC
make test-controller
make build-media
ctest --test-dir build/media-host --output-on-failure
./build/host/cubee-ipc --config configs/device.example.json
./build/host/cubee-ipc --probe-rtc
```

Both test suites should pass. The last two commands validate a sample configuration and generate local WebRTC offers without connecting to a platform.

```text
configuration loaded device_id=ipc-example-001
Local LiveKit protobuf and WebRTC offers: H264 H265 Opus SCTP
```

The host media service uses a stub. Camera capture, hardware encoding, audio quality and sustained operation require separate board tests.

## Hardware and services

The reference board has 128 MiB RAM split between Linux and the media subsystem, 128 MiB SPI NAND and wired Ethernet. See the [board baseline](docs/board-baseline.md) before choosing an SDK. Use an ARM musl toolchain and MPP libraries matching the kernel drivers. Obtain these from the board vendor under their own terms.

```sh
export CROSS_COMPILE=/path/to/toolchain/bin/arm-v01c02-linux-musleabi-
make build-controller-arm
make build-media-arm MPP_ROOT=/path/to/SDK/smp/a7_linux/source
make prepare-inventory
```

Replace both paths first. The ARM builds produce `build/armv7/cubee-ipc` and `build/armv7/cubee-media`. Inventory generation writes to `build/install-metadata/` and refuses to overwrite existing records. These commands do not install anything on a device.

- **Media service** owns capture and encoding through the hardware backend. The controller reads encoded frames and manages recording, playback and media sessions.
- **Live sessions** require a compatible control plane, MQTT and LiveKit. The platform authorizes participants and issues short-lived room credentials. A LiveKit server alone cannot provision a device.
- **Storage** uses a FAT32 microSD card. Back up existing data before testing. Recording permission is off in the example. For detection, supply a compatible model on the board separately.
- **Privacy** supports four rectangular masks and four polygonal detection zones. Masks take priority. Separately encoded 1080p or 1440p live streams can pause detection. Playback alone does not.
- **Status** — the reference board has been tested with live streaming, event recording and playback. Long-duration stability, acoustic echo cancellation, cloud recording, OTA and full OpenIPC image integration remain open work.

Keep real credentials out of tracked files. The [sample](configs/device.example.json) describes the expected configuration. Use ignored `configs/local*.json` files and inject secrets through the configured environment. Running with `--connect` can start capture and apply device settings.

## Further reading

Detailed engineering notes are in Chinese. Start with the [architecture](docs/architecture.md), [protocols](docs/interfaces.md), [build and test guide](docs/development.md) and [playback design](docs/playback.md). Check the [contribution guide](CONTRIBUTING.md) before opening a pull request. Report security issues [privately](SECURITY.md).

## License

Copyright 2026 CubeeIPC contributors. Original code and documentation are available under the [Apache License 2.0](LICENSE). See [NOTICE](NOTICE), [third-party components](THIRD_PARTY.md) and [licenses](licenses/) for separate terms and attribution.
