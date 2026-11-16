# Hi3516CV610 + SC4336P 板卡基线

记录日期：2026-11-14。来源为用户在厂家系统上人工执行的串口查询输出，以及用户确认的 USB UVC 出图结果。本记录不代表 cubee-IPC 应用链路已经实现或通过实板验证。

## 2026-11-16 当前状态

用户授权后已固定 Linux 64 MiB / MMZ 64 MiB，并从保存的 NAND 环境正常重启验证。Linux 地址 0x40000000–0x43ffffff；MMZ 0x44000000–0x47ffffff；MemTotal=58236 KiB，重启驱动加载后 MemAvailable 快照 39536 KiB。overcommit=0，无 swap；不把这个空闲快照当作媒体峰值。实际直播与回收见 [联调记录](live-bringup-20261116.md)，原配置和回退见 [固定布局](memory-layout-20261116.md)。

SC4336P 真实 1280x720@15 H.264 已经由本工程在用户手机 App 播放，包含重开和固定布局重启回归。以下原始信息保留为 11 月 14 日基线，不能用旧的“未实现/未核对”覆盖后续实测。

## 已确认的信息

| 项目 | 结果与证据 |
|---|---|
| SoC / CPU | Hi3516CV610，两个 ARMv7 CPU，支持 NEON / VFP；具体芯片子型号和 PCB 版本未核对 |
| 内核 | Linux 5.10.221；内核构建时间 2026-03-31 16:49:15 CST |
| 海思媒体驱动版本 | HI3516CV610_MPP_V1.0.2.0 B051 Release |
| MPP 构建时间 | 2025-04-16 12:06:53；SYS、VI、ISP 节点显示同一版本 |
| 内核构建工具链 | arm-v01c02-linux-musleabi-gcc，GCC 10.3.0，Binutils 2.41 |
| 工具链发行标识 | musl-1.2.3 linux-5.10 CS71.2.10.5.B002，2025-03-05 12:00:00 |
| Flash | Winbond W25N01GVZEIG，128 MiB SPI NAND，ID 为 ef aa 21 |
| NAND 几何 | SLC；擦除块 128 KiB；页 2048 B；OOB 64 B |
| 根文件系统 | NAND mtd3 上的 UBI / UBIFS |
| 摄像头 | 厂家启动配置指定 SC4336P；用户确认通过 USB UVC 在电脑上看到画面 |
| 网络 | 日志显示 eth0 链路为 100Mbps / Full；IP 和平台连通性未核对 |
| 音频 | AI、AO、AENC、ADEC、ACODEC 模块已加载；录音、播放、双向对讲和 AEC 未验证 |
| TF | SDIO / mmc0 控制器已注册；TF 卡识别、挂载和读写尚未确认 |

工具链信息来自内核构建字符串，不证明所有用户态库都使用同一工具链或 ABI。MPP 版本也不等同于完整 SDK 发行包版本；完整 SDK 版本仍需配套发行说明核实。

## 2026-11-14 原始内存布局

以下地址与容量来自启动日志及 /proc/umap/media-mem，覆盖当前 128 MiB 内存规划，不属于内存压力测试结果。

| 区域 | 物理地址，包含首尾 | 容量 |
|---|---|---|
| Linux | 0x40000000 ～ 0x41ffffff | 32 MiB |
| MMZ | 0x42000000 ～ 0x47ffffff | 96 MiB |

- 启动参数为 mem=32m。
- /proc/meminfo 采样：MemTotal 为 25748 KiB（约 25.14 MiB），MemAvailable 为 7644 KiB（约 7.46 MiB），无 swap。
- MMZ 采样：总量 98304 KiB，已用 392 KiB，剩余 97912 KiB；此时 VI 无活动设备、管线及通道，ISP 节点仅显示版本。
- 这些数字是不同查询时刻的快照，不是 UVC 出图期间的峰值或连续运行结果。
- MMZ 剩余空间不属于普通 Linux 进程的可用内存。后续应在实测采集、编码、音频和 AI 缓冲需求后，同步规划 Linux 与 MMZ 的大小及地址边界。

## 当前 Flash 分区

| 分区 | 起始偏移 | 大小 | 结束偏移，不包含 |
|---|---|---|---|
| boot | 0x00000000 | 0.5 MiB | 0x00080000 |
| env | 0x00080000 | 0.5 MiB | 0x00100000 |
| kernel | 0x00100000 | 4 MiB | 0x00500000 |
| rootfs | 0x00500000 | 32 MiB | 0x02500000 |

当前 mtdparts 只覆盖前 37 MiB；128 MiB 芯片的其余 91 MiB 没有出现在这份分区表中。该区域的用途、分区扩展及恢复方案仍需结合厂家固件核对，尚未修改分区或执行刷写。

日志同时包含 ECC:4bit/512 与 NAND_ECC_ENGINE_TYPE_NONE 提示，不能仅凭后者判断控制器或片上 ECC 实际关闭；后续固件集成需核对配套 NAND 驱动的 ECC 配置。SPI NOR 探测失败之后，系统成功识别上述 SPI NAND 并挂载根文件系统。

## 媒体验证的边界

- 用户已验证厂家系统通过 USB UVC 在电脑上出图。
- 本次 UVC 测试的实际协商编码、分辨率、帧率尚未读取；启动脚本声明的格式列表不等于本次实际出流参数。
- 采样时 VI / ISP 无活动采集，与用户另行成功的 UVC 测试分别记录。
- start_uvc.sh 当前有效执行部分调用相对路径 ./configuvc.sh，Sensor 参数分支已被注释。configuvc.sh 的完整执行过程尚未审阅，不依据注释推断可用启动参数。
- /topeet_test 下存在 sample_uvc、sample_uvc_v4l2、sample_audio；存在文件不代表这些功能都已测试。
- cubee-IPC 的 H.264 帧获取、MQTT、LiveKit、双向音频、AEC 和录像仍未实现或验证。板级样例中的 720p/15fps、Opus 配置是目标参数，不是 UVC 实测参数。

## 开发资料与接续工作

1. 从厂家资料获取与上述标识匹配的交叉编译器、安装说明，以及完整 SDK 的发行说明。
2. 核对 MPP V1.0.2.0 B051 对应的头文件、用户库、驱动、SC4336P Sensor / ISP 配置，以及 VI / VPSS / VENC 和 AI / AO / AENC / ADEC 示例。
3. 优先在现有厂家系统上验证自有应用；OpenIPC 集成需单独核对本板 SPI NAND、UBI / UBIFS、内核、MPP 配套和恢复流程。
4. 在实际视频与音频工作负载下测量 MMZ、Linux 内存和进程占用，再决定应用参数及内存分配；不把当前空载快照当作容量结论。
