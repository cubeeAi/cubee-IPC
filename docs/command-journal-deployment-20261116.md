# MAIN 0.1.1 板端部署与验证：2026-11-16

本次获准把 42f3c91 的命令记录容量修复部署到板端，只停止旧主控并启动新主控；没有重启板卡。手机 App 已实际确认实时画面，退出后会话与媒体资源释放，现保留新版在线挂测。

## 当前实际安装

| 项目 | 实际值 |
| --- | --- |
| 发布对象 | MAIN / FIRMWARE / 0.1.1；兼容修复递增 patch，未实现 OTA |
| 型号 / 芯片 | CB-CAM-001 / Hi3516CV610 |
| buildId | files-a4738b468b57cae9 |
| 主控 / 挂测 PID | 6813 / 6814 |
| Go 可执行文件 | /tmp/cubee-go-check-66ad9641/bin/cubee-ipc |
| C 媒体可执行文件 | /tmp/cubee-go-check-66ad9641/bin/cubee-media；没有替换 |
| 启动配置 | /tmp/cubee-go-check-66ad9641/live-main-0.1.1.json |
| 安装清单 | /tmp/cubee-go-check-66ad9641/main-installed.json |
| 组件校验清单 | /tmp/cubee-go-check-66ad9641/main-component-checksums.json |
| 持久控制状态 | /tmp/cubee-go-check-66ad9641/control-state.json；0600、schemaVersion=2 |
| 内核 bootId | fc449999-6473-4687-921d-abed19d97861，与切换前一致 |
| 内存 / 提交策略 | Linux/MMZ 64/64，overcommit_memory=0；全程未改 |

实际 Go ELF SHA-256=3d1c912c9708ad66504de81ac80b729f828e46caf57b459c6b95c8cb2726ab77，21037216 字节；C 保持 SHA-256=88b8a67b149bc72d4ba232b0a1c12bfcf46ff3888a22abc88a9019a9a1097369。安装清单摘要 4c37fded5ddcefe3b31c0f383c86d635dff266a2262d9589a2daf0f263f2abf1，组件清单摘要 b1ca26f5c932d30c1053255781fa372aedf08f3cd9ecda7bb49e13aa7eb5d096，均已读回比对。

上述 Go/C 摘要指可执行文件本身，模块级 sha256 仍省略。清单从真实两个 ARM 文件和 VERSION=0.1.1 生成，Go 文件是已验证的修复候选，版本来自安装清单，不在二进制内硬编码。没有创建、发布或安装 OTA 包，也没有改动系统镜像、启动环境、分区或驱动。

## 实际切换与备份

NAND 起始仅余约 3.6 MiB，不足同时保留新旧两个 ELF。公开产物经一次性、限定 LAN 对端的接收器传至 /mnt/sda1/cubee-journal-42f3c91-20261116，核对搬运归档及各文件 SHA-256 后使用；该目录在已挂载的 U 盘上。public-artifacts.tar.gz 为调试搬运归档，包含公开程序、无秘密配置、清单与脚本，不能当成正式升级包。

- 旧 Go 0.1.0 文件备份到 U 盘该目录的 cubee-ipc-0.1.0.backup；本机 build/version-reporting-20261116/cubee-ipc 同样保留。两份均核对原 SHA-256=0d37db3777b316a251686163cc9657f153393d1e18e10af97dd67cdea28d85b0。
- 在确认旧 PID 4852 的可执行路径和 start tick 后发送 TERM，确认退出；旧挂测监控自行记录 alive=0 后退出，没有停止其他系统服务。
- 退出后的旧控制日志、旧配置、安装清单、组件清单及主控日志保留在 /tmp/cubee-go-check-66ad9641/backup-journal-42f3c91/。未删除或清空真实 control-state.json。
- 利用主控停机窗口完成隔离 ARM 回归，再释放旧 ELF 的 NAND 空间，解压、校验新 ELF，更新清单并启动 0.1.1。该窗口包含验证工具额度排查，按分钟采样估算约 6 分钟应用离线；板卡与网络仍保持运行。
- 密钥只通过核验关闭回显的串口 read 数据行注入，进入主控环境；串口父 shell 和挂测监控环境已清除该变量，没有进入配置、参数、传输归档或日志。
- 生产应用和监控最终继续使用 NAND 上的程序/配置及 /run 日志，不依赖 U 盘中的测试程序运行。当前仍是手工开发部署，没有新增掉电自启动或回滚功能。

旧日志是 v1 备份，新程序继续写 v2。备份用于追溯和受控恢复；新命令执行后，不能把旧 v1 快照覆盖回来或用旧程序忽略 v2，否则会丢失去重历史。此次没有尝试回退。

## 板端独立回归

运行同一 internal/device 的 ARM 测试二进制（SHA-256=3a07743ae4f5670d1cd0ca2bb2aea223c59bb4abb7514b2ee701668c8867a2dc），仅选择 8 个新容量回归。测试使用模拟 MQTT 客户端和 /run 下独立临时日志，不连接平台、不读取设备密钥、不操作 MPP、不修改真实控制状态。它证明 ARM 上状态机与文件行为，不是生产 MQTT 下发 513 条命令的端到端压测。

首次 7 项通过，字节边界测试因原监控器 RLIMIT_FSIZE=128 KiB 失败，退出码 1，实际错误 cannot persist control transaction。监控器该限额作用于子进程所有文件，不只标准输出；被测日志上限是 256 KiB，因此先前主机不带该限制的测试能够通过。

为重现并消除验证工具限制，源码增加 MEMORY_GUARD_MAX_FILE_BYTES 构建选项；默认保持 131072，只为这次独立测试另建 524288 变体。主机实际检查默认写 200 KiB 在 128 KiB 处受限、退出 153；变体成功写满 204800 字节、退出 0。没有调整设备的全局文件或内存策略，原板端监控器保持原样。

~~~sh
source scripts/dev-env.sh
make build-memory-guard build-memory-guard-arm MEMORY_GUARD_MAX_FILE_BYTES=524288
~~~

单独部署变体 SHA-256=49dc35758fa4e56077f378f745da34f1a69cfdde3a0fd74658799e359d761408；测试设置 GOMAXPROCS=1、GOGC=20、GOMEMLIMIT=8MiB，监测预算 RSS 24576 KiB / 可用保留 10240 KiB / 60 秒，测试自身超时 50 秒。源码默认构建也已再次通过，常规输出恢复为默认额度。

修正工具额度后 8/8 全部通过，退出码 0、耗时 27.949 秒，采样 RSS 最大 20960 KiB、内核峰值 21120 KiB、系统可用最低 32104 KiB；oom_kill 仍为 0。覆盖累计 513 条、Pending/未确认 ACK/当前观看保护、全受保护 BUSY、最终 ACK 预留、旧格式 ID 迁移、同秒/乱序/冲突、字节额度和真实存储失败。上述数字是独立测试进程数据，不是生产主控长期资源数据。

原失败和通过的日志都保留，没有把首次失败改记为通过。串口脚本曾因单行过长未完整写入，随后改为短行分块传送并核对 SHA-256 后执行；未改变生产程序或状态。

## 真实上线与手机直播

- 14:59:18 UTC（22:59:18 上海），真实 MQTT TLS/getConfig 成功，产品 RNHLKVOHWCHQ、周期 60 秒；型号、版本来自已核对的清单。没有另起同身份 demo 或 MQTT 客户端挤占板端连接。
- 真实旧状态的 32 条命令原样保留（含指纹与 ACK），32→32；schemaVersion 从 1 变 2，结束 sessionId 16→16，待发 ACK 仍为 0。没有靠清空历史绕过容量问题。
- 15:03:09 UTC，收到新的观看并准备；15:03:11 LiveKit 入房完成并发出真实 H.264 首帧；15:03:21 用户退出后释放观看资源。
- 用户确认：能看到实时画面，已退出。C 媒体汇总 174 帧、9 个关键帧、2554177 字节，采集停止行记 drops=1；这些不是客户端接收帧数或零丢帧结论。
- 观看后真实日志为 34 条命令，新增 startLive/stopLive 都为 ok=true、DONE、Pending=false，带原平台 issuedAt；旧 32 条仍逐条一致，结束 sessionId 为 17、待发 ACK 为 0。
- 15:03:36 UTC 快照：主控 RSS 23676 KiB / HWM 23860 KiB，MMZ 已回到 392 KiB，oom_kill=0、overcommit=0，bootId 保持不变。

当前运行参数保持 GOMAXPROCS=1、GOGC=50、GOMEMLIMIT=12MiB，core=0、FD 上限 64。短时观看后的 RSS 与独立回归、待机值分别记录，不能把差值直接判为泄漏或承诺 24 小时通过。实际生产 MQTT 连续超过 128 条、长时间持续视频、断网故障注入仍未执行；不能用隔离回归替代这些结论。

## 继续挂测与证据

- 主控 PID 6813 和监控 PID 6814 保留运行，没有倒计时停止。
- 新窗口 /run/cubee-soak-main-0.1.1-20261116/samples.csv，每 60 秒采样、滚动最多 1440 条。
- 原 /run/cubee-soak-main-0.1.0-20261116/samples.csv 保留，末条 old PID 4852 为正常退出 alive=0；更早挂测窗口同样保留。
- 当前日志 /run/cubee-main/main.log；旧日志 /run/cubee-main/main-0.1.0-pre-journal.log；新监控日志 /run/cubee-main/soak-monitor-0.1.1.log。

原始证据均在忽略目录 build/command-journal-deploy-20261116/：candidate-manifest.json、staged-verified.json、stopped-and-tests-started.json、arm-regression-final.json（首次失败）、arm-regression-512-final.json（8/8）、guard-file-limit-check.json、installed-online-check.json、state-migration-comparison.json、live-verification-summary.json、live-and-final-readback.json。不提交凭据、厂商内容、开发缓存或 ELF。

最终只读复核（2026-11-16 23:07:00 上海）：新窗口已有 9 个样本，最后 PID 6813 / alive=1、RSS 22188 KiB / HWM 23860 KiB、Linux 可用 34056 KiB、MMZ 392 KiB、OOM 0。原 0.1.0 窗口 98 个样本已归档到本机，末条为正常应用退出。新旧 CSV 副本、final-soak-check.json 与 final-soak-summary.json 同存上述忽略目录；新监控仍继续运行。
