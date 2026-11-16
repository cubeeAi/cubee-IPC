# 2026-11-16 Go 内存与板端 MQTT 验证

当前结论：原 Linux 32 MiB/MMZ 96 MiB、vm.overcommit_memory=0 条件下，Go 1.27.4 程序在离线装载阶段失败，尚不能进入稳定性观察或实板 TLS/getConfig。没有将主机通过写作板端通过。所有数字来自下面列出的实际证据；临时内核策略测试仍待明确授权。

## 128 MiB 与 7 MiB 的区别

| 范围 | 本轮实际状态 |
| --- | --- |
| 板卡物理内存 | 128 MiB，当前分配 Linux 32 MiB / MMZ 96 MiB |
| Linux MemTotal | 25748 KiB（约 25.1 MiB），低于 32 MiB 的部分为内核/保留等开销 |
| 本轮开始 MemAvailable | 7172 KiB（约 7 MiB），是当前普通应用可用余量，不是物理内存总量 |
| 内核 Slab 快照 | 6696 KiB，其中 SUnreclaim 5864 KiB；包含在 Linux 使用中，不与保留区重复相加 |
| MMZ | 前阶段无摄像负载快照为总量 98304 KiB、剩余 97912 KiB，不能直接供 Go 堆分配 |
| 隔离与内存策略 | 无 swap，/proc/cgroups 和 /sys/fs/cgroup 不存在；overcommit=0，ratio=50，min_free_kbytes=1024 |

没有改 bootargs、MMZ 边界、分区、固件或停止未知服务来腾空间。尚未施加媒体负载，不能根据空闲 MMZ 决定应当重新划分多少。

## 测试边界与工具

- 工具源码 [tools/board-memory-guard/main.c](../tools/board-memory-guard/main.c)，构建入口 `make build-memory-guard build-memory-guard-arm`。仅监测/终止被测子进程组，以 10 ms 周期采样该进程 RSS 和系统 MemAvailable，退出时再读内核峰值 ru_maxrss。它是采样保护，不是硬 RSS 限额，不能保证采样间绝不会发生瞬时峰值或 OOM。
- 本轮预算：RSS 5120 KiB、系统保留 2048 KiB；离线测试最长 20 秒，Go 环境 GOMAXPROCS=1、GOGC=20、GOMEMLIMIT=2MiB。子进程 core=0、日志 128 KiB、FD=32、CPU=墙钟预算+2 秒、地址空间=1 GiB、数据段=64 MiB；最后两个不是物理内存限制。只将诊断子进程 oom_score_adj 提为 1000，其他进程不变。
- GOMEMLIMIT 只约束 Go 管理内存的软目标，既不覆盖二进制映射等全部 RSS，也不承诺始终守住上限，依据 [Go 官方 GC 指南](https://go.dev/doc/gc-guide)。Go ARM 的大块未提交地址预留不能被当作同等物理占用，地址空间限额也不能直接设成 7 MiB。
- 监测工具首次 ARM 构建因 musl time64 的 printf 类型不匹配失败，已修正为显式 long long 并通过 -Werror；主机退出码保持、超时、RSS 超限、启动余量拒绝四项验证通过，CLI 三项无效组合验证通过。
- MQTT --probe-hold 在 getConfig 成功后观察同一连接，最多 10 分钟，无 versionInfo、硬件遥测或媒体。新增三项后 22 项主机 race 测试、vet 与主机/ARM 构建通过；这不代表板卡持续运行通过。

## 程序传输与实际文件

开发机已存在 Python 入站阻止规则，白名单 TFTP 仍超时。原有规则未更改，本次临时 CubeeIPC-BoardMemory-TFTP-20261116 放行已删除、自建服务已停止，1069 不再监听。没有通过 TFTP 传设备密钥。

读取厂家 SDK BusyBox 1.34.1 的 miscutils/rx.c，核对 STX/1 KiB/CRC 支持。先用 626 字节无密钥配置验证 CRC 及 SHA-256；随后 COM8 115200/8N1 传 2796220 字节压缩包，2731 块、255.325 秒、0 重传，包和三份文件摘要一致。厂家 rx 成功路径实际返回 1，不能只按 shell 返回码认定失败；本轮依据协议 ACK、长度、摘要与解压结果确认。源码原文仅读取，未修改厂家实现。

| 产物 | 字节 | SHA-256 |
| --- | ---: | --- |
| Go 1.27.4 ARM 当前程序 | 6750368 | 2bbcb166eee81b97e697cda2940337a7b4c513bef129d9ea075a7ff86567ea57 |
| ARM 内存监测工具 | 24028 | 1059b40fde6aba63ba8af057029c364681f730f6e0807782f8f2a548c165ad70 |
| 无密钥板端诊断配置 | 626 | 839af0d07b927316fed4ec7d5f28e55650bc74a6f1f646df82f4ac9e478ef97c |

文件放在本轮专用 /tmp/cubee-go-check-66ad9641/，该目录实际位于 UBI 根文件系统，是普通应用文件部署；没有刷写系统镜像。公开 CA 仍在 /run/cubee-check-66ad9641/mqtt-root.pem。解压后根分区可用 8488 KiB，MemFree 1612 KiB、MemAvailable 6924 KiB（文件缓存可回收，不能只看 MemFree）；设备密钥尚未传输。

## 原策略下的实际装载结果

| 对象 | 结果 | 内核峰值 RSS | 说明 |
| --- | --- | ---: | --- |
| 原最小 C 程序 | 退出 0 | 此轮仅复查执行 | 当前 loader/串口继续正常 |
| Go 1.27.4，离线配置入口 | SIGSEGV / 139，约 19 ms | 252 KiB | 应用日志为空，未进入 MQTT |
| C 对照，256 KiB BSS | 退出 0，约 16 ms | 340 KiB | 只打印缓冲地址，不访问缓冲区 |
| C 对照，32 MiB BSS | SIGSEGV / 139，约 15 ms | 268 KiB | 同样未访问缓冲区，无应用输出 |

内核 oom_kill 在测试前后均为 0；最后 MemAvailable 6936 KiB、Committed_AS 1152 KiB。CommitLimit 快照为 12872 KiB；overcommit=0 是启发式策略，不能把这个 CommitLimit 当作该模式的简单硬阈值。上述对照支持 ELF 大 BSS 的内存提交/装载失败判断，而不是 Go 已实际使用 32 MiB 堆或触发 OOM。改变单一策略后的因果对照尚未执行，因此保留这一判断的边界。

Go 1.27.4 ELF 可写段 MemSiz=0x20741f4，其中 crypto/internal/fips140/drbg.memory 符号为 33554432 字节。固定版本源代码 entropy_fips140.go 说明该非指针 BSS 在非 FIPS 模式不触及物理页；这仍不能绕过内核的装载提交检查。没有修改标准库、二进制、密码算法或 TLS 校验。

## Go 1.26.11 独立对照

从 [Go 官方稳定版元数据](https://go.dev/dl/?mode=json) 核对并独立安装 go1.26.11.linux-amd64.tar.gz，66999944 字节，SHA-256 9849f4e04ee35303714e34fbc3ac8ab44ea3e448a95aa182f91e3b9b79c710ec；保留 Go 1.27.4 和默认环境不变，使用官方命令关闭该开发机工具遥测。

同源代码完成 22 项 race 测试、vet、主机/ARM 构建。ARM 文件 6095010 字节、SHA-256 4c659d88b84624a23210e57cfe577dca952ddcaafa375e0ab903108ecfda0e57；但可写段 MemSiz 仍为 0x2072340，含同量级 32 MiB BSS，未重复传输/运行，不能当作兼容性修复。

## 待授权的单变量对照

原策略继续为 0。已准备 [run-with-temporary-overcommit.sh](../tools/board-memory-guard/run-with-temporary-overcommit.sh)，仅通过 sh -n，尚未在板卡执行。它要求明确授权及显式参数，获得互斥锁后短时写 1，运行同一受监测子进程，再恢复并回读 0；不改持久 sysctl、内存划分或重启。

获准后顺序：先同一 Go 离线启动；只有通过且余量满足预算，才经关闭串口回显、read 内建命令数据行注入密钥（不进命令历史/日志），进行带证书链与主机名校验的 TLS/getConfig；随后同连接观察并记录 RSS、系统余量与 CPU。测试后确认策略恢复、密钥环境清理和资源退出。若仍失败，则明确记录原因，不能绕过 TLS 校验或直接修改 Linux/MMZ 布局。

## 证据目录

全部原始记录位于忽略目录 build/memory-verification-20261116/，源码备份使用 _before 避免 Go ./... 把备份当作包。主要记录：board-preflight.json、go-race-tests.log、go-vet.log、go-build.log、guard-build.log、guard-host-tests.json、guard-transfer.json、artifact-transfer-start.json、serial-transfer-preflight.json、xmodem-small-transfer.json、xmodem-artifacts-transfer.json、serial-artifact-manifest.json、archive-board-hash.json、unpack-board-artifacts.json、board-go-offline-1.json、go-loader-failure-diagnostics.json、bss-probes-manifest.json、bss-controls-board-run.json、official-go-stable-downloads.json、go-compat-install.json、go126-build-results.json、go126-arm-elf.log。没有设备密钥、原始 MQTT 鉴权报文、媒体 Token 或媒体素材。

## 最新后续阶段

用户已明确授权有限的临时内核提交策略测试，已完成板端 TLS/getConfig 与五分钟观察，每轮恢复 0；真实 SC4336P 完整 H.264 也已取得。今日最终验收为手机 App 观看真实板卡直播，完整链路尚未通过，阶段结果与后续工作见 [真实直播联调](live-bringup-20261116.md)。前文“等待授权/未上板”的条目为当时阶段状态。


最终更新：真实手机直播及固定 64/64 重启回归均已通过，overcommit=0，按用户要求保留板端进程挂测；实际结果、历史失败及边界见 [最终联调记录](live-bringup-20261116.md)。
