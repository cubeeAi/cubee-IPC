.PHONY: help build-go build-media build-go-arm build-media-arm

help:
	@echo 'build-go        Build the host-side Go application'
	@echo 'build-media     Build the C stub backend'
	@echo 'build-go-arm    Cross-compile the Go application for Linux ARMv7'
	@echo 'prepare-inventory Write MAIN metadata and separate executable checksums (no OTA)'
	@echo 'build-startup-net-tools Build fixed DHCP/NTP/service tools for ARM (host suffix for tests)'
	@echo 'build-media-arm CROSS_COMPILE=/path/to/prefix- MPP_ROOT=/matching/SDK/source'

build-go:
	mkdir -p build/host
	go build -trimpath -o build/host/cubee-ipc ./cmd/cubee-ipc

build-media:
	cmake -S media -B build/media-host -DCUBEE_MEDIA_BACKEND=stub
	cmake --build build/media-host

build-go-arm:
	mkdir -p build/armv7
	CGO_ENABLED=0 GOOS=linux GOARCH=arm GOARM=7 go build -trimpath -ldflags='-s -w' -o build/armv7/cubee-ipc ./cmd/cubee-ipc

build-media-arm:
	@test -n "$(CROSS_COMPILE)" || { echo 'Set CROSS_COMPILE to the SDK compiler prefix'; exit 1; }
	@test -n "$(MPP_ROOT)" || { echo 'Set MPP_ROOT to matching SDK smp/a7_linux/source'; exit 1; }
	cmake -S media -B build/media-armv7 -DCMAKE_TOOLCHAIN_FILE=$(CURDIR)/cmake/hi3516cv610-toolchain.cmake -DCUBEE_CROSS_COMPILE=$(CROSS_COMPILE) -DCUBEE_MEDIA_BACKEND=hi3516 -DCUBEE_MPP_ROOT=$(MPP_ROOT)
	cmake --build build/media-armv7
	mkdir -p build/armv7
	$(CROSS_COMPILE)strip -o build/armv7/cubee-media build/media-armv7/cubee-media

.PHONY: build-memory-guard build-memory-guard-arm
MEMORY_GUARD_MAX_FILE_BYTES ?= 131072

build-memory-guard:
	mkdir -p build/host
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -DCUBEE_GUARD_MAX_FILE_BYTES=$(MEMORY_GUARD_MAX_FILE_BYTES) -o build/host/cubee-memory-guard tools/board-memory-guard/main.c

build-memory-guard-arm:
	@test -n "$(CROSS_COMPILE)" || { echo 'Set CROSS_COMPILE to the SDK compiler prefix'; exit 1; }
	mkdir -p build/armv7
	$(CROSS_COMPILE)gcc -std=c11 -Os -Wall -Wextra -Werror -DCUBEE_GUARD_MAX_FILE_BYTES=$(MEMORY_GUARD_MAX_FILE_BYTES) -o build/armv7/cubee-memory-guard tools/board-memory-guard/main.c

.PHONY: build-file-receiver build-file-receiver-arm
build-file-receiver:
	mkdir -p build/host
	$(CC) -std=c11 -Os -Wall -Wextra -Werror -o build/host/cubee-file-receiver tools/board-file-receiver/main.c

build-file-receiver-arm:
	@test -n "$(CROSS_COMPILE)" || { echo 'Set CROSS_COMPILE to the SDK compiler prefix'; exit 1; }
	mkdir -p build/armv7
	$(CROSS_COMPILE)gcc -std=c11 -Os -Wall -Wextra -Werror -o build/armv7/cubee-file-receiver tools/board-file-receiver/main.c

.PHONY: prepare-inventory

prepare-inventory:
	python3 scripts/prepare-installed-inventory.py --go-binary build/armv7/cubee-ipc --media-binary build/armv7/cubee-media --output-directory build/install-metadata

.PHONY: build-startup-net-tools build-startup-net-tools-host
build-startup-net-tools:
	python3 scripts/build-startup-net-tools.py --target armv7

build-startup-net-tools-host:
	python3 scripts/build-startup-net-tools.py --target host
