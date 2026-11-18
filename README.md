# cubee-IPC

个人自用 IPC 摄像头工程：OpenIPC Lite 系统集成、海思 C 媒体适配、Cubee MQTT 和 LiveKit 音视频传输。

目标板为 Hi3516CV610 + SC4336P，当前已固定并经正常重启验证的内存布局为 Linux 64 MiB + MMZ 64 MiB；Flash 已核实为 Winbond W25N01GVZEIG 128 MiB SPI NAND，可外挂 TF 卡。海思 MPP 为 V1.0.2.0 B051；完整 SDK 发行包版本、PCB 版本、GPIO 和音频接线仍待核对。实板资料见 [板卡基线](docs/board-baseline.md)。

## 当前内容

2026-11-16 已完成真实 SC4336P → C/Go Unix socket → LiveKit → Cubee 手机 App 的单路直播。用户确认首次观看、退出后再次观看，以及固定内存布局并正常重启后的观看均有实时画面。真实 TLS/getConfig、版本清单、按次授权、匹配停止和 MMZ 回收已记录在 [直播联调](docs/live-bringup-20261116.md)。

正式流程为 startLive → ACCEPTED → startLiveSession → 入房/发布/首帧 → DONE，容量 1；720p15 H.264 输入由海思硬件编码，Go 不解码或重编码。cameraEnabled 接通真实采集许可与停止；其余未接通硬件能力明确失败。听音与指定轨道全双工对讲已接入 0.2.0 并部署，手机 Web 远程发话时已观测 AI/AO 并行及退出回收；声学双向声音尚待验收，AEC 尚未实现。用户在 2026-11-17 后续确认直播、听音和对讲已完成，当前转入 [TF 本地录像实施任务](docs/recording-plan-20261117.md)。全时视频录像、循环覆盖和本地时间索引已随 0.3.0 部署，真实 TF 写入、最旧回收、定位及完整/分片解码通过，正在持续录像；检测和 OpenIPC 固件镜像尚未完成。见 [录像实施记录](docs/recording-implementation-20261117.md)。

Linux/MMZ 固定方案、原配置备份与回退步骤见 [内存布局](docs/memory-layout-20261116.md)。当前保持开发进程在线挂测；开机 DHCP、阿里 NTP/RTC、私有凭据和主控自启动已通过一次正常重启验证，手机直播/退出也已复验，继续受管挂测；[实际重启结果](docs/boot-acceptance-20261117.md) 区分日志修正和应用切换，断电冷启动/RTC 掉电保持尚未执行。

版本与型号规范：单一 MAIN / FIRMWARE，VERSION=0.3.0，板端已安装并持续全时录像/挂测，型号 CB-CAM-001 / 芯片 Hi3516CV610；当前安装和启动原因识别边界见 [版本上报记录](docs/version-reporting-20261116.md)。OTA 当前不做。128 条命令记录修复已部署，手机直播复验和后续挂测见 [0.1.1 部署记录](docs/command-journal-deployment-20261116.md)。

TF 已按用户明确确认准备为 FAT32，挂载到 /mnt/mmcblk0p1，1 MiB 随机文件经同步、卸载/重挂载后 SHA-256 一致，分区表和主控保持；见 [TF 准备验收](docs/tf-storage-verification-20261117.md)。录像按全时/事件互斥单选设计，两模式均循环覆盖最早已完成片段；全时视频录像、索引和最旧回收已实板跑通，远程回放仍待接入；当前挂载不代表开机自动挂载已验证。

本轮工作区新增属性/全时音视频录像和缩略图候选，尚未部署，详见 [候选接口](docs/interfaces.md#本轮属性与全时录像候选)。支持可写时区、八字段策略、存储快照、共享 AAC、录像事件和受限 COS 上传；事件/检测暂缓；用户已确认当前未安装红外外设，夜视本期不做，下发返回不支持，GPIO 扩展留待后续。

全时录像的设备端 WebRTC 回放已接入候选：独立建会、播放、暂停、拖动定位及恢复，首版本地 sd0/通道 0、无声 1 倍速；主机回归和 ARM 构建通过，平台部署与实板联调状态见 [设备端回放](docs/playback.md)。

2026-11-18 已按用户授权升级 MAIN 0.3.3 并恢复录像：默认上海时区并随普通属性上报，单段目标已设为十分钟，最大十五分钟；连续 GOP 的可播区间合并已实板验证，新增 data 控制收发及回执诊断。应用切换保留 TF 数据，未重启系统。当前限制和联调结果见 [设备端回放记录](docs/playback.md#2026-11-18-main-032--033-上板与回放诊断)。
## 目录

```text
cmd/cubee-ipc/                    Go 入口
internal/config/                  配置读取与校验
internal/cubee/                   MQTT Topic、报文和会话模型
internal/mqtt/                    TLS MQTT 传输、有界收发及本机协议测试
internal/device/                  getConfig、版本清单与控制循环
internal/audio/                   #65 会话控制、幂等与状态机
internal/rtc/                     LiveKit H.264/Opus 与指定来源订阅
internal/media/                   完整帧协议与采集子进程管理
media/include/                    C 媒体 HAL 与帧协议
media/src/                        C Unix 服务、stub 和真实 Hi3516 后端
configs/                          无凭据样例
boards/hi3516cv610-sc4336p/        板级资料
firmware/openipc/                 OpenIPC 集成入口说明
cmake/                            交叉编译工具链模板
docs/                             架构、接口和开发顺序
```

## 设计

- C 层独占 MPP 的采集、ISP、硬编码和音频设备；Opus 编解码和播放在 C 层；AEC 仅保留真实 AO 参考入口，当前 aec=false。
- Go 层通过有界 Unix socket 协议收发 H.264/Opus，接入 LiveKit 房间。
- Cubee MQTT 使用设备认证、cmd/resp/telemetry/ack/event/req；产品 RNHLKVOHWCHQ 的按次观看合同已确认，见 [服务端交接](docs/server-handoff-20261116.md)。
- 正式观看走 startLive → ACCEPTED → startLiveSession → 入房/发布/首帧准备 → DONE，容量先设为 1；手动 Token 只用于隔离媒体库调试，设备不保存 LiveKit API Secret。
- TF 应用与录像分开规划；核心应用依赖 TF 时，无卡完整工作不作承诺。

## 后续使用入口

在 WSL Ubuntu 的 Bash 中开发，需要 Go 1.26.8+、CMake 3.16+、Make、C11 编译器与 Python 3.12+。本机已固定 Go 1.27.4 和厂家 GCC 10.3.0 / musl 1.2.3；首次安装及校验命令见 [构建验证记录](docs/build-verification-20261116.md)。工具、缓存及产物均放仓库忽略目录。

```sh
source scripts/dev-env.sh
make help
make build-go
make build-media
make test-audio-c
make build-go-arm
# 实际 SDK 路径和工具链前缀确认后：
make build-media-arm CROSS_COMPILE=/path/to/arm-v01c02-linux-musleabi- MPP_ROOT=/matching/SDK/smp/a7_linux/source
```

Go/C 主机、ARMv7 和真实媒体构建已验证。默认只读取配置；--connect 要求设备密钥环境变量及描述实际安装产物的清单，配置 media.executable 后启用真实媒体控制。--probe-mqtt / --probe-hold 验证 TLS、订阅和 getConfig；--probe-media 只验证真实 C/Go 取帧和 IDR，网络/媒体运行入口与 --probe-boot 互斥。未配置真实媒体执行器时控制明确拒绝，不伪造硬件状态。依赖与许可见 [THIRD_PARTY.md](THIRD_PARTY.md)。

一年排期见 [docs/roadmap.md](docs/roadmap.md)，详细接口见 [docs/interfaces.md](docs/interfaces.md)，后续开发顺序见 [docs/development.md](docs/development.md)，长期编码规则见 [AGENTS.md](AGENTS.md)。

2026-11-17 音频开发依照 [#65](https://github.com/cubeeAi/AiBot/issues/65) 定稿，采用标准 Opus 1.5.2；新观看默认不采音，不增加 MQTT 建会或发话授权。源码、构建、缓冲上限、当前挂测保留情况与待验收项见 [音频实施记录](docs/audio-implementation-20261117.md)。Core/Web 已发布 v0.2.102，手机 App 仍待适配；这些上游状态不代替板端验收。
