# 构建只生成本地产物，不隐含部署、刷写或重启。
# 主机与 ARMv7 使用不同目录，避免误用架构。
.PHONY: help build-go build-media build-go-arm build-media-arm

# help 展示常用入口；目标执行时再检查必需变量。
help:
	@echo 'build-go        Build the host-side Go application'
	@echo 'build-media     Build the C stub backend'
	@echo 'build-storage-probe Build the read-only host storage diagnostic'
	@echo 'build-storage-probe-arm Build the read-only Linux ARMv7 storage diagnostic'
	@echo 'build-go-arm    Cross-compile the Go application for Linux ARMv7'
	@echo 'prepare-inventory Write MAIN metadata and separate executable checksums (no OTA)'
	@echo 'build-startup-net-tools Build fixed DHCP/NTP/service tools for ARM (host suffix for tests)'
	@echo 'build-media-arm CROSS_COMPILE=/path/to/prefix- MPP_ROOT=/matching/SDK/source'

# 编译主机控制器，产物位于 build/host。
# trimpath 移除开发机源码绝对路径。
build-go:
	mkdir -p build/host
	go build -trimpath -o build/host/cubee-ipc ./cmd/cubee-ipc

# 主机固定使用 stub 验证接口。
# 编译通过不表示真实硬件链路已通。
build-media:
	cmake -S media -B build/media-host -DCUBEE_MEDIA_BACKEND=stub
	cmake --build build/media-host

# 目标固定 Linux ARMv7，禁用 CGO。
# 避免链接开发机 C 库；不在此运行板端产物。
build-go-arm:
	mkdir -p build/armv7
	CGO_ENABLED=0 GOOS=linux GOARCH=arm GOARM=7 go build -trimpath -ldflags='-s -w' -o build/armv7/cubee-ipc ./cmd/cubee-ipc

# 必须指定工具链前缀和匹配 MPP_ROOT。
# 驱动、SDK 与用户库不可跨版本混用。
# 原始链接文件与 strip 后产物分别保存。
build-media-arm: build-audio-opus-arm build-playback-aac-arm

	@test -n "$(CROSS_COMPILE)" || { echo 'Set CROSS_COMPILE to the SDK compiler prefix'; exit 1; }
	@test -n "$(MPP_ROOT)" || { echo 'Set MPP_ROOT to matching SDK smp/a7_linux/source'; exit 1; }
	cmake -S media -B build/media-armv7 -DCMAKE_TOOLCHAIN_FILE=$(CURDIR)/cmake/hi3516cv610-toolchain.cmake -DCUBEE_CROSS_COMPILE=$(CROSS_COMPILE) -DCUBEE_MEDIA_BACKEND=hi3516 -DCUBEE_MPP_ROOT=$(MPP_ROOT) -DCUBEE_OPUS_PREFIX=$(CURDIR)/build/audio-opus/armv7/install
	cmake --build build/media-armv7
	mkdir -p build/armv7
	$(CROSS_COMPILE)strip -o build/armv7/cubee-media build/media-armv7/cubee-media

.PHONY: build-memory-guard build-memory-guard-arm
# 日志大小预算编译时固定，源码再次检查允许范围。
MEMORY_GUARD_MAX_FILE_BYTES ?= 131072

# C11 与严格告警用于主机工具校验。
# 构建不启动内存策略测试。
build-memory-guard:
	mkdir -p build/host
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -DCUBEE_GUARD_MAX_FILE_BYTES=$(MEMORY_GUARD_MAX_FILE_BYTES) -o build/host/cubee-memory-guard tools/board-memory-guard/main.c

# 使用匹配 SDK 编译同一份守护源码。
# 主机可执行文件不能冒充板端工具。
build-memory-guard-arm:
	@test -n "$(CROSS_COMPILE)" || { echo 'Set CROSS_COMPILE to the SDK compiler prefix'; exit 1; }
	mkdir -p build/armv7
	$(CROSS_COMPILE)gcc -std=c11 -Os -Wall -Wextra -Werror -DCUBEE_GUARD_MAX_FILE_BYTES=$(MEMORY_GUARD_MAX_FILE_BYTES) -o build/armv7/cubee-memory-guard tools/board-memory-guard/main.c

.PHONY: build-file-receiver build-file-receiver-arm
# 编译受限的公开产物接收工具。
# 构建目标不会监听端口或自动传文件。
build-file-receiver:
	mkdir -p build/host
	$(CC) -std=c11 -Os -Wall -Wextra -Werror -o build/host/cubee-file-receiver tools/board-file-receiver/main.c

# 接收器与媒体使用配套 ARM 工具链。
# 接收后仍须验证摘要再执行。
build-file-receiver-arm:
	@test -n "$(CROSS_COMPILE)" || { echo 'Set CROSS_COMPILE to the SDK compiler prefix'; exit 1; }
	mkdir -p build/armv7
	$(CROSS_COMPILE)gcc -std=c11 -Os -Wall -Wextra -Werror -o build/armv7/cubee-file-receiver tools/board-file-receiver/main.c

.PHONY: prepare-inventory

# 从真实 ARM 文件生成 MAIN 与组件校验记录。
# 此目标不安装、不生成 OTA 包。
prepare-inventory:
	python3 scripts/prepare-installed-inventory.py --go-binary build/armv7/cubee-ipc --media-binary build/armv7/cubee-media --output-directory build/install-metadata

.PHONY: build-startup-net-tools build-startup-net-tools-host
# 固定 BusyBox 源码构建板端网络与监督工具。
# 保留系统原 /bin/busybox。
build-startup-net-tools:
	python3 scripts/build-startup-net-tools.py --target armv7

# 隔离启动测试使用独立主机版本。
# 测试成功不代表板卡重启验收通过。
build-startup-net-tools-host:
	python3 scripts/build-startup-net-tools.py --target host

.PHONY: build-playback-aac-arm
# 历史回放使用固定版本 AAC 定点解码器，构建前校验原始包。
build-playback-aac-arm:
	bash scripts/build-playback-aac.sh armv7

.PHONY: build-audio-opus-arm build-audio-opus-host test-audio-c
# 标准 Opus 固定版本与摘要在脚本中核对，源码和输出均不进入仓库。
# 这些入口只在开发机构建，不打开板卡通道或安装产物。
# ARM 音频编解码库与 MPP 使用同一 musl ABI。
build-audio-opus-arm:
	python3 scripts/build-audio-opus.py --target armv7

# 主机库只用于编码回归，不能链接进 ARM 媒体程序。
build-audio-opus-host:
	python3 scripts/build-audio-opus.py --target host

# 真实 libopus 与 stub socket 两项回归均在主机隔离目录执行。
# 不执行匹配 SDK 的 AI/AO 硬件路径，也不保存人声素材。
test-audio-c: build-audio-opus-host
	cmake -S media -B build/audio-test-host -DCUBEE_MEDIA_BACKEND=stub -DCUBEE_OPUS_PREFIX=$(CURDIR)/build/audio-opus/host/install
	cmake --build build/audio-test-host
	ctest --test-dir build/audio-test-host --output-on-failure

.PHONY: build-storage-probe build-storage-probe-arm
# 录像存储诊断为独立小工具，默认只读，不安装到生产主控目录。
# 主机测试和实板诊断分别记录，不能据挂载检查宣称录像通过。
build-storage-probe:
	mkdir -p build/host
	go build -trimpath -o build/host/cubee-storage-probe ./tools/board-storage-probe

# ARM 产物与主机产物分开；无 CGO，不引入板外文件系统驱动。
# 执行前仍须核对文件摘要和板端路径。
build-storage-probe-arm:
	mkdir -p build/armv7
	CGO_ENABLED=0 GOOS=linux GOARCH=arm GOARM=7 go build -trimpath -ldflags='-s -w' -o build/armv7/cubee-storage-probe ./tools/board-storage-probe
