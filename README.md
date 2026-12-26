# CubeeIPC · 桌面网络摄像头

[English](README_EN.md) · [快速开始](#快速开始) · [硬件](docs/board-baseline.md) · [开发与测试](docs/development.md) · [协议](docs/interfaces.md) · [参与贡献](CONTRIBUTING.md)

CubeeIPC 是运行在 **海思 Hi3516CV610 + SC4336P** 上的摄像头应用。它把音视频实时传给观看端，在 TF 卡上保存全时或事件录像，还能按时间回看和导出片段。主控与媒体服务均使用 C11，目标系统为 ARMv7 Linux musl。

| 桌面机身 | 机头内部 |
| :---: | :---: |
| ![CubeeIPC R3 白色机身与可调转轴](docs/images/r3.webp) | ![背面视角的镜头板、排线和拾音器](docs/images/inside.webp) |

*R3 外壳设计渲染图。镜头、拾音器与走线为装配示意。*

**第一次来，建议先在 Linux 上跑主机测试。** 无需开发板、摄像头或 Cubee 账号。实机运行需要匹配的海思 SDK、已启动的板卡系统和兼容的服务端。仓库提供设备应用源码，不含整机刷机镜像、检测模型、平台后端、设备身份或密钥。

## 快速开始

在 Linux 或 WSL2 的 Bash 中准备 Git、Make、CMake 3.20+、Ninja、C11 编译器、Python 3.12+ 和 OpenSSL 命令行工具。第一次构建需要联网拉取[固定版本的依赖](scripts/prepare-controller-deps.sh)。后续构建可复用已验证的本地依赖。

```sh
git clone https://github.com/cubeeAi/cubee-IPC.git
cd cubee-IPC
make test-controller
make build-media
ctest --test-dir build/media-host --output-on-failure
./build/host/cubee-ipc --config configs/device.example.json
./build/host/cubee-ipc --probe-rtc
```

两组测试通过后，最后两条命令分别校验示例配置和本地 WebRTC 协商能力。正常时能看到以下输出。

```text
configuration loaded device_id=ipc-example-001
Local LiveKit protobuf and WebRTC offers: H264 H265 Opus SCTP
```

主机媒体服务使用 stub 后端。测试能检查协议、文件格式和部分异常恢复，无法验证镜头采集、硬件编码或真实对讲。要验证跨端链路，继续阅读[开发与验证](docs/development.md)。

## 选择下一步

| 目标 | 需要准备 | 入口 |
| --- | --- | --- |
| 在电脑上修改功能 | 主机依赖和合成测试数据 | [主控](controller/README.md) · [贡献指南](CONTRIBUTING.md) |
| 在板上采集和编码 | 匹配的内核、MPP、SC4336P 模组与 ARM musl 工具链 | [硬件基线](docs/board-baseline.md) · [构建说明](docs/development.md#armv7-交叉编译) |
| 实时观看与控制 | 已授权设备身份、MQTT 服务、兼容平台和 LiveKit | [通信与媒体协议](docs/interfaces.md) · [配置样例](configs/device.example.json) |
| TF 卡录像和回看 | 已备份的 FAT32 卡、录像许可，目标检测另需兼容模型 | [录像和回放](docs/playback.md) · [片段导出](docs/recording-export-webrtc.md) |

## 功能与验收范围

[MAIN 0.3.57](docs/c-controller.md#main-0357-实板升级) 已在 CB-CAM-001 上完成实板短测。[遮挡实测](docs/vpss-cover-20261221.md)记录了主副路、封面、侦测输入与媒体重启后的首帧。

| 能力 | 当前实现 |
| --- | --- |
| [隐私与侦测区域](docs/interfaces.md#隐私遮挡与侦测区域) | VPSS 最多遮挡 4 个矩形，侦测支持 4 个多边形，隐私区域优先 |
| 直播与对讲 | LiveKit 观看、Opus 监听和对讲，校验房间与发话者身份 |
| 录像与检测 | 全时或事件录像，预录、延录、AAC 音轨、目标检测、时间索引和循环覆盖 |
| 回放与导出 | 按时间查找录像，处理播放、暂停、定位和停止。导出经独立数据房间传送授权片段 |
| TF 卡管理 | 读取容量与卷身份，按授权自动挂载、检查 FAT32、删除录像或格式化指定分区 |
| 控制与属性 | MQTT 接单与重放、隐私许可、录像与检测策略、时区和显示设置 |
| 运行管理 | 设备状态与版本上报，配套网络、校时、进程监督和日志工具 |

### 观看时的 AI 检测

启用录像和检测后，支持 H.265 的观看端默认复用 1440p 录像主路。**回放 TF 卡上的历史录像不会主动暂停实时检测**，回放画质由录像文件决定。

| 观看场景 | 实时检测 |
| --- | --- |
| 不观看、回放录像、直播 360p 或 720p | 继续运行 |
| 直播 1440p，复用 H.265 主路 | 继续运行 |
| 手动选择 1080p，或选择需单独编码的 1440p | 暂停，期间无法触发依赖检测的新事件 |

切回主路、360p、720p 或关播后，设备会按原设置自动恢复检测。若可用内存仍低于保护阈值，恢复会推迟。详见[画质与编码规则](docs/interfaces.md#直播画质控制)和[实板数据](docs/c-controller.md#main-0355-实板验收)。

MAIN 应用支持[签名 OTA 和失败恢复](docs/interfaces.md#main-应用升级)。Hi3516 已启用声学回声消除，实际效果和长期稳定性仍待验证。云录像和 OpenIPC 整机固件集成尚未实现。

## 架构

```mermaid
flowchart TB
    Client["Web / App"]
    Platform["Cubee 平台<br/>设备控制 · 授权 · 录像索引"]
    RTC["LiveKit<br/>音视频与 data 通道"]

    Client <-->|业务 API| Platform
    Client <-->|观看 · 对讲 · 回放| RTC

    subgraph Device["IPC 设备"]
        Main["C 主控<br/>控制 · 会话 · 录像管理"]
        Media["C 媒体服务<br/>采集 · 编解码 · 播放"]
        Model[("板载存储<br/>检测模型")]
        Hardware["摄像头 / 麦克风 / 扬声器"]
        TF[("TF 卡<br/>录像与时间索引")]

        Main <-->|Unix socket| Media
        Model --> Media
        Media <--> Hardware
        Main <--> TF
    end

    Platform <-->|MQTT| Main
    RTC <-->|WebRTC| Main
```

- **C 媒体服务**统一管理硬件采集、编码和音频播放，封装配套 MPP 接口。
- **C 主控**负责平台协议、会话、编码帧传输和本地录像读写。检测模型位于板载 `/etc/cubee/models/recording-640.om`，更换或格式化 TF 卡不会删除该模型。
- **Cubee 平台**负责业务与授权。**LiveKit**承载媒体及实时控制数据。直播与回放共用一路观看容量。

板级参数位于 `boards/`，OpenIPC 系统集成入口位于 `firmware/openipc/`。仓库当前提供应用层组件，板卡与 SDK 配套关系见[板卡基线](docs/board-baseline.md)。

## ARMv7 构建

准备与板卡匹配的 ARM musl 工具链和海思 MPP SDK。以下命令使用[开发环境脚本](scripts/setup-dev-env.py)已经安装的工具链。实际归档、SDK 路径、QEMU 和隔离 SFU 验证见[开发说明](docs/development.md)。

```sh
source scripts/dev-env.sh
make build-controller-arm
make build-media-arm MPP_ROOT=/path/to/SDK/smp/a7_linux/source
make prepare-inventory
```

板端产物为 `build/armv7/cubee-ipc` 与 `build/armv7/cubee-media`。安装清单写入 `build/install-metadata/`，遇到已有清单会拒绝覆盖。上述命令只生成本地产物。

## 配置与运行

首次运行可复制[配置样例](configs/device.example.json)进行离线校验。

```sh
cp configs/device.example.json configs/local.json
./build/host/cubee-ipc --config configs/local.json
```

未给出运行模式时只校验配置。`--connect` 会使用真实的设备身份、安装清单、MQTT 地址和配置指定的密钥环境变量。启用设备控制还需提供 `control_state_file`、媒体可执行文件及板级配置。启动时会恢复隐私许可和设备属性，可能写入系统时区并启动采集。短期入房凭据由平台签发。

`configs/local*.json` 已加入 Git 忽略规则，用于保存本机或设备配置。设备属性定义见[物模型](configs/products/RNHLKVOHWCHQ.tsl.json)，接口约定见[协议文档](docs/interfaces.md)。

OSD 支持关闭、时间、时间与水印三种模式，沿用时区及 12/24 小时制。

| 运行默认值 | 说明 |
| --- | --- |
| 录像许可 | 样例默认关闭。全时与事件模式二选一 |
| 单段目标时长 | 默认 600 秒，可配置 1～900 秒，按关键帧边界切分 |
| 循环覆盖 | 默认使用 95% 容量水位，回收最早的已完成录像 |
| 时区 | 默认 `Asia/Shanghai`，录像索引始终使用 UTC |

片长是目标值。空间预算或采集中断可能使文件提前结束。录像与回放配置、恢复和覆盖行为详见[录像回放说明](docs/playback.md)。

## 代码结构

```text
controller/app/     主控命令行、常驻会话与消息调度
controller/         协议、属性、RTC、媒体接入、录像、回放、导出和存储
media/              C 媒体服务与硬件后端
configs/            配置样例与物模型
boards/             板级适配资料
firmware/openipc/   OpenIPC 集成入口
scripts/            开发环境与构建脚本
tools/              板端诊断与运行维护工具
docs/               设计、协议与验证记录
```

## 文档

| 主题 | 入口 |
| --- | --- |
| 设计与接口 | [系统架构](docs/architecture.md) · [通信与媒体协议](docs/interfaces.md) |
| 硬件与构建 | [板卡基线](docs/board-baseline.md) · [SDK 资料](docs/sdk-recovery-index.md) · [构建与测试](docs/development.md) · [C 主控复测](docs/c-controller.md) |
| 录像与回放 | [本地录像](docs/interfaces.md#本地录像接口) · [设备端回放](docs/playback.md) |
| 开发与协作 | [路线图](docs/roadmap.md) · [编码规范](AGENTS.md) |

## 参与项目

遇到问题可先查阅[贡献指南](CONTRIBUTING.md)，再提交包含最小复现步骤的 [Issue](https://github.com/cubeeAi/cubee-IPC/issues)。涉及设备访问、音视频或凭据的安全问题请按[安全报告说明](SECURITY.md)私下反馈。

部分历史记录引用了需要权限的上游平台仓库和开发机路径。构建与协议请以本仓库的[开发说明](docs/development.md)、[接口约定](docs/interfaces.md)和配置样例为准。

## 依赖与许可

Copyright 2026 CubeeIPC contributors. 本项目自有代码与文档采用 [Apache License 2.0](LICENSE)，署名见 [NOTICE](NOTICE)。

第三方组件的来源、固定版本、许可证和 NOTICE 见 [THIRD_PARTY.md](THIRD_PARTY.md) 与 [licenses/](licenses/)。厂商 SDK 和交叉工具链由开发者自行准备，不随源码仓库分发。
