# 开机自启动、DHCP 与阿里 NTP：2026-11-17

用户明确要求先完善开机运行，当前不重启板卡并保持挂测；随后选择 DHCP 自动获取地址、阿里 NTP。本次源码、构建、隔离验证及板端配置安装均已完成，入口已启用供下次开机使用；没有把安装成功记作已完成冷启动验收。

## 后续正常重启验收

用户随后明确授权一次 reboot，已实际完成自动 DHCP（192.168.0.102）、NTP/RTC 和主控启动验证。发现并修复 stderr 接线后，仅切换主控服务，真实 getConfig 与手机直播/退出通过；当前 PID 1342、监控 PID 1378 继续挂测。板卡只重启一次，断电保持与修正后的第二次整机回归未执行。以下安装时的“尚未重启”段落为历史状态，完整新结果见 [重启验收](boot-acceptance-20261117.md)。

## 已安装的行为

1. /etc/init.d/S90cubee 由现有 rcS 的 S[0-9][0-9]* 顺序扫描执行，后台启动网络、时钟、主控三组服务；串口登录不等待 DHCP/NTP 完成。
2. DHCP 获取 eth0 地址、掩码、网关和 DNS，持续处理续租和重新绑定；不使用静态 192.168.0.222 作为冲突风险未知的备用地址。失去租约后撤下该接口 IPv4；相同租约续租不清空地址，DNS 未变时不重写 NAND。
3. 时间异常时先尝试读取 UTC RTC，随后必须完成阿里 NTP 首次同步和时间范围校验，才允许主控启动。NTP 每次尝试最多 90 秒，失败等待 30 秒重试；本版没有把“RTC 看似合理”当作跳过首次 NTP 的条件。
4. NTP 首次同步成功后启动常驻客户端；同步回调更新就绪标记，UTC RTC 和 time-floor 最多每天写一次。原 RTC 仍为 1970；本轮没有执行系统或 RTC 设置，实际首次校准将在新启动链运行时发生。
5. 主控读取私有凭据后 exec 原有 MAIN 0.1.1，保持 GOMAXPROCS=1、GOGC=50、GOMEMLIMIT=12MiB、core=0、FD=64；应用、媒体、CA、清单和真实控制日志继续用现有 NAND 文件。
6. BusyBox runsv/svlogd 管理服务与日志。每组日志使用 /run/cubee/logs/{network,clock,main}，单文件轮转目标 128 KiB、最多 3 个归档加 current。原手工挂测日志没有改接或截断。
7. 主控非零退出视为致命错误，直接保持 down，防止鉴权失败或持久化失败被快速重试；意外正常退出/信号退出按 10 秒间隔重试，连续短运行最多 5 次，运行满 300 秒重置失败预算。网络/时钟程序的异常退出也有次数上限，其正常 DHCP/NTP 网络重试由各自循环控制。
8. 已存在且路径匹配的主控优先被保留，在任何 DHCP、NTP 或新控制进程启动之前返回。本次实际执行 S90cubee start 已走该分支，原主控和挂测监控继续运行；新运行时 supervisor 尚未启动。

配置 NTP 域名为 ntp.aliyun.com、ntp1.aliyun.com、ntp2.aliyun.com，均为用户选择的阿里公共 NTP；不加载隐含默认 ntp.conf 或启用 NTP 服务端。来源见 [阿里官方 NTP 文档](https://help.aliyun.com/zh/ecs/user-guide/alibaba-cloud-ntp-server/)。本次 DNS 解析中两个别名指向同一 IP，客户端去重后实际访问两个节点。

## 安装与回退文件

| 路径 | 内容 |
| --- | --- |
| /opt/cubee/bin/busybox-net | 独立静态 ARM 工具，含 udhcpc、ntpd、runsv/runsvdir/sv/svlogd、ipcalc、64 位 test/ash；保留厂家 /bin/busybox |
| /opt/cubee/sbin/cubee-service | check / status / start 管理入口 |
| /opt/cubee/libexec/ | 网络、时钟、主控、回收与日志脚本 |
| /etc/cubee/runtime.conf | root:root / 0600，明确配置应用路径、接口、阿里 NTP 和重试参数 |
| /etc/cubee/device-secret | root:root / 0600 的单行凭据数据；父目录 0700，不作为 shell 代码 source |
| /etc/cubee/installed-files.sha256 | 当前程序和公开启动文件的完整性检查，不含密钥或动态控制状态 |
| /etc/init.d/S90cubee | root / 0755，下次开机入口 |
| /root/cubee-startup-backup-20261117/ | 原 S50_autorun 与 resolv.conf，私有备份目录 |

厂家 S50_autorun 的网络块仅增加条件：S90cubee 已启用时交给 DHCP；S90 未启用时保留原厂家静态配置。原内存防护、MPP 64/64 参数、驱动加载和其他硬件操作没有改写，也没有在本轮重新执行。S80network 保留原文件；安装器检查当前没有内核 ip=，避免与它争用地址。

| 文件 | SHA-256 |
| --- | --- |
| S50 修改前 | d69a10a9c98ccba67af3b0f975c5a1bc5d648cf6625fbb0a0dd3eb262319f3de |
| S50 当前 | 5f395bbbd17aa8294a27437ac26863f8cbe45c0fc3604714292907aa9c3d7a7f |
| S90 当前 | 20298983bf099abfbd560b0ed935f6437ad6bb11e3a68b5fce984b1a1bb6c1d3 |
| 独立 ARM 工具 | a088a122ef0e972f073c60f4fddea718edad954c3016a0af4485b0ea32318c11 |

新工具为 169096 字节。公开安装归档 startup-public.tar.gz 为 134946 字节、SHA-256=de787a9fc619151b26b5f06eed5222fe28a9f19476de6b07d78b4f2b4433cf27；它不含设备密钥、JWT、音视频或完整应用 ELF，也不是 MAIN OTA 包。没有改变 MAIN 0.1.1 的安装清单或当前进程的版本。

安装分两阶段：先核验原件和应用摘要、备份、安装公开文件但将 S90 保持 0644；再通过已验证无回显的串口 read 数据行，从本机受限凭据加载并写入设备的 0600 数据文件，校验后清理父 shell 变量；check 通过后才原子替换 S50 并将 S90 设为 0755。没有让密钥进入参数、安装归档、普通日志或 Git。

回退安装配置时应先把 S90 改为不可执行，再恢复备份的 S50。该操作只影响后续启动配置；当前手工挂测不受影响。若将来已经由 supervisor 管理，则需安排应用窗口，通过 sv down 等显式管理服务后处理，不用 killall。回退未执行，板卡重启与掉电测试未执行。

## 实际验证

- 固定 BusyBox 1.38.0 官方源码，SHA-256=34f9ea6ff8636f2c9241153b9114eefa9e65674a45318ae1ef95bb5f31c53bb2；原源码未修改，配置与构建入口已入仓库。上游、GPL-2.0-only 及静态 musl 声明保留在 licenses/busybox/ 和设备 share/licenses/。
- 主机和匹配 GCC 10.3.0/musl 1.2.3 的 ARM 构建通过；目标 ARM 实际执行、掩码解析、64 位时间比较和已安装脚本 sh -n 通过。
- 12 项主机隔离集成测试全部通过，网络、RTC、系统时间均使用替身：含现有进程不重启、私有文件拒绝、DHCP 参数与掩码/接口校验、同地址续租、时间异常不标就绪、每日 RTC 写入额度、校时前不加载凭据/启动应用、目标 timeout 参数、真实 runsv 致命退出保持 down/重试限额及 svlogd 轮转。
- 主机测试先发现 64 位 test 配置和测试机 coreutils 可执行路径差异，补齐并修正；首次板端探测发现厂家 timeout 不支持 -k，探测未执行。启动脚本已改用实际支持的 timeout -s KILL，重新探测成功，初始失败原始记录保留。
- 真实 DHCP DORA 完成：路由器 192.168.0.1 提供 192.168.0.102/24、7200 秒租约、网关 192.168.0.1、DNS 8.8.8.8/114.114.114.114。观察 hook 只记录，没有应用地址、路由或 DNS；DHCP 探测退出 0。下次开机地址由实际租约决定，不承诺仍是 .102。
- 真实阿里 NTP 查询使用 -w（不设时钟），两个 IP 203.107.6.88、118.31.3.89 有多次有效应答，层级 2，偏差约 +2.24 秒（板端偏慢）。18 秒后由测试 timeout 主动结束，退出 137 是该受控探测的 KILL 结果，不是校时成功退出或主控故障。
- 板端安装 check、启用配置脚本和 S90 start 保护分支均退出 0。实际输出 Existing MAIN pid=6813 preserved; network/time services not started。没有调用原应用或板卡的重启操作。

## 安装时保留旧挂测（重启前历史）

2026-11-17 约 01:28 上海（板端时间）只读复核：

- 主控 PID 6813 和监控 PID 6814 的 start tick 均为 1947079，与本轮前一致；内核 bootId 仍为 fc449999-6473-4687-921d-abed19d97861。
- 当前地址仍 192.168.0.222/24、路由仍指向 192.168.0.1；resolv.conf 摘要始终为 2c54e29a5c20b260384c2641b63033e06f6f4f58162f9853024b941200992feb。
- 系统时间未设置。查询前后 epoch-uptime 基本一致，只有顺序秒级采样的边界差；没有启动常驻校时器，也没有写 RTC。
- 主控 RSS 22052 KiB、HWM 23860 KiB；最近样本 Linux 可用约 33452 KiB、MMZ 使用 392 KiB、oom_kill=0、overcommit=0；根文件系统可用约 3.8 MiB。
- 挂测仍写 /run/cubee-soak-main-0.1.1-20261116/samples.csv，主控仍写 /run/cubee-main/main.log。没有启动 /run/cubee/runsvdir.pid 指向的新管理器或接管当前日志。

已完成：源码、构建、主机隔离验证、DHCP/NTP 非破坏探测、持久凭据与配置安装、实际保护分支验证。待后续安排重启验收：从真实 rcS 自动获得地址、NTP 设置系统/RTC、首次 Go 装载与组合资源、MQTT/getConfig/版本/手机视频、冷启动新 bootId，以及掉电后的 RTC 保持。当前没有把这些未执行项目勾为完成，也没有得出 24 小时稳定性结论。

原始结果保存在忽略目录 build/startup-20261117/：host-integration-final.log、network-time-probes-result.json（首次 timeout 参数失败）、probes-final.json、package-final/manifest.json、public-files-installed.json、credential-and-check.json（不含密钥）、enabled-preserving-soak.json、installed-final-syntax.json、final-soak-readonly.json、verification-summary.json。不提交下载源码、二进制或真实凭据。
