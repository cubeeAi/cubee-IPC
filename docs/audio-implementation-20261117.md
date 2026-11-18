# #65 板端听音与全双工对讲实施：2026-11-17

已获用户明确授权部署 **MAIN / FIRMWARE 0.2.0**，仅重启主控，板卡未重启；当前 MAIN PID 7840，挂测 PID 7891。原 0.1.1 挂测窗口和安装备份保留。用户要求麦克风按正常处理继续开发；本轮没有复做硬件接线排查，也没有把主机回归写成实板出声成功。

## 协议与上游

实现依据 [#65](https://github.com/cubeeAi/AiBot/issues/65) 与固定音频合同 9b5e2dde3ac2dc929b257489fbc7d12e7a898d36。再次读取 issue updatedAt=2026-11-17T04:39:43Z：Core/Web 已部署 v0.2.102，固定发布提交 d0f2f42be8013f5e2a90e131f322b72e4aedba25；手机 App 仍待适配。已对比新协议 9.1～9.5 与原定稿逐字一致，9 个 JSON 示例均通过解析与 1024 UTF-8 字节预算；9.6 末段更新 Web 端实现状态。最新快照和摘要位于 downloads/cubee-ipc-audio-contract-d0f2f42b/。

联合测试前须结束旧观看并新建会话，领取拥有 data 权限的新 Token。Web 可作为已部署的联合入口；手机 App 的配套适配不由本次板端修改替代。上游隔离测试不是板端实测。

## 本轮实现

- internal/audio：完整信封/真实来源校验、正安全整数 seq、过期、原包幂等回执、来源水位、实际状态、可取消方向工作者和停止优先；不扩展 MQTT 建会/发话授权。
- C 同一媒体进程：独立私有 .audio 端点、公开 MPP AI/AO/Codec ioctl、16 kHz signed16 单声道、标准 Opus 1.5.2 编解码、变长包接收、有限 PCM/驱动缓冲。采集先复制再 release，空闲不采音；未占用的 AO 才由本实例初始化。
- Go RTC：预编码 Opus microphone 发布、真实 viewer + exact publication SID + microphone source 订阅、静音预发布准备、首个有效 AO 写入事实、重排/丢旧和轨道生命周期回收。音频发现异步，不阻塞视频 DONE；发话不暂停已有听音。
- microphoneEnabled：独立持久全局采集许可，false 取消准备/发布，保留合法下行；true 不恢复旧听音。日志 schemaVersion=3 兼容读 1/2，旧字段缺失时许可默认 true，但新观看默认不采音。回退 0.1.1 必须配套恢复升级前日志。
- AEC：保留实际 AO 写入 PCM 的参考入口，未接算法，明确 aec=false；不声明回声消除通过。

控制缓存、SID 退休上限、超时和本地消息布局详见 [接口](interfaces.md)。原 C 2/3 音频类型及未关联会话的旧 RTC 入口保留为明确不支持，实际新路径必须使用带代际 .audio 扩展，两程序随同一 MAIN 对象更新。

## 实际验证

| 范围 | 本轮结果 |
| --- | --- |
| Go 全仓主机并发回归 | go test -race -json ./...：6 个包、55 个顶层测试通过；包含子用例共 65 个通过，无失败 |
| Go 静态检查 | go vet ./... 通过 |
| C 主机协议 | 真 Unix 字节流的 stub 能力/错误、半帧超时及关闭清理通过 |
| C 标准编解码 | 真实 libopus 编码、2.5/5/10/20/40/60/120 ms 解码与错误时长拒绝通过；临时合成 PCM，无真实录音 |
| 控制重点 | 来源/类型、重复键、缓存满仍停止、旧 SID 与错误 owner、准备中关闭、全局关闭与重新许可、先到首写、设备共享 seq、RTP 回绕/丢包窗口、真实 socket 代际过滤、全局许可持久化通过 |
| 信令边界 | net.Pipe 实际阻塞写的本地/更早调用者期限测试通过；公开 Dialer 包装，未关闭 TLS 校验 |
| ARMv7 | Go 1.27.4 CGO=0 ARMv7 与厂家 GCC 10.3.0/musl 配套 MPP/Opus 构建成功；未在 x86 执行 ARM 程序 |
| 注释及差异 | 涉及自有源文件按物理行检查至少 30% 注释；git diff --check 通过，保留原用户注释改动 |
| 实板新音频 | 已部署并完成手机 Web 远程发话时 AI/AO 同时运行、退出回收的观测；真实听感、同时说话声学效果及回声仍未验收 |

首次全仓命令将忽略目录中为保护用户改动保存的局部备份当成 Go 包，因此备份包构建失败；实际源码测试通过。已在备份目录加入独立 go.mod 隔离后，重新执行上述最终命令完整通过。没有删除或修改原备份源码。

## 构建与候选安装材料

在 WSL Bash：

```sh
source scripts/dev-env.sh
make test-audio-c
make build-go-arm
make build-media-arm CROSS_COMPILE=/matching/arm-v01c02-linux-musleabi- MPP_ROOT=/matching/SDK/smp/a7_linux/source
```

Opus 官方包摘要 65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1；脚本固定版本与构建参数，源码和输出均位于忽略目录，许可见 [COPYING](../licenses/opus-1.5.2-COPYING.txt)。

本轮实际产物单独位于 build/audio-implementation-20261117/armv7/；候选安装树为同目录 candidate/，包含两个 bin、统一 MAIN 安装元数据/独立执行文件校验及 Opus 许可。未生成 OTA、未提交二进制；随后按授权更新生产程序、MAIN 元数据与启动校验清单。两个 SHA-256 均为完整可执行文件摘要：

| 文件 | 字节 | SHA-256 |
| --- | ---: | --- |
| cubee-ipc | 21168288 | c0847b51b61b0421bcd4d46387340a04f6bc24a1016c7fd85f940db02613909f |
| cubee-media | 879268 | a999596ac6d6eb772b8f19bbc8cffac7bb2b92852dda8c79ee04f3c346d35d78 |

真实日志与结果：build/audio-implementation-20261117/ 内的 go-tests-final.jsonl、go-vet-final.log、ctest-final.log、c-arm-final.log、results.json、comment-audit.json；标准库主机/ARM 构建清单位于 build/audio-opus/。

## 原挂测只读核验

COM8 读取 bootId=b9c46349-2822-4c07-846d-a62cd9e64b36；MAIN PID 1342、start tick 54339，挂测 PID 1378、start tick 65882 均与原快照相同；overcommit_memory=0。原始输出 board-preserved.json。最新样本 epoch=1794893991、uptime=19520、PID=1342、RSS=22480 KiB、HWM=24348 KiB、MemAvailable=31220 KiB、OOM=0，属于 **0.1.1 原进程**，不是候选音频资源测试。

## 实际部署与远程 Web 验证

用户确认“现在切换并继续挂测”后执行。USB 在此前重启后回到 device，本次依据此前切回 U 盘 HOST 的要求恢复 host，既有 U 盘自动挂载 /mnt/sda1；没有格式化、分区或文件系统修复。内核提示上次卷未正常卸载，本次只在新目录写公开搬运材料并逐文件读回校验，应用运行不依赖 U 盘。调试归档 8113418 字节、SHA-256 d1ada06bdb101b9d8f7f53040d8d490158876b2ada35c7cbfe1cd992704e5cab，不是 OTA 包。

旧两个 ELF 先复制到 /mnt/sda1/cubee-audio-0.2.0-20261117/old-bin/ 并分别核对原 SHA。私有配置、控制日志、版本清单、启动摘要和旧主控日志备份到 NAND /tmp/cubee-go-check-66ad9641/backup-audio-0.2.0-20261117/，未复制 device-secret。仅 sv down/up 主控服务，network/clock 监督器保持原进程；NAND 空间不足容纳双份 ELF，因此备份核验后才移除旧 inode 并复制新文件。安装检查全部通过，INSTALL_EXIT=0。

安装路径仍是 /tmp/cubee-go-check-66ad9641/bin/cubee-ipc、bin/cubee-media，版本清单 main-installed.json 与 main-component-checksums.json 已更新。配置沿用原 live-main-0.1.1.json 文件名，其安装版本由新清单表达为 0.2.0；没有在文件名推断版本。启动安装摘要只替换这两个 ELF 并新增 Opus 许可、挂测脚本摘要；原网络/时钟/凭据配置不变。

06:03:48 UTC（北京时间 14:03:48）真实 TLS/getConfig 成功，产品 RNHLKVOHWCHQ、周期 60 秒。新 MAIN PID 7840、start tick 2093997，监控 PID 7891、start tick 2116310；bootId 仍为 b9c46349-2822-4c07-846d-a62cd9e64b36、overcommit_memory=0。原 0.1.1 监控记录旧 PID 1342 的正常退出 alive=0 后自行结束，旧文件保留。

用户不在设备旁，只能对手机讲话；改用已部署 Web 完成远程数据路径测试，不将其描述成现场声学验收：

- 06:08:52 UTC 新观看开始，06:08:55 发出真实 H.264 首帧，C 媒体 PID 7944。
- 用户确认手机 Web 已开启听音和对讲、正在说话。06:09:20 实际 AI/AO 同时为 16 kHz、16 bit、mono、320 点、5 驱动帧；AI ch0 user_get=user_release=1136，用户深度 2；AO 非静音、-12 dB、缓冲读写索引均为 4，确认实际路径已进入采播处理。没有保存用户语音。
- Go 此时 RSS/HWM=24572 KiB，OOM=0。挂测在活动观看中记录 MMZ=37924 KiB、Linux 可用=27676 KiB；这是一次采样，不是峰值/容量承诺。未取得稳定的 C 进程 RSS、分段 CPU 或端到端延迟基线，不伪造百分比。
- 06:09:39 UTC 观看结束，媒体汇总 686 帧、26 个关键帧、10289751 字节；这是板端发送计数，不是客户端接收帧数。随后媒体进程退出，AI/AO 无活动通道，MMZ 返回 392 KiB，主控保持原新 PID。
- 控制日志 schema 2→3，原 40 条命令逐条一致，新增 startLive/stopLive 后为 42 条，结束观看 20→21，outbox=0。真实日志和备份权限均为 root/0600，没有清空历史来绕过容量问题。
- 最终挂测样本 epoch=1794896055，MAIN RSS=22680 KiB、HWM=24572 KiB、Linux 可用=31404 KiB、MMZ=392 KiB、OOM=0、alive=1。新窗口 /run/cubee-soak-main-0.2.0-20261117/samples.csv 每分钟继续采样，无倒计时停止。程序与监控均从 NAND 运行。

原始记录为 deploy-*.json、live-audio-active-first.json、live-audio-active-second.json、results.json。旧候选阶段结果保存在 results-before-deploy.json，未将其改写成当时已部署。

## 剩余验收与厂家日志

仍待现场确认板端扬声器实际出声、手机收到可辨人声、双方同时说话的可懂度；AEC 算法未实现，继续如实 aec=false。停止发话仍保留听音、全局麦克风关闭、故障注入和长期音频资源基线已有相应源码/主机测试，本轮未逐项完成实板验收；不能用一次远程发话代替这些结论。手机 App 适配仍按上游 issue 状态推进。

用户要求提供上午原厂环回日志，已整理 build/manufacturer-audio-20261117/iTOP-Hi3516CV610-麦克风原厂环回日志-20261117.zip，共五份文本/JSON：问题说明与厂家确认项、原厂运行中/退出后 AI/AO 输出、补充录音统计、文件校验与来源。不含凭据、账号、网络身份或原始音视频，没有代用户发送给厂家。原始采集文件仍在本地忽略目录保留。
