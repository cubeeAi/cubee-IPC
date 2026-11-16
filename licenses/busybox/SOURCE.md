# Startup utility sources

- BusyBox 1.38.0, GPL-2.0-only: https://www.busybox.net/downloads/busybox-1.38.0.tar.bz2
- Source SHA-256: 34f9ea6ff8636f2c9241153b9114eefa9e65674a45318ae1ef95bb5f31c53bb2
- Unmodified upstream source, separately built using tools/board-startup/net-tools.config and scripts/build-startup-net-tools.py.
- ARM static build uses the fixed GCC 10.3.0 / musl 1.2.3 vendor toolchain already recorded in docs/build-verification-20261116.md.
- musl 1.2.3 copyright: https://git.musl-libc.org/cgit/musl/plain/COPYRIGHT?h=v1.2.3

Corresponding source remains available in downloads/ and third_party/ (ignored); include source/configuration and these notices when redistributing binaries. This repository does not commit the downloaded BusyBox tree or compiled utilities.
