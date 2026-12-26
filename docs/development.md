# 开发与验证

## 当前工作范围

`controller/` 是设备主控，`media/` 是独立媒体服务。两者都使用 C11，当前主控依赖随 ARMv7 目标一起交叉编译。固定依赖见[第三方组件](../THIRD_PARTY.md)，模块边界见[架构说明](architecture.md)。

MAIN 0.3.57 已在 CB-CAM-001 的应用 B 槽运行。主控与媒体服务须配套更新，区域设置使用[本地属性版本 2 与 CCP1 操作 7](interfaces.md#隐私遮挡与侦测区域)。主机和 QEMU 覆盖协议、文件格式及失败恢复。四档直播、事件回放、Linux 内存、MMZ 与检测恢复的[实测记录](c-controller.md)来自串口和观看端，未做断电冷启动和长时间压力测试。TF 卡存储容量与 MMZ 属于不同资源。

## 本机构建

从仓库根目录使用 Linux 或 WSL2 Bash。主控需要 Git、Make、C11 工具链、CMake 3.20+、Ninja、Python 3.12+ 和 OpenSSL 命令行工具。首次准备固定依赖需要访问上游，完成后复用 `third_party/` 内校验过的源码。每个生成目录的 `licenses/` 保留第三方声明。

```sh
make test-controller
make build-media
./build/host/cubee-ipc --config configs/device.example.json
./build/host/cubee-ipc --probe-rtc
```

`make build-controller` 单独构建主机程序，`make test-controller` 另执行 `build/controller-host/` 内的 CTest。`make build-media` 生成 `build/media-host/` 下的主机 stub，不能用于验证海思硬件。仅校验配置或运行 `--probe-rtc` 无需真实身份或平台连接。

修改存储、属性或导出时，构建后可执行以下局部回归。

```sh
ctest --test-dir build/controller-host --output-on-failure \
  -R '^controller-(config|storage|fat|maintenance|journal|properties|settings|export)$'
```

测试使用临时目录、合成 FAT 镜像及模拟设备边界。`controller-settings` 还覆盖自检失败后撤权、无卡启动后插卡、变更失败保留旧策略及日志失败时的重复轮询。

## ARMv7 交叉编译

开发机使用配套的 `gcc-20250305-arm-v01c02-linux-musleabi` 工具链。首次准备时将下方归档路径替换为本机已有的配套文件。若已安装到项目默认位置，可直接从 `source` 开始。

```sh
python3 scripts/setup-dev-env.py --toolchain-archive /path/to/gcc-20250305-arm-v01c02-linux-musleabi.tar.gz
source scripts/dev-env.sh
make build-controller-arm
make build-media-arm MPP_ROOT=/path/to/SDK/smp/a7_linux/source
make prepare-inventory
```

使用外部工具链时，可直接设置含末尾连字符的 `CROSS_COMPILE` 绝对前缀。真实媒体构建需要与内核驱动匹配的 MPP SDK、Opus 和 AAC 解码依赖，见[板卡基线](board-baseline.md)和 [SDK 资料](sdk-recovery-index.md)。

| 目标 | 产物或用途 |
| --- | --- |
| `build-controller-arm` | `build/controller-armv7/` 保存原始构建，`build/armv7/cubee-ipc` 是裁剪后的主控 |
| `build-media-arm` | `build/media-armv7/` 保存原始构建，`build/armv7/cubee-media` 是真实媒体服务 |
| `prepare-inventory` | 根据这两个 ARM 产物生成 `build/install-metadata/` 下的安装清单和组件摘要。拒绝覆盖已有记录 |
| `build-storage-probe`、`build-storage-probe-arm` | 分别生成 `build/host/cubee-storage-probe` 和 `build/armv7/cubee-storage-probe`。工具只读取存储状态 |

以上目标不会执行安装到板、重启、刷机或生成 OTA 包。实际运行 `--connect` 会访问平台并按配置恢复本地属性和设备工作，不能用于单纯检查配置。

## 模拟器和隔离房间测试

`make test-controller-arm` 使用 `build/controller-qemu/` 和对应 SDK 的 musl sysroot。若 `qemu-arm` 已在 PATH 中，可省略 `QEMU_ARM` 参数。SFU 测试另需开发机可执行的 LiveKit Server，以及允许创建用户和网络命名空间的 Linux 环境。

```sh
source scripts/dev-env.sh
export QEMU_ARM=/path/to/qemu-arm
make test-controller-arm
export LIVEKIT_SERVER=/path/to/livekit-server
make test-controller-sfu
make test-controller-arm-sfu
```

隔离测试单独启动本地 SFU，使用临时房间和测试凭据。服务端互通不能替代生产平台、实机传感器和用户客户端的联合验收。详细步骤见[C 主控复测](c-controller.md)。

## 制作 MAIN 应用包

在修改 `VERSION` 后重新构建同一版本的 ARM 主控及媒体程序。主控启动时会核对编译版本和安装清单。应用包只读取指定目录中的 `cubee-ipc`、`cubee-media`，不会收集 SN、授权码、设备密钥、配置或厂商分区镜像。

```sh
python3 scripts/prepare-ota.py --arm build/armv7 --output "build/CubeeIPC-$(cat VERSION).bin"
```

包头按小端 `<8s32sII` 编码，依次为补零的 `CBIPC01`、补零的正式三段版本、主控长度、媒体长度。随后顺序写入两个原始 ELF。上限 8 MiB。平台硬件型号选择 `CB-CAM-001`，模块选择 MAIN，安装处理器选择 firmware。只打开所需的升级方向，兼容范围应覆盖实际来源版本。

仓库的 `controller/app/ota/release.pem` 只保存 SPKI 公钥。指纹为其 DER 编码的 SHA-256。私钥独立保存在签名机，禁止进入仓库、编译目录、底包和应用包。平台生成清单后，核对包 ID、型号、版本、来源范围、操作方向、文件长度、SHA-256 和公钥指纹。用对应私钥对下载的原始清单字节签名，将 Base64 编码的 DER 签名导回平台。轮换密钥时先安排现有设备的信任迁移。

官网首刷使用官网项目的 `scripts/prepare-ipc-package.py --factory`，传入相同版本的程序、原始 NAND 资料、CA 及匹配的模型和工具。只向官网管理后台提交公共底包。设备专属的 `factory.ubi` 由平台在备货及领取流程中配对。禁止把首刷 ZIP 当作 OTA 应用包。
