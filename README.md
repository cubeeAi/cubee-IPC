# cubee-IPC

Cubee IPC 摄像头设备端软件，面向海思平台，提供实时音视频、设备控制、TF 卡录像与录像回放。

项目由 **Go 主控**和 **C 媒体服务**组成，通过 Cubee 平台管理设备与观看权限，使用 LiveKit 传输音视频。当前适配 **Hi3516CV610 + SC4336P**。

## 功能概览

| 能力 | 支持情况 | 说明 |
| --- | --- | --- |
| 实时视频 | 已接入 | H.264 硬件编码，经 LiveKit 提供 Web / App 观看 |
| 监听与对讲 | 已接入 | 标准 Opus 音频、双向对讲及发送者授权 |
| TF 卡录像 | 已接入 | 全时录像与检测触发的事件录像，支持有界预录、延录、可选 AAC 音轨和循环覆盖 |
| 录像目标检测 | 已上板验证 | 640×640、3 fps，人、车辆、宠物及已配置行为随录像段结束上报。[实板记录](docs/recording-detection-20261118.md) · [0.3.10 性能对照](docs/detection-performance-0310-20261118.md) |
| 录像回放 | 设备端已实现，客户端联调中 | 本地视频 1 倍速播放、暂停、定位、恢复与停止 |
| 设备属性 | 已接入 | 时区、录像策略、存储状态及时间显示设置 |
| 运行管理 | 已接入 | 网络与校时、进程监督、日志轮转和启动信息上报 |

项目处于开发阶段。事件录像待实板联调，AEC、云录像、OTA 和 OpenIPC 整机固件集成尚未完成；回放联调与长时间稳定性验证见[相关文档](#文档)。

## 架构

```mermaid
flowchart TB
    Client["Web / App"]
    Platform["Cubee 平台<br/>设备控制 · 授权 · 录像索引"]
    RTC["LiveKit<br/>音视频与 data 通道"]

    Client <-->|业务 API| Platform
    Client <-->|观看 · 对讲 · 回放| RTC

    subgraph Device["IPC 设备"]
        Main["Go 主控<br/>控制 · 会话 · 录像管理"]
        Media["C 媒体服务<br/>采集 · 编解码 · 播放"]
        Hardware["摄像头 / 麦克风 / 扬声器"]
        TF[("TF 卡<br/>录像与时间索引")]

        Main <-->|Unix socket| Media
        Media <--> Hardware
        Main <--> TF
    end

    Platform <-->|MQTT| Main
    RTC <-->|WebRTC| Main
```

- **C 媒体服务**统一管理硬件采集、编码和音频播放，封装配套 MPP 接口。
- **Go 主控**负责设备协议、会话生命周期、已编码媒体传输和本地录像读写。
- **Cubee 平台**负责业务与授权；**LiveKit**承载媒体及实时控制数据。直播与回放共用一路观看容量。

板级参数位于 `boards/`，OpenIPC 系统集成入口位于 `firmware/openipc/`。仓库当前提供应用层组件，板卡与 SDK 配套关系见[板卡基线](docs/board-baseline.md)。

## 快速开始

### 开发环境

使用 Linux 或 WSL2，准备 Go 1.26.8+、C11 编译器、CMake 3.16+、Make 和 Python 3.12+。

板端构建还需要匹配的海思 MPP SDK 与 ARM musl 工具链。仓库固定开发环境的准备方式见[构建说明](docs/build-verification-20261116.md)和[环境准备脚本](scripts/setup-dev-env.py)。

### 主机构建与检查

```sh
git clone https://github.com/cubeeAi/cubee-IPC.git
cd cubee-IPC

make build-go
make build-media

go test -race ./...
go vet ./...
```

Go 主控产物位于 `build/host/`，主机 C 媒体构建位于 `build/media-host/`。主机媒体使用 stub 后端，用于接口开发；真实采集和播放在板端验证。

### ARMv7 构建

```sh
make build-go-arm

make build-media-arm \
  CROSS_COMPILE=/path/to/arm-v01c02-linux-musleabi- \
  MPP_ROOT=/path/to/SDK/smp/a7_linux/source

make prepare-inventory
```

板端程序输出到 `build/armv7/`，安装清单输出到 `build/install-metadata/`。构建和生成清单均不会自动部署或刷写设备。

## 配置与运行

从[配置样例](configs/device.example.json)创建本地配置：

```sh
cp configs/device.example.json configs/local.json
./build/host/cubee-ipc --config configs/local.json
```

默认运行只加载并校验配置。正式连接使用 `--connect`，需填写设备身份、MQTT 地址、媒体程序与板级配置，以及实际安装清单路径。设备密钥通过配置指定的环境变量读取，观看所需的短期 LiveKit 凭据由平台签发。

`configs/local*.json` 已加入 Git 忽略规则，用于保存本机或设备配置。设备属性定义见[物模型](configs/products/RNHLKVOHWCHQ.tsl.json)，接口约定见[协议文档](docs/interfaces.md)。

OSD 三种模式已随 MAIN 0.3.6 部署，复用现有时区及 12/24 小时制；直播和 TF 录像均已确认显示时间与 Cubee 水印，详见 [OSD 实现与验收](docs/osd-implementation-20261118.md)。

| 运行默认值 | 说明 |
| --- | --- |
| 录像许可 | 默认关闭；当前支持全时录像，事件模式保留为互斥选项 |
| 单段目标时长 | 默认 600 秒，可配置 1～900 秒，按关键帧边界切分 |
| 循环覆盖 | 默认使用 95% 容量水位，回收最早的已完成录像 |
| 时区 | 默认 `Asia/Shanghai`，录像索引始终使用 UTC |

片长是目标值；空间预算或采集中断可能使文件提前结束。录像与回放配置、恢复和覆盖行为详见[录像回放说明](docs/playback.md)。

## 代码结构

```text
cmd/cubee-ipc/       Go 主控入口
internal/           设备协议、RTC、媒体通信、录像与存储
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
| 硬件与构建 | [板卡基线](docs/board-baseline.md) · [SDK 资料](docs/sdk-recovery-index.md) · [构建说明](docs/build-verification-20261116.md) |
| 录像与回放 | [本地录像](docs/recording-implementation-20261117.md) · [设备端回放](docs/playback.md) |
| 开发与协作 | [路线图](docs/roadmap.md) · [编码规范](AGENTS.md) |

## 依赖与许可

第三方组件的来源、固定版本、许可证和 NOTICE 见 [THIRD_PARTY.md](THIRD_PARTY.md) 与 [licenses/](licenses/)。厂商 SDK 和交叉工具链由开发者自行准备，不随源码仓库分发。
