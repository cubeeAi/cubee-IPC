# Hi3516CV610 + SC4336P 板卡基线

本页记录 CB-CAM-001 的硬件、运行内存和存储布局。应用的实测版本、并发场景及验收边界见[实板记录](c-controller.md#main-0355-实板验收)。

## 运行内存

物理内存 128 MiB。Linux 使用 64 MiB（`0x40000000–0x43ffffff`），MMZ 使用 64 MiB（`0x44000000–0x47ffffff`）。Linux 的 `MemTotal` 实测 58,236 KiB，`overcommit=0`，无 swap。内存布局依据见[固定布局](memory-layout-20261116.md)。

事件录像和 AI 检测开启时，1440p H.265 复用主码流直播与 TF 录像回放的 MMZ 余量均为 20,724 KiB。手动开启 1080p 直播副路会暂停检测。回放使用已编码的文件，保留实时检测。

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
| 网络 | eth0，100 Mbps 全双工。已验证平台建会及收发媒体 |
| 音频 | AI、AO、AENC、ADEC、ACODEC。已实测直播及回放收音，真人对讲与 AEC 需单独验收 |
| TF | SDIO / mmc0，已验证 FAT32 卷上的事件录像写入和回放读取 |

工具链信息来自内核构建字符串，不证明所有用户态库都使用同一工具链或 ABI。MPP 版本也不等同于完整 SDK 发行包版本；完整 SDK 版本仍需配套发行说明核实。

## 出厂 Flash 分区

| 分区 | 起始偏移 | 大小 | 结束偏移，不包含 |
|---|---|---|---|
| boot | 0x00000000 | 0.5 MiB | 0x00080000 |
| env | 0x00080000 | 0.5 MiB | 0x00100000 |
| kernel | 0x00100000 | 4 MiB | 0x00500000 |
| rootfs | 0x00500000 | 32 MiB | 0x02500000 |

出厂 mtdparts 覆盖前 37 MiB，128 MiB NAND 的其余 91 MiB 当时未分区。

日志同时包含 ECC:4bit/512 与 NAND_ECC_ENGINE_TYPE_NONE 提示，不能仅凭后者判断控制器或片上 ECC 实际关闭；后续固件集成需核对配套 NAND 驱动的 ECC 配置。SPI NOR 探测失败之后，系统成功识别上述 SPI NAND 并挂载根文件系统。

## 应用 A/B 分区

本板从偏移 `0x02500000` 到芯片末端 `0x08000000` 划为 `mtd4`（apps）。首次挂接前读完整个分区，95,420,416 字节的 SHA-256 与全 FF 数据一致。原四个分区的边界和编号沿用出厂值。U-Boot 在原 `mtdparts` 末尾增加 `,91M(apps)`，并追加 `ubi.mtd=4`。已从保存的环境读回这两个改动。系统仍从 `ubi0:ubifs` 启动。

| 实板项目 | 分配与用途 |
| --- | --- |
| A 槽 `ubi1:app_a`，卷 0 | 322 个逻辑擦除块。空卷实测可用 33,124 KiB |
| B 槽 `ubi1:app_b`，卷 1 | 322 个逻辑擦除块。MAIN 0.3.56 在用，保留上一版主控期间可用 29,136 KiB |
| 未分配的 UBI 空间 | 60 个逻辑擦除块，每块 124 KiB，合计 7,440 KiB。可供以后调整卷布局。另有 20 个物理擦除块用于坏块替换，本次报告坏块数为 0。 |

两槽空卷的文件可用空间合计 64.70 MiB，加上 7.27 MiB 未分配空间，其余约 19.04 MiB 来自 UBI 和 UBIFS 的管理开销及预留。实测扩大 UBI 卷后，原 UBIFS 容量仍保持原值。后续若使用这 60 块扩容，需要同时处理目标槽的文件系统。

本板 `/etc/fstab` 将 `ubi1:app_b` 以 `rw,nosuid,nodev` 挂到 `/tmp/cubee-go-check-66ad9641/bin`。路径沿用原安装位置，实际文件位于 NAND。监督服务启动 `cubee-ipc`，主控再启动 `cubee-media`。维护时先查 `/proc/mounts` 和进程的 `/proc/<pid>/exe`，不能把当前挂载点当作临时目录清理。

本次已核对 B 槽挂载、进程路径和安装清单。未执行断电冷启动。更换系统镜像时需保留应用分区挂载配置。

## 板载检测模型

人物、车辆和宠物检测使用板载根卷 `ubi0:ubifs` 上的普通文件 `/etc/cubee/models/recording-640.om`，独立于可更换的 TF 卡和应用 A/B 槽。新板装机或重刷根文件系统时，需在板载路径安装[配套的 640×640 模型](detection-static-test-20261118.md#复核本次结果)，按 [C 主控的模型校验](../controller/recording/events/detection.c) 核对长度和摘要。

串口读回确认模型为 7,547,906 字节，摘要匹配，属主为 root，权限为 `0600`。更换或格式化 TF 卡不会删除板载模型。本轮未对实卡执行格式化或换卡。
