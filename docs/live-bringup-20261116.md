# 2026-11-16 真实板卡到手机直播联调

最终验收已通过：用户确认首次观看、退出重开、固定 64/64 正常重启后的观看均有真实实时画面。板卡与开发进程按用户要求保持在线挂测；过夜稳定性尚未完成，不把已启动挂测写成长期通过。

今日最终验收：用户已绑定的 Cubee 手机 App 收到 SC4336P 的真实视频帧。用户确认昨天的 Python demo 在电脑运行并模拟设备；完整包 scripts/ipc_live_demo.py 是已播放成功的会话流程参考，不作为板端硬件或三路容量证明。

## 已完成实测

| 层次 | 实际结果 |
| --- | --- |
| Go 离线入口 | 用户明确授权临时 overcommit=1 后通过；RSS 5168 KiB、系统余量最低 5748 KiB；每轮恢复 0 |
| TLS/getConfig | 板卡实际证书链/主机名校验、订阅、专用身份 getConfig 成功；RSS 峰值 6844 KiB，系统余量最低 5140 KiB；无硬件遥测/媒体，密钥环境已清理 |
| 5 分钟 MQTT 连接 | 实测 301719 ms，RSS 峰值 6772 KiB、系统余量最低 4932 KiB，用户/系统 CPU 1366/13 ms；退出 0、无 OOM，提交策略恢复 0 |
| 32 MiB BSS 对照 | 原策略 0 时装载失败；临时策略 1 时同一 C 文件退出 0，峰值 RSS 340 KiB；支持装载提交策略原因，不能把 BSS 大小当作同等物理占用 |
| 官方 LiveKit SDK 无联网初始化 | 固定 server-sdk-go/v2 v2.19.0；ARM 构造 room/H.264 track 并 GC，峰值 RSS 7528 KiB，系统余量最低 3688 KiB；没有入房或发布，不能称为 RTC 链路通过 |
| SC4336P H.264 | 同版 SDK 新 C 后端在实板 5 秒取得 76 个完整 Annex B AU、4 个关键帧、1048790 字节；首帧 19518 字节，包含 IDR/SPS/PPS；不保存视频内容 |
| 媒体资源 | 摄像探针 RSS 峰值 1532 KiB、系统余量最低 5100 KiB；运行中 MMZ 快照占用 37880 KiB；退出后恢复为 392 KiB，通道已释放 |

Linux 32 MiB/MMZ 96 MiB、bootargs、分区、RTC 和持久启动配置仍未改。临时内核策略的授权已经取得并用于上述有限测试；最后回读仍为 0。当前只有分项验证，完整采集与 WebRTC 的同时运行内存余量尚待测。

## 源码与接口

- media/src/backend_hi3516.c 已从占位改为真实 SDK 后端；直接调用匹配的 MPI API，并构建厂家原样 common VI/ISP/SYS 辅助源。厂家源码/库保持忽略且未修改，不使用二进制补丁。
- 仅支持 boards/hi3516cv610-sc4336p/media-720p.conf 的明确固定配置：SC4336P 1080p30 输入，1280x720@15 H.264 Baseline 输出，CBR 参数 1200 kbps。这里是配置值，不把短测字节量当作长期码率达标。
- 媒体层独占进程锁，分包/512 KiB AU 有上限；复制后释放 SDK stream，再回调；首帧必须有完整 IDR/SPS/PPS；IDR 请求通过采集线程执行，失败与退出清理所有已取得资源。
- media/src/main.c 已实现 Unix stream CIPC v1 的 32 字节显式序列化与完整帧发送，发送预算 80 ms，接收关键帧请求；新增 --probe 模式只统计真实帧，零帧或零关键帧不能通过。C/Go Unix 路径仍待联测。
- 新 CMake 接受 CUBEE_MPP_ROOT（匹配 SDK smp/a7_linux/source），保留 host stub 明确失败；真实后端和 stub 均已构建。第一次链接遇到 SDK 不提供 close_fd，已按 MPI 借用描述符生命周期修正；第一次实板创建 VENC 因遗漏 frame_buf_ratio 返回非法参数，按 SDK 默认 75 修复后通过。
- 早期独立 LiveKit 资源探针位于 build/_rtc-resource-probe；随后正式 go.mod 已固定 LiveKit v2.19.0，并实现 RTC 与按次观看控制源码，真实入房/客户端播放仍待验收。按 startLive → ACCEPTED → startLiveSession → 入房/发布/首帧准备 → DONE，容量 1，准备态计入容量。

## 文件传输与隐私

COM8 通过关闭回显及 read 数据行注入密钥，不把密钥写入 shell 命令历史、参数或日志；每轮测试后清理父 shell 环境。公开 CA 与 MQTT TLS 校验保持开启。

tools/board-file-receiver 为一次性公开构建产物接收器，显式绑定板卡局域网地址、只允许开发机 IP、有限文件长度/超时、O_EXCL 拒绝覆盖。已通过完整传输/拒绝覆盖/截断主机测试，再经 COM8 小文件校验上板。它不用于设备密钥、JWT 或媒体。端口只在文件接收期间开放，收完退出；开发机原 Python 阻止规则不变，早先 TFTP 临时规则已删除。

SDK/工具与所有产物仍在忽略目录。本次普通应用文件部署使用 /tmp/cubee-go-check-66ad9641（实际为 UBI 根分区），没有刷写镜像。已经核对摘要并删除本轮自有的大压缩包、RTC 探针以释放空间，主机证据及源产物保留。

## 当时待完成（后续结果见下文）

1. 验证 C/Go Unix 完整帧路径与 IDR 恢复。
2. 将已验证 demo 的独立会话、接纳/完成、凭据关联、幂等及回收语义实现为 Go 控制状态机；仅上报实际能力和版本。
3. 接入官方 Go SDK 单路预编码 H.264 发布，测量与采集同时运行的峰值；需要改变 Linux/MMZ 或重启时，先提供具体方案并单独授权。
4. 用户在已绑定手机 App 点击观看，实际看到实时画面后才记为端到端播放通过；验证停止观看后资源回收。

证据：build/memory-verification-20261116/board-go-offline-policy1-rss8.json、board-tls-getconfig-1.json、board-hold-1-final.json、bss-large-policy1.json、rtc-resource-board-run.json；以及 build/live-bringup-20261116/camera-stage1-manifest.json、camera-probe-1.json、camera-stage2-manifest.json、camera-probe-2-start.json、camera-probe-2-final.json。所有前次失败均保留，没有把任何未执行项目写成通过。

## C/Go 联合测试：保护停止

包含正式 LiveKit 依赖的新 Go ARMv7 产物已交叉编译，主机自有 cmd/internal 竞态测试与 vet 通过。新增真实 C/Go 探针、重启后 ACK 阶段保留、准备态容量 1、匹配停止和响应双字段关联测试。首次宽泛 go test ./... 扫入 build/cache 内下载依赖的测试并失败；调整为自有源码范围后通过，不把依赖缓存失败冒充项目失败或全树通过。

新 Go 与 C 采集联合运行触发系统余量保护：2881 ms，Go 峰值 RSS 7408 KiB，系统可用最低 2020 KiB；返回 125，未达到 30 帧及 IDR 验证标准。C 退出统计仅 1 帧；不记为桥接通过。测试后 overcommit=0、MMZ 392 KiB、oom_kill=0。证据：go-media-1-start.json、go-media-1-final.json。

已准备 [临时内存布局方案](temporary-memory-layout-20261116.md)，执行涉及重启和本次启动 MMZ 边界，等待单独授权。源码中的 RTC/会话实现仍在验证，手机播放未通过。

## 用户授权后的临时 64/64 实测

用户明确允许一次临时布局重启。COM8 已中断自动启动；U-Boot 实际提示符为裸 #，首次等待器未识别该提示符，保留日志并只读确认后继续，没有第二次重启。回读 bootargs/bootcmd 与原分区一致，只在 RAM setenv mem=64m 和 init=/bin/sh，未 saveenv。

已以原 NAND 内核启动，核对 MemTotal=58236 KiB、无预加载模块；仅挂载所需运行文件系统，再以原厂家加载器 -mmz_start 0x44000000 -mmz_size 64M 装载，返回 0。MMZ 区间已配套，未运行原 S50 外围寄存器测试。Linux 启动时驱动给 eth0 分配随机 MAC；初次链路协商及邻居建立时 ping 失败，随后实测网关及开发机均 2/2 成功，没有更改持久网络。

真实 C/Go Unix 探针通过：Go 收到 30 AU、3 个关键帧、422481 编码字节，主动 IDR 验证成功，实际 SPS profile-level-id=42001f；总计 10153 ms，Go RSS 峰值 10928 KiB，系统可用最低 35884 KiB。退出 0，MMZ 回到 392 KiB，overcommit 恢复 0。C 统计包括启动/停止边缘帧，与 Go 的 30 帧计数口径不同，不记录原始视频。

已部署 live-2 构建与真实摘要清单，按授权在 600 秒内存监测下启动 --connect（GOMEMLIMIT=12MiB、GOGC=50、RSS 上限 32 MiB、系统预留 8 MiB）。父 shell 密钥立即清理。此行只记录启动，尚未证明入房或手机视频。

证据：temporary-reboot-bootloader.log、bootloader-original-env.json、bootloader-volatile-64.json、temporary-64-kernel-boot.json、temporary-64-mounts.json、temporary-64-mpp-load.json、temporary-64-probe-final-network.json、temporary-64-network-recheck.json、live-stage-2-manifest.json、live-2-start.json。日志/产物位于 build/live-bringup-20261116/。

## 两轮完整观看及最终重启回归

临时 64/64 下两次独立观看都由用户确认实时画面。持久日志有两条 startLive DONE、两条匹配 stopLive DONE、两个结束 sessionId、零待发 ACK。整轮 345665 ms，Go/进程使用统计峰值 RSS 25204 KiB、系统可用最低 28092 KiB、用户/系统 CPU 26090/1592 ms，正常退出 0；MMZ 恢复 392 KiB，overcommit 恢复 0、oom_kill=0。这里只说明该轮负载，不作为过夜/并发能力。

用户随后要求固定内存，现已 [保存并正常重启验证](memory-layout-20261116.md)。最终 live-3 构建的源码包含旧媒体连接不能取消新进程、取消入房不能继续建立连接的回归保护；Go 全树 race/vet 与 ARMv7 构建通过，真实 MPP 的 Makefile 入口也通过。首次许可收集误匹配了上游 license_test.go，已从许可副本排除；保留 76 模块的 99 份真实许可/NOTICE。

最终部署 Go SHA-256=b59bd96e1b2eb9fee6d47e62c0b9d7287a224bbaec3b5650e3fc6f4cd88968bb；真实安装清单同步更新。原始 overcommit=0 下上线并取得 getConfig，用户再次确认重启后的手机直播正常。日志显示新的独立 session 入房/首个真实 H.264 帧，观看结束后媒体清理；视频配置仍为单路 1280x720@15，无音频/录像声明。

按用户“板端不要关、挂测”的要求，保留 Go PID 1158 在线，无测试倒计时，未再重启或停止。当前 C 只在观看时运行。只读采样源码在 tools/board-soak-monitor，板端 /run/cubee-soak-20261116/samples.csv，每 60 秒、最多 1440 行，记录实际 RSS/HWM、可用内存、MMZ、CPU tick 与 OOM，不读取或保存媒体/鉴权。初版因目标无 awk 退出，已改为实际具备的 ash/read/cut/sed；串口校验摘要后部署。局域网传输该小脚本超时也保留，改 COM8 传输，没有更改防火墙或影响直播。

挂测不自动停止/重启应用，不等于物理内存隔离。内存布局已持久，开发应用、网络和校时尚未做掉电自启动。用户已明确“本地提交完，今天任务完成”；本次只创建本地 Git 提交，不推送或新建远程仓库。

最终证据：live-2-complete-evidence.json、live-2-final-control.json、live-2-stopped.json、policy0-media-final.json、persistent-media-3-final.json、live-3-online-check.json、soak-monitor-working.json，均在 build/live-bringup-20261116/。历史失败和阶段记录保留。


## 按用户新规范修正版本上报

用户随后要求统一 MAIN / FIRMWARE、纯三段版本 0.1.0、型号 CB-CAM-001 / 芯片 Hi3516CV610，并补充实际 bootReason。已获准仅切换主控后上线，新 PID=4852，内核 bootId 不变，当前原因 UNKNOWN。原 PID 1158 的挂测记录保留，新进程继续挂测。未做 OTA，也未再次重启板卡。最新安装路径、摘要对象及识别限制以 [版本与部署记录](version-reporting-20261116.md) 为准。

## MAIN 0.1.1 主控修复复验

命令日志 128 条耗尽修复已于同日按授权上线，仅重启主控，板卡 bootId 不变。当前 PID 6813、挂测 PID 6814；真实 getConfig 正常。15:03:09 UTC 收到新的观看，15:03:11 发送首个真实 H.264 sample，15:03:21 释放观看；用户确认手机实时画面并已退出。真实控制日志由 v1 迁至 v2，旧 32 条原样保留，新增 startLive/stopLive 均 DONE，MMZ 回到 392 KiB、OOM 为 0。板端独立容量回归 8/8 与生产 MQTT 的验证边界、实际安装及持续挂测路径见 [0.1.1 部署记录](command-journal-deployment-20261116.md)。
