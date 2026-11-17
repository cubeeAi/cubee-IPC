# 正常重启与自动上线验收：2026-11-17

用户授权重启一次板卡，验证自动联网、校时、主控自启动与手机直播，再继续挂测。本次只发送一次 reboot；正常启动链已运行，手机确认画面并退出。验收中发现标准错误日志漏接，已修复并只切换主控服务一次，未二次重启板卡。

## 旧挂测保留

重启前主控 PID 6813、监控 PID 6814 的窗口完整归档：554 个样本，观察跨度 33219 秒（9 小时 13 分 39 秒），所有样本 alive=1、oom_kill=0；末次 RSS 22052 KiB、Linux 可用 33448 KiB。该窗口主要为待机并含此前短时观看，不能描述成 9 小时持续视频或 24 小时通过。

- 板端持久备份：/tmp/cubee-go-check-66ad9641/boot-archive-20261117/，含旧 CSV、主控日志及重启前 v2 控制日志。
- 本机副本：build/boot-acceptance-20261117/soak-before-reboot.csv(.gz)、main-before-reboot.log。压缩 CSV 摘要 ece689e8c7e76c49bfaeb38bd01f6ef4febd25ddbfdb41ec06cb06fde532514a，解码后逐样本校验。
- 原 /run 数据随系统重启清除，不冒充重启后的连续同进程挂测。

## 一次正常重启的实际结果

2026-11-17 08:14:23 上海（00:14:23 UTC）发送标准 reboot。串口 115200/8N1、DTR/RTS=false，后续 35 秒只读捕获，未中断 U-Boot，也没有额外 reset、刷机或环境/分区操作。

| 项目 | 实际结果 |
| --- | --- |
| 内核 bootId | fc449999-6473-4687-921d-abed19d97861 → b9c46349-2822-4c07-846d-a62cd9e64b36 |
| 启动路径 | 厂家正常 rcS 执行 S50、S80、S90cubee，已捕获 S90 的文件/权限检查通过输出 |
| 内存 | Linux/MMZ 保持 64/64，MemTotal 58236 KiB，overcommit_memory=0 |
| 自动 DHCP | eth0 192.168.0.102/24；默认网关 192.168.0.1；DNS 8.8.8.8、114.114.114.114 |
| 网络就绪 | /run/cubee/network.ready = 192.168.0.102/24，network/current 有真实 DHCP bound |
| 自动校时 | NTP 首次同步成功，clock.ready / time-floor 为 2026-11-17 的实际 Unix 秒，clock/current 输出 UTC RTC updated after NTP synchronization |
| RTC 读回 | 00:17:23 UTC、00:28:10 UTC 均为 2026-11-17，与当时系统时间一致到读取顺序的秒级差 |
| 主控自动启动 | 最初 PID 1153，实际 /proc/exe 为既有 Go ELF，MAIN 0.1.1，至 43.153.134.2:8883 的 TCP 连接 ESTABLISHED |
| 手工补运行 | 没有手设地址/网关/DNS，没有手动 date/hwclock 设置，没有重新串口注密钥或手工执行主控二进制 |

首次自动进程的主控程序进入 exec 前 started 为开机约 15 秒，PID 的 /proc start tick 包含前置 shell 等待阶段，二者不混作准确的 App 首帧耗时。bootReason 识别代码未变，仍按实板可观测能力使用 UNKNOWN；外部知道本次发过软件 reboot，不等于板端已有可靠复位原因识别。

本次为软件正常重启；没有断电，不能据此宣布电池/RTC 掉电保持或真正断电冷启动通过。

## 发现并修复启动日志问题

首次启动网络、NTP/RTC 与 Go 进程都已运行，但 main/current 为空。只读检查 /proc/1153/fd 发现 stdout 是 runsv 的日志管道，stderr 却是 /dev/null；Go 的 slog 和 C 子进程诊断走 stderr，因而丢失。

- network-run、clock-run、main-run、service-finish 在最早位置增加 exec 2>&1，使标准错误合并到 runsv/svlogd 的 stdout 管道；没有改 Go/C ELF、MQTT/LiveKit 协议或凭据。
- 原 12 项主机隔离测试增加应用 stdout/stderr 标记及致命退出诊断进入日志的断言，全部通过。失败原因不是平台连接故障，而是启动日志接线缺失。
- 校验原脚本摘要后原子更新四个脚本及 installed-files.sha256；只对 main 执行受管 down/up。板卡不再重启，网络 PID 1158、时钟 PID 1155 保持运行。
- 新主控 PID 1342，/proc/1342/fd/1 和 fd/2 均指向 pipe:[58]，实际出现 MPP 启动探针和 getConfig 日志。主控读取的仍是设备 0600 持久凭据文件。
- 日志中 code=0、signal=0、failures=1 是这次计划内主控切换，不是崩溃或 OOM；计数文件因 finish 时序保留了该次正常退出记录。

首次 PID 1153 的 getConfig 日志已经被丢弃，因此仅记录其自动进程/TCP 事实，不倒推或虚构当时 getConfig 日志。完整可见 getConfig、媒体与手机确认发生在日志修复后的 PID 1342。

脚本修复已持久化，供今后的服务启动使用。本轮只有 main 重启生效；正在运行的 network/clock 进程保持原描述符，后续重启/恢复时才获得修正后的 stderr 接线。它们本次已有的 DHCP bound、NTP/RTC 正常回调通过 stdout 留证。

BusyBox sv 的运行秒数使用墙钟，早于 NTP 大幅校时启动的 network/clock/log 进程显示约 17 亿秒；这不是实际运行时间。验收和监控使用 /proc/uptime、进程 start tick、started 文件，未按该显示值计算稳定性。

## 真实平台与手机直播

以下为 2026-11-17 UTC 日志（上海时间加 8 小时）：

| 时间 UTC | 事件 |
| --- | --- |
| 00:23:37 | 真实 getConfig applied，产品 RNHLKVOHWCHQ，周期 60 秒 |
| 00:25:46 | 新观看准备，真实 SC4336P H.264 ready，profile=42001f |
| 00:25:49 | LiveKit publisher connected，发送第一个真实 H.264 sample |
| 00:25:58 | 用户退出后 viewing resources released，SESSION_ENDED |

用户明确确认“实时画面正常，已退出”。C 媒体 summary 为 173 帧、8 个关键帧、2549754 字节，采集停止记录 drops=1；这些不是客户端收帧统计或零丢帧结论。初始/本次采集均由既有 C 层实际 MPP 路径完成，没有电脑 demo 替代。

控制日志 schemaVersion=2，重启前 34 条全部逐条保留（含指纹和 ACK），观看后为 36 条；新增 startLive / stopLive 均 ok=true、DONE，Pending=0、待发 ACK=0，没有删除或重置幂等记录。当前 MAIN / FIRMWARE / 0.1.1、CB-CAM-001 / Hi3516CV610 及既有组件摘要保持；本次没有创建 OTA 包。

## 继续挂测

- 当前主控 PID 1342，受管父进程 runsv PID 1148；start tick=54339。
- 新只读监控 PID 1378，PPID=1、start tick=65882；不重启应用，发现目标 PID/执行文件身份变化会记录并退出。
- 新窗口 /run/cubee-soak-main-0.1.1-boot-20261117/samples.csv，每 60 秒采样、最多 1440 条滚动。
- 当前应用日志 /run/cubee/logs/main/current，日志由 svlogd 轮转；监控日志 /run/cubee/soak-monitor.log，PID 文件 /run/cubee/soak-monitor.pid。
- 08:28 上海左右：主控 RSS 23048 KiB / HWM 24264 KiB，最新 CSV 可用 31424 KiB，MMZ 已回到 392 KiB，OOM=0、overcommit=0，根文件系统余约 3.7 MiB。资源为短时快照，未得出新窗口 24 小时稳定结论。

本次完成一次正常重启的自动 DHCP、NTP/RTC 与主控启动验证，及日志修正后的真实 getConfig、手机画面和停止回收。待后续工作仍包括断电冷启动/RTC 保持、完整长时持续视频、断网恢复、修正后从头再跑的整机重启回归；本轮没有擅自增加第二次板卡重启。

原始证据在忽略目录 build/boot-acceptance-20261117/：pre-reboot-soak-summary.json、reboot-capture.json / reboot-serial.log(.bin)、automatic-start-readback.json、main-runtime-readback.json、host-regression.log、log-delta-manifest.json、log-fix-installed.json、managed-main-online.json、continued-soak-started.json、live-and-soak-final.json、acceptance-summary.json。不提交二进制、缓存或真实凭据。

## 收尾复核

08:46 上海只读复核：bootId、主控 PID 1342/start tick 54339、监控 PID 1378/start tick 65882 均保持不变；最新挂测样本 alive=1、RSS 22312 KiB、可用 33212 KiB、MMZ 392 KiB、oom_kill=0，overcommit=0。日志接线修正后补充了中文约束说明，四个脚本与已验证版本去除注释后的命令逐行相同；只原子同步脚本及安装摘要，没有再次重启任何服务。安装清单全项校验通过。

本次涉及的四个脚本及启动测试按当前注释规则检查，注释比例均达到 30%；测试 AST 与已验证行为一致，12 项回归通过。原始补充记录为 comment-review.json、host-regression-final.log、comment-delta-manifest.json、comment-installed-final.json。工作区另一组源码/注释修改保留在原位置，本次仅提交启动诊断修复与重启验收记录。
