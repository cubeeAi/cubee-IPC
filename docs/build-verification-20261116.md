# 2026-11-16 开发环境与构建验证

本页为第一阶段环境记录，最新状态另见 [SDK 索引](sdk-recovery-index.md)、[MQTT 验证](mqtt-verification-20261116.md) 和 [串口接续](board-session-20261116.md)。

本轮按 [今日计划](work-plan-20261116.md) 完成接续文档/源码检查和交叉编译环境准备。以下为实际执行结果；没有连接板卡或平台，没有验证真实媒体链路。

## 源码与接口检查

- 已读取 AGENTS.md、板卡基线、服务端交接、今日计划、接口约定，以及全部现有 C/Go 骨架、构建入口和开发说明。
- MQTT / LiveKit 构造函数仍返回未实现；C 的 stub / hi3516 后端仍返回 -ENOSYS。未接入 MPP 头文件、库、采集器或 Unix server。
- README 和架构文档的旧“建会待对齐/手动 Token 主流程”描述已更新为固定服务端合同：startLive → ACCEPTED → startLiveSession → 入房/发布/首帧准备 → DONE。容量先设为 1，准备态占容量。此次只更新说明，没有实现这些服务。
- 整理记录期间，接续文档并行补充了完整 Release 资料包（18 个文件）。已保留该改动并补读更新后的交接记录与包内根 README；未安装或运行桌面 demo。后续实现优先使用该完整包，早先五文件快照保留作合同对照。
- 当前工作目录没有 .git 元数据，git status 报 not a git repository；未初始化仓库或操作其他仓库。修改前保存 32 个现有文件的 SHA-256 清单，文档修改前另存原文与差异。

## 本机环境

| 项目 | 实测结果 |
| --- | --- |
| 开发机 | WSL Ubuntu 26.04.1 LTS，x86_64 |
| 主机 GCC | 15.2.0 |
| CMake / Make | 4.2.3 / 4.4.1 |
| Python | 3.14.4；安装脚本要求 Python 3.12+ |
| Go | go1.27.4 linux/amd64，固定版本，不自动追随新版本 |
| 交叉 GCC | 10.3.0，发行标识 musl-1.2.3 linux-5.10 CS71.2.10.5.B002，2025-03-05 12:00:00 |
| Binutils | 2.41 |
| 目标三元组 | arm-linux-musleabi；厂家命令前缀为 arm-v01c02-linux-musleabi- |
| 编译器默认值 | Cortex-A7、Thumb、softfp、armv7ve+simd；未额外注入浮点 ABI 参数 |

路径相对工程根目录：

- 交叉工具链：third_party/toolchains/gcc-20250305-arm-v01c02-linux-musleabi/arm-v01c02-linux-musleabi-gcc/。
- sysroot：上述目录中的 target/，已用 -print-sysroot 查询并解析。
- Go：third_party/_go/go1.27.4/go/。使用下划线目录，避免 Go 的 ./... 包扫描进入工具链自带源码。
- 开发缓存：build/cache/，包括 GOPATH、GOCACHE、GOMODCACHE、GOTMPDIR。
- 产物与验证日志：build/。这些目录均已有忽略规则；未提交工具链、SDK、压缩包或二进制。

工具链的发行标识与板卡基线相符，只证明本机编译器版本已核对；尚未证明 MPP 头文件/库/驱动 ABI 配套或产物可在实板运行。

## 来源、版本与校验

| 文件 | 来源 | SHA-256 |
| --- | --- | --- |
| gcc-20250305-arm-v01c02-linux-musleabi.tgz | 用户本机厂家资料“基础资料/05_iTOP-Hi3516CV610开发板交叉编译器” | a1c21ff28e3e5ac38fa99c27fe7368010c675d092ff434df78c1ed0c4334f5ab |
| go1.27.4.linux-amd64.tar.gz | [Go 官方下载](https://go.dev/dl/)，从 [官方 JSON 清单](https://go.dev/dl/?mode=json) 读取版本与校验值后固定 | 7226736c2339719cda28fbf3a54d71aa63bcefe376e98cef00034268dab24840 |

原包大小分别为 92,190,806 和 70,680,823 字节。工具链原包保留厂家/GCC 声明；本轮未完成工具链内全部组件的许可清单核对，不重新分发该包或运行库。Go 的 BSD 三条款许可证保留在 Go 安装目录 LICENSE 中。没有替用户接受第三方 EULA。

未执行厂家 install_gcc_toolchain.sh，未修改 /etc/profile 或安装系统级工具链。新增安装脚本只解压到工程忽略目录，校验不符即失败；现有安装目录会明确提示保留且未重新校验其中每个文件。脚本会通过受支持的 go telemetry off 关闭当前 WSL 用户的 Go 遥测；该用户设置位于 ~/.config/go/telemetry/，不属于仓库。已实际查询确认模式为 off。

## 可复现入口

以下命令在 WSL Ubuntu 的 Bash 中执行；首次安装 Go 需要访问 Go 官方 HTTPS 下载端点。

```bash
cd /home/licn/cubee/cubee-IPC
python3 scripts/setup-dev-env.py --toolchain-archive \
  '/mnt/d/BaiduNetdiskDownload/iTOP-Hi3516CV610开发板/01_【iTOP-Hi3516CV610开发板】基础资料/05_iTOP-Hi3516CV610开发板交叉编译器/gcc-20250305-arm-v01c02-linux-musleabi.tgz'
source scripts/dev-env.sh
make build-go
make build-media
make build-go-arm
make build-media-arm
go vet ./...
```

dev-env.sh 只在当前 Bash 会话导出路径、交叉前缀和缓存位置，不连接设备或平台；设置 GOTOOLCHAIN=local，禁止 Go 自动切换/下载工具链。本轮应用仍只用标准库，构建检查额外设置 GOPROXY=off，未下载应用第三方模块；未把该限制写入日常环境入口。

首次解压已在本轮完成；新增安装脚本在工具已存在的条件下重跑通过，核对两个原包校验值并保留安装目录。Python 安装脚本已做语法解析，Bash 环境脚本已通过 bash -n。

## 实际验证结果

| 验证项 | 结果 | 证据/边界 |
| --- | --- | --- |
| 最小 C 主机编译与运行 | 通过 | C11、-Wall -Wextra -Werror；输出 cubee toolchain probe |
| 最小 C ARM 交叉编译 | 通过 | 使用厂家编译器默认参数；未上板运行 |
| make build-media | 通过 | 构建 stub 后端 |
| make build-go | 通过 | 构建现有配置读取入口 |
| make build-media-arm | 修复后通过 | 构建 hi3516 占位后端；另用全新 CMake 输出目录验证配置和构建 |
| make build-go-arm | 通过 | GOOS=linux GOARCH=arm GOARM=7 CGO_ENABLED=0 |
| go vet ./... | 调整工具目录后通过 | 静态检查通过；当前没有单元测试用例，不称作单元测试通过 |
| 主机 Go 默认运行 | 通过 | 样例配置加载成功，退出码 0，明确未连接网络或媒体 |
| 主机 Go --connect | 符合占位预期 | 退出码 1，输出适配器未实现 |
| 主机 C 后端运行 | 符合占位预期 | 退出码 1，错误 -38（ENOSYS），没有伪造采集成功 |
| ARM ELF 检查 | 通过 | file / readelf / go version -m；具体结果见下文 |
| SDK 解压与 MPP 链接 | 未执行 | 本轮只解压工具链和 Go |
| ARM 实板运行、TLS/getConfig、视频 | 未执行 | 未核对连接与专用凭据，未部署或操作板卡 |

C 的最小程序及媒体占位产物均为 ARM ELF32 little-endian / EABI5，属性显示 ARMv7、Thumb-2、VFPv4 / NEON，动态加载器为 /lib/ld-musl-arm.so.1，依赖 libc.so。ELF 中的 soft-float ABI 标记与编译器的 softfp 参数不能混称为 hard-float；实际 MPP 库 ABI 仍需核对。

Go ARM 产物为静态 ELF，没有动态加载器或动态库依赖，构建信息确认 GOARM=7、CGO_ENABLED=0。这些是文件检查结果，不代表板端启动或内存占用合格；未测量板端 CPU、RSS、MMZ 或运行峰值。

## 首次失败与修复

1. ARM CMake 配置首次失败：自定义 CUBEE_CROSS_COMPILE 没有传入编译器/ABI 检查的 try_compile 子工程。已在源码工具链文件中将其加入 CMAKE_TRY_COMPILE_PLATFORM_VARIABLES；原入口和全新输出目录均复验通过。没有修改构建产物交付修复。
2. go vet ./... 首次扫入 third_party/go 下 Go 自带的测试源码，出现多包和故意无效示例错误。.gitignore 不限制 Go 包扫描。已将 Go 安装目录改为 third_party/_go 并同步安装/环境入口；完整 ./... 静态检查通过。

完整过程含失败，不应按日志条目数写成“全部首次通过”。

## 记录位置与下一步

本地原始记录放在 build/verification-20261116/：

- source-before.json：修改前现有文件的校验清单。
- go-download.json、toolchain.json：下载元信息和编译器版本、目标、sysroot、multilib、默认参数。
- build-results.json 及各项 .log：逐项命令、退出码、输出、期望结果及耗时；保留最初两次失败。
- artifacts.json：产物路径、文件大小和 SHA-256。
- probe.c、probe-host、probe-armv7：本轮最小 C 验证输入和输出；不是交付源码。
- originals/、documentation.diff、source-changes.json：原文、差异与最终文件变化记录。

下一步优先核对 V1.2 NAND SDK 的版本说明、MPP 头文件/用户库 ABI、SC4336P 和 VENC 取帧/释放/IDR API，并建立恢复资料索引，再实现 MQTT 基础。普通应用开发不包含刷机、重启、分区、GPIO 或存储格式化。

## 后续阶段

本页记录环境建立阶段的实际结果。之后的 SDK 选择性解压/MPP 链接见 [SDK 索引](sdk-recovery-index.md)，MQTT 依赖、最低 Go 1.24、17 项主机测试与更新后的 ARM 构建见 [MQTT 验证记录](mqtt-verification-20261116.md)；不将早期“没有单元测试/SDK 尚未解压”的阶段状态用作当前结论。

## 后续实板最小 C 验证

2026-11-16 释放 COM8 并核对资源后，最小 probe-armv7（7260 字节，SHA-256 4075438814c5e16cbfb43590340bcf87bcfe108f26f3bca595b120db62c9c064）经串口送入 /run 临时目录，板卡摘要一致。运行输出 `cubee toolchain probe`，退出 0；BusyBox time -v 报告峰值 RSS 1536 KiB。验证了该最小 C 产物与当前实板加载器/ABI；没有运行 C 媒体主程序、MPP 链接探针或 Go 应用。

原始证据：build/verification-20261116/board-c-probe-transfer.json、board-c-probe-run.json。网口、时钟、CA 与剩余内存条件见 [板卡运行条件](board-network-verification-20261116.md)；更早章节中的“未上板”描述保留为当时阶段状态。
