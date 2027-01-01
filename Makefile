# 构建只生成本地产物，不隐含部署、刷写或重启。
# 主机与 ARMv7 使用不同目录，避免误用架构。
.PHONY: help build-media build-media-arm

# help 展示常用入口；目标执行时再检查必需变量。
help:
	@echo 'build-controller / build-controller-arm  Build the C controller and install the local executable'
	@echo 'test-controller / test-controller-arm  Test C protocol and WebRTC, locally or with QEMU'
	@echo 'test-controller-sfu / test-controller-arm-sfu  Run with LIVEKIT_SERVER=/path/to/livekit-server'
	@echo 'build-media     Build the C stub backend'
	@echo 'build-storage-probe Build the read-only host storage diagnostic'
	@echo 'build-storage-probe-arm Build the read-only Linux ARMv7 storage diagnostic'
	@echo 'prepare-inventory Write MAIN metadata and separate executable checksums (no OTA)'
	@echo 'build-startup-net-tools Build fixed DHCP/NTP/service tools for ARM (host suffix for tests)'
	@echo 'build-media-arm CROSS_COMPILE=/path/to/prefix- MPP_ROOT=/matching/SDK/source'

.PHONY: prepare-controller build-controller build-controller-arm test-controller test-controller-sfu
# 首次仅拉取固定提交，以后检查已有的只读源码。
prepare-controller:
	bash scripts/prepare-controller-deps.sh

# 独立目录避免替换主控，测试包含实际本机双端连接。
build-controller: prepare-controller
	cmake -G Ninja -S controller -B build/controller-host -DCMAKE_BUILD_TYPE=MinSizeRel -DBUILD_TESTING=ON
	cmake --build build/controller-host --parallel 6
	mkdir -p build/host
	install -m 755 build/controller-host/cubee-ipc-c build/host/cubee-ipc

test-controller: build-controller
	ctest --test-dir build/controller-host --output-on-failure

# 单独运行官方 SFU 集成测试。私有 netns 不配置默认路由，退出后自动释放。
# 仅允许显式指定的主机服务，不依赖开发机已有的房间、密钥或端口。
.PHONY: test-controller-turn-tls
# 只在无外部路由、独立挂载的测试网络验证 UDP 不可达时的 TURN/TLS 媒体握手。
test-controller-turn-tls: build-controller
	@test -x "$(LIVEKIT_SERVER)"
	@test -n "$(CUBEE_TEST_PUBLIC_NODE)" || { echo 'Set CUBEE_TEST_PUBLIC_NODE for isolated TURN tests'; exit 1; }
	CUBEE_TEST_TURN_TLS=1 CUBEE_PARENT_MNT=$$(readlink /proc/self/ns/mnt) CUBEE_PARENT_NET=$$(readlink /proc/self/ns/net) unshare -Urnm -- python3 -B controller/tests/integration/sfu_fixture.py "$(LIVEKIT_SERVER)" build/controller-host/cubee-room-pair-test

test-controller-sfu: build-controller
	@test -x "$(LIVEKIT_SERVER)" || { echo 'Set LIVEKIT_SERVER to the host LiveKit Server binary'; exit 1; }
	CUBEE_PARENT_NET=$$(readlink /proc/self/ns/net) unshare -Urn -- python3 -B controller/tests/integration/sfu_fixture.py "$(LIVEKIT_SERVER)" build/controller-host/cubee-sfu-test
	CUBEE_PARENT_NET=$$(readlink /proc/self/ns/net) unshare -Urn -- python3 -B controller/tests/integration/sfu_fixture.py "$(LIVEKIT_SERVER)" build/controller-host/cubee-room-pair-test

# 同一交叉前缀编译全部 C 依赖，不引入主机 Go 或 WebRTC 二进制。
build-controller-arm: prepare-controller
	@test -n "$(CROSS_COMPILE)" || { echo 'Set CROSS_COMPILE to the SDK compiler prefix'; exit 1; }
	cmake -G Ninja -S controller -B build/controller-armv7 -DCMAKE_BUILD_TYPE=MinSizeRel -DBUILD_TESTING=ON -DCMAKE_TOOLCHAIN_FILE="$(CURDIR)/cmake/hi3516cv610-toolchain.cmake" -DCUBEE_CROSS_COMPILE="$(CROSS_COMPILE)"
	cmake --build build/controller-armv7 --parallel 6
	mkdir -p build/armv7
	"$(CROSS_COMPILE)strip" -o build/armv7/cubee-ipc build/controller-armv7/cubee-ipc-c

# 模拟器测试使用独立目录，避免将主机路径带入普通交叉编译的 CTest 配置。
# QEMU_ARM 可以指定开发机上未加入 PATH 的本地 qemu-arm。
QEMU_ARM ?= qemu-arm
.PHONY: build-controller-qemu test-controller-arm test-controller-arm-sfu
build-controller-qemu: prepare-controller
	@test -n "$(CROSS_COMPILE)" || { echo 'Set CROSS_COMPILE to the SDK compiler prefix'; exit 1; }
	@command -v "$(QEMU_ARM)" >/dev/null || { echo 'Set QEMU_ARM to qemu-arm'; exit 1; }
	@sysroot=$$("$(CROSS_COMPILE)gcc" -print-sysroot) && test -f "$$sysroot/usr/lib/ld-musl-arm.so.1" && \
	cmake -G Ninja -S controller -B build/controller-qemu -DCMAKE_BUILD_TYPE=MinSizeRel -DBUILD_TESTING=ON \
		-DCMAKE_TOOLCHAIN_FILE="$(CURDIR)/cmake/hi3516cv610-toolchain.cmake" -DCUBEE_CROSS_COMPILE="$(CROSS_COMPILE)" \
		"-DCMAKE_CROSSCOMPILING_EMULATOR=$(QEMU_ARM);-cpu;cortex-a7;-L;$$sysroot/usr"
	cmake --build build/controller-qemu --parallel 6

# CTest 启动 ARM 设备程序，开发机提供隔离的协议服务。
test-controller-arm: build-controller-qemu
	ctest --test-dir build/controller-qemu --output-on-failure

# 在同一个独立网络内运行主机版 SFU 与受模拟的 ARM 控制端。
# 业务凭据由测试服务临时创建，不取用板上配置。
test-controller-arm-sfu: build-controller-qemu
	@test -x "$(LIVEKIT_SERVER)" || { echo 'Set LIVEKIT_SERVER to the host LiveKit Server binary'; exit 1; }
	@sysroot=$$("$(CROSS_COMPILE)gcc" -print-sysroot) && \
	CUBEE_PARENT_NET=$$(readlink /proc/self/ns/net) unshare -Urn -- python3 -B controller/tests/integration/sfu_fixture.py \
		"$(LIVEKIT_SERVER)" "$(QEMU_ARM)" -cpu cortex-a7 -L "$$sysroot/usr" build/controller-qemu/cubee-sfu-test
	@sysroot=$$("$(CROSS_COMPILE)gcc" -print-sysroot) && \
	CUBEE_PARENT_NET=$$(readlink /proc/self/ns/net) unshare -Urn -- python3 -B controller/tests/integration/sfu_fixture.py \
		"$(LIVEKIT_SERVER)" "$(QEMU_ARM)" -cpu cortex-a7 -L "$$sysroot/usr" build/controller-qemu/cubee-room-pair-test

# 主机固定使用 stub 验证接口。
# 编译通过不表示真实硬件链路已通。
build-media:
	cmake -S media -B build/media-host -DCUBEE_MEDIA_BACKEND=stub
	cmake --build build/media-host

# 必须指定工具链前缀和匹配 MPP_ROOT。
# 驱动、SDK 与用户库不可跨版本混用。
# 原始链接文件与 strip 后产物分别保存。
build-media-arm: build-audio-opus-arm build-playback-aac-arm

	@test -n "$(CROSS_COMPILE)" || { echo 'Set CROSS_COMPILE to the SDK compiler prefix'; exit 1; }
	@test -n "$(MPP_ROOT)" || { echo 'Set MPP_ROOT to matching SDK smp/a7_linux/source'; exit 1; }
	cmake -S media -B build/media-armv7 -DCMAKE_BUILD_TYPE=MinSizeRel -DCMAKE_TOOLCHAIN_FILE=$(CURDIR)/cmake/hi3516cv610-toolchain.cmake -DCUBEE_CROSS_COMPILE=$(CROSS_COMPILE) -DCUBEE_MEDIA_BACKEND=hi3516 -DCUBEE_MPP_ROOT=$(MPP_ROOT) -DCUBEE_OPUS_PREFIX=$(CURDIR)/build/audio-opus/armv7/install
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
	python3 scripts/prepare-installed-inventory.py --controller-binary build/armv7/cubee-ipc --media-binary build/armv7/cubee-media --output-directory build/install-metadata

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
build-storage-probe: build-controller
	install -m 755 build/controller-host/cubee-storage-probe build/host/cubee-storage-probe

# ARM 产物与主机产物分开；诊断不引入板外文件系统驱动。
# 执行前仍须核对文件摘要和板端路径。
build-storage-probe-arm: build-controller-arm
	"$(CROSS_COMPILE)strip" -o build/armv7/cubee-storage-probe build/controller-armv7/cubee-storage-probe
