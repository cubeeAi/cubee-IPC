# 2026-11-16 版本清单、启动信息与现有安装方式

用户确认：现在不做 OTA；两个程序作为一个 MAIN / FIRMWARE 发布对象，当前版本 0.1.1，型号 CB-CAM-001，芯片仍为 Hi3516CV610。此产品型号是上报标识，物理开发板仍为 iTOP-Hi3516CV610。

## 11月17日正常重启后的当前状态

板卡已按授权正常 reboot 一次，bootId 为 b9c46349-2822-4c07-846d-a62cd9e64b36；自动 DHCP=192.168.0.102、NTP/RTC 已同步。最初自动主控 PID 1153，因 stderr 漏接修正后仅重启主控服务，当前 PID 1342、只读监控 PID 1378；MAIN 0.1.1 及两个执行文件摘要不变。真实 getConfig、手机直播和停止回收通过，当前日志 /run/cubee/logs/main/current。完整证据、一次板卡重启与一次应用切换边界见 [验收记录](boot-acceptance-20261117.md)。

## 11月16日 0.1.1 应用修复部署（历史）

命令日志容量修复已按授权部署，当前主控 PID 6813、监控 PID 6814，配置为 /tmp/cubee-go-check-66ad9641/live-main-0.1.1.json。MAIN / FIRMWARE / 0.1.1、buildId=files-a4738b468b57cae9；Go 执行文件摘要 3d1c912c9708ad66504de81ac80b729f828e46caf57b459c6b95c8cb2726ab77，C 媒体保持原文件。型号与芯片、模块 sha256 省略策略不变。

只重启主控，内核 bootId 不变；真实 getConfig、v1→v2 保留 32 条旧命令、ARM 独立回归 8/8 和手机直播/退出均已验证，继续新窗口挂测。当前安装、旧程序/状态备份和验证边界以 [0.1.1 部署记录](command-journal-deployment-20261116.md) 为准。下节保留最初 MAIN 编码修正时的历史结果。

## 此前 0.1.0 上线结果（历史）

用户随后明确允许“现在切换并继续挂测”。只重启主控应用，没有重启板卡。新主控 PID=4852，已实际取得 getConfig；新配置和已安装清单均已核对摘要，主控读取清单后只上报 MAIN / FIRMWARE / 0.1.0，型号 CB-CAM-001、芯片 Hi3516CV610，模块 sha256 省略。

该轮实际安装目录（此板 /tmp 在 UBI/UBIFS 根文件系统上，并非 RAM；TF 未挂载）：

~~~text
/tmp/cubee-go-check-66ad9641/
  bin/cubee-ipc
  bin/cubee-media
  live-main-0.1.0.json
  main-installed.json
  main-component-checksums.json
  media-720p.conf
  mqtt-root.pem
  public-ca.pem
~~~

main-installed.json 的唯一模块包含 buildId=files-6d03610233174e9b。main-component-checksums.json 的相对 bin/ 路径与上述实际文件对应：

| 组件 | 当前执行文件 SHA-256 |
| --- | --- |
| Go 主控 | 0d37db3777b316a251686163cc9657f153393d1e18e10af97dd67cdea28d85b0 |
| C 媒体 | 88b8a67b149bc72d4ba232b0a1c12bfcf46ff3888a22abc88a9019a9a1097369 |

本次 Go 单文件 .gz 仅为临时搬运压缩，不是 OTA 包；经 RAM 接收、校验、解压与最终 ELF 校验后删除搬运文件。C 从已验证的本地 C 文件复制并重新校验。不是下载、签名、原子升级或回滚功能。板端旧 Go 文件为腾出空间而在正常退出后清除；本机原执行文件已在删除前核对 b59bd... 摘要，旧清单/配置和挂测记录仍保留，不能称作自动回滚。

实板 --probe-boot 返回同一个 fc449999-6473-4687-921d-abed19d97861 和 UNKNOWN，正常退出 0；RSS 峰值 14664 KiB、系统可用最低 36988 KiB。overcommit 仍为 0。当前系统没有暴露可靠复位原因接口，因此没有把本次应用切换标为设备软件重启，也没有伪报 POWER_ON。

原 /run/cubee-soak-20261116/samples.csv 保留，末条记录旧 PID 1158 已退出；新窗口为 /run/cubee-soak-main-0.1.0-20261116/samples.csv。新进程没有倒计时或自动关机逻辑。版本信息经完整遥测周期发送；本文记录的直接板端证据为实际安装摘要/清单、实际启动探针、TLS/getConfig 和持续运行，不把尚未读取的服务端数据库结果描述成服务端验收。

本次源码共 34 个 Go 顶层测试（含启动原因子用例），race/vet、ARMv7 编译和实际 C 媒体构建入口通过；元数据生成器对预发布版本、非 ARM 文件、覆盖旧输出均拒绝，正确输出与最终执行文件摘要一致。证据位于 build/version-reporting-20261116/ 的 candidate-manifest.json、metadata-validation.json、main-installed-file-checks.json、board-new-boot-probe.json、new-main-started.json、new-main-online-readback.json。

## 已核对的旧版运行状态

只读实板证据位于 build/version-reporting-20261116/board-boot-and-inventory-readonly.json。挂测应用未因本次查询而停止；当前内核 bootId 为 fc449999-6473-4687-921d-abed19d97861，与正常重启后记录一致。旧版进程只在启动时载入 installed.json，不能靠改磁盘文件热更新内存中的版本信息。

| 原开发编码 | 程序与职责 | 原挂测板上的产物 |
| --- | --- | --- |
| CUBEE_IPC / FIRMWARE | Go 主控，MQTT TLS、控制、会话容量和凭据关联、LiveKit WebRTC H.264 发布；管理媒体子进程 | /tmp/cubee-go-check-66ad9641/cubee-ipc-live-3 |
| CUBEE_MEDIA / FIRMWARE | C 媒体进程，SC4336P/MPP/ISP/VI/VPSS/VENC、完整 Annex B AU、时间戳与 IDR、SDK 缓冲区释放及 Unix 帧协议 | /tmp/cubee-go-check-66ad9641/cubee-media-2 |

旧版实际 SHA-256：

- Go 可执行文件：b59bd96e1b2eb9fee6d47e62c0b9d7287a224bbaec3b5650e3fc6f4cd88968bb。
- C 可执行文件：88b8a67b149bc72d4ba232b0a1c12bfcf46ff3888a22abc88a9019a9a1097369。

两个值均为最终可执行文件本身的字节摘要；不是升级包，不是系统镜像。原两编码按进程拆分了开发清单，不能据此声称存在两个独立升级对象；本次按用户规范纠正。

## 当前实际搬运和安装方式

目前没有应用 OTA 包、在线下载器、签名验包、原子安装/版本切换或 OTA 回滚。联调期间分别用串口或一次性局域网接收器传入公开 ARM 二进制并核对 sha256sum，chmod 后执行；Go 曾单独替换几轮，但这只是人工调试。

live-config-3.tar.gz 是配置搬运归档，只含 live.json、installed.json、公开 CA 等，不含两个执行程序；media-720p.conf 另行部署。此配置归档 SHA-256 为 16b44732d6ec858c78eea6a7aaff7548525c375251a9d33254e120a7573a7fd1，不得当成 MAIN 固件包摘要。

Go 用 --config .../live.json --connect 启动，从 installed_inventory_file 读取可信安装清单。通过无回显串口 read 数据行注入专用设备密钥后清理父 shell 环境，不将密钥放进配置归档。Go 只在需要采集时拉起 C；两进程经 /run/cubee-live/media.sock 通信。没有设置应用掉电自启动，Linux/MMZ 64/64 的持久布局另见 memory-layout-20261116.md。

## 本次源码修正及元数据入口

VERSION 当前共同应用版本为 0.1.1；此前 0.1.0 的部署记录保留在上方历史小节。按 SemVer 语义，不兼容变更升主版本，向后兼容的新功能升次版本，兼容修复升修订版本；整个 MAIN 作为同一发布单位递增，不以进程名、日期或开发后缀代替版本。新固件清单只允许 MAIN，并要求纯数字三段版本；不再接受 CUBEE_IPC、CUBEE_MEDIA、未独立发布的 MEDIA，或 dev/+build 固件版本。

scripts/prepare-installed-inventory.py 从实际 ARM ELF 文件计算单独摘要，输出：

- installed-inventory.json：CB-CAM-001 / Hi3516CV610，单条 MAIN / FIRMWARE / 当前 VERSION 和可追溯 buildId。没有正式升级包，模块 sha256 省略。
- component-checksums.json：本地两执行文件路径和各自 sha256；不进入 versionInfo.modules 拆成两个模块。

该工具不打包、不安装、不发布；构建前生成的清单仅是候选安装记录，实际校验部署成功后才能作为已安装清单使用。make build-go-arm 和 make build-media-arm 产出 build/armv7/ 下的发布执行文件，make prepare-inventory 生成元数据；工具拒绝覆盖已有输出以保留记录。后续 OTA 若单独启动开发，将使用一个 MAIN 应用升级包；届时模块 sha256 才指向该包完整字节，执行文件校验仍留在包内清单。本次不实现 OTA。

## 启动原因与 bootId

InspectBoot 读取真实 Linux boot_id，校验非零标准 UUID，捕获为控制循环启动快照；重报/重连不再读取或生成 UUID。再次启动应用仍读取同一内核 UUID，真实系统启动后的新内核提供新的 UUID。无法读取时明确失败，不用进程启动 UUID 或随机值伪造设备重启。

新 bootReason 分类：

| 原因 | 当前代码能力 | 本块板当前能力 |
| --- | --- | --- |
| UNKNOWN | 无证据时明确上报，非 POWER_ON 默认值 | 可可靠给出当前结果 |
| WATCHDOG_RESET | 只读标准 /sys/class/watchdog/watchdogN/bootstatus，明确 WDIOF_CARDRESET(0x20) 才确认 | 当前无 /sys/class/watchdog，不能识别 |
| POWER_ON | 尚无配套 BSP/Bootloader 原因适配 | 不能可靠识别 |
| SOFTWARE_RESET | 尚无配套复位原因及经核验的受控重启记录 | 不能可靠识别 |
| OTA_REBOOT | OTA 尚未实现，不存在该链路的可信启动证据 | 不上报 |

零 bootstatus 不能推出上电；缺失、不可读、异常、超长、全 1 状态也为 UNKNOWN。不打开 /dev/watchdog，不加载驱动、不读写魔法寄存器、不触发硬件重启验证。不会照搬桌面 demo 的 PROCESS_START。

参考 Linux 官方 [boot_id 语义](https://docs.kernel.org/admin-guide/sysctl/kernel.html#random)、[5.10 watchdog sysfs ABI](https://github.com/torvalds/linux/blob/v5.10/Documentation/ABI/testing/sysfs-class-watchdog) 和 [WDIOF 标志](https://github.com/torvalds/linux/blob/v5.10/include/uapi/linux/watchdog.h)。TSL 的 bootReason 为可选字符串，并无预定义枚举；上述字符串为本次板端约定。

## 验证与上线边界

已完成主机 race 测试、vet 和 ARMv7 交叉编译；回归覆盖缺失/零/异常原因不能误报上电、watchdog 正向证据、应用重复启动与重复报告身份稳定、新内核 UUID 变化、MAIN 划分和纯数字版本。--probe-boot 入口只读 OS 信息，无网络、无媒体，不要求设备配置或凭据。

候选产物和清单保存在 build/version-reporting-20261116/，与当前在线旧产物分开。最初在等待切换授权时，保留了旧挂测；随后已获准并完成应用切换，实际结果见本文开头。板卡本身未重启。任何未来仅应用更新都不能冒充新设备启动或 OTA_REBOOT。
