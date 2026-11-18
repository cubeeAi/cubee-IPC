# Issue #65 音频功能开发接续：2026-11-17

用户最新要求：新开会话，按服务端更新后的 issue 开发新功能；“开发暂时按麦克风正常来做”。请在新会话直接推进本仓库板端实现，不再把麦克风物理排查作为开发前置条件。之前板端未验收到人声的事实保留，不把这个开发假设写成实板通过。

## 最新执行要求

用户补充：“按协议来就好了，服务端已经在做了”。板端按 #65 已确定的协议方向自主推进，不等待服务端实现、提交或部署完成；不再要求用户先协调后端完成工作。麦克风继续按可用假设开发，保持现有挂测。

优先完成本仓库控制状态机、C/Go 音频路径、指定轨道门禁、同时采播、资源回收、适当主机测试和 ARM 构建。用隔离夹具验证暂未可用的服务端与客户端交互，明确记录模拟验证范围；跨端权限和线上部署只影响后续联合验收，不作为整个板端开发的前置条件。

完整第 9 节及配套文件已取得并固定到 9b5e2dde3ac2dc929b257489fbc7d12e7a898d36，直接读取下述本地快照开发。服务端权限代码已提交推送、尚未部署；板端开发与服务端并行推进，线上联合验收再使用新签发凭据。

## 先读什么

1. AGENTS.md（当前长期规则含中文注释和至少 30% 的物理行要求）。
2. 本文、docs/interfaces.md、docs/architecture.md、docs/development.md。
3. docs/boot-acceptance-20261117.md、docs/audio-hardware-20261117.md、tools/board-audio-probe/README.md。
4. [AiBot #65](https://github.com/cubeeAi/AiBot/issues/65) 的最新正文和回复，再读取本节所述完整新协议。
5. internal/rtc/livekit.go、internal/device/live_service.go / live_session.go / live_state.go、internal/media/frame.go / process.go；media/include 与 media/src 的现有实现及构建入口。修改前先读当前代码，保留其他工作。

## 已核对的固定协议与源码状态

[Issue #65](https://github.com/cubeeAi/AiBot/issues/65) 正文更新于 2026-11-17T04:13:30Z（上海 12:13:30），本次已真实读取，评论列表为空。协议文档与 Core Token 权限改动已提交并推送到 develop，固定提交为 **9b5e2dde3ac2dc929b257489fbc7d12e7a898d36**。完整 IPC 音频第 9 节已可读取，不再缺少主稿或等待服务端本地路径。

正式主稿：[WebRTC 实时控制协议第 9 节](https://github.com/cubeeAi/AiBot/blob/9b5e2dde3ac2dc929b257489fbc7d12e7a898d36/doc/接入/设备/WebRTC实时控制协议.md#9-ipc-直播听音与对讲)。现已逐段读取 9.1～9.6，及该提交的 IPC直播接入.md、IPC固件开发指南.md、MQTT通讯文档.md、RNHLKVOHWCHQ.tsl.json。

可直接开发的原文快照在忽略目录 **downloads/cubee-ipc-audio-contract-9b5e2dde/**，保留上游目录：

- doc/接入/设备/WebRTC实时控制协议.md（第 9 节为 IPC 唯一音频主稿；第 3、4 节为共享信封/幂等约定）。
- doc/接入/设备/IPC直播接入.md、IPC固件开发指南.md、MQTT通讯文档.md。
- deploy/products/RNHLKVOHWCHQ.tsl.json。
- issue65.md / issue65.json、README.md、upstream-blobs.json、manifest.json。

5 份配套文件的本地 Git blob 哈希已逐项与 GitHub 返回值核对，均匹配；第 9 节 9 个 JSON 示例解析、正安全整数 seq 和最多 1024 UTF-8 字节检查通过，TSL 为 13 属性、4 服务、0 事件。此检查只验证快照/文档，不是板端功能验证。

服务端状态：LiveKitJwtAdapter 已为设备和 viewer 签发 CanPublishData(true)，保留房间绑定、120 秒入房期限、禁止创建房间、viewer 仅发布 microphone 等边界。issue 报告服务端 15 个测试通过；该数字是服务端结果，不是本仓库复测。C 端正在适配，App 与板端仍需实现，服务尚未部署。部署后必须结束旧观看并重新建会，设备与客户端领取新 Token；旧凭据不会自动获得 data 权限。

此前 downloads/cubee-ipc-audio-contract-issue65-20261117/ 中缺第 9 节的快照仅为历史读取，不能作为当前音频正文。旧完整包 downloads/cubee-ipc-firmware-kit-20261116-66ad9641/ 仍用于原视频基线，新音频实现以上述固定提交为准。

## 板端实施的协议要点

以下为完整主稿摘要，实际字段与校验顺序请直接对照原文：

- 继续按次观看和 startLive / startLiveSession / stopLive，容量 1。新观看音频不阻塞视频 startLive 完成；新建时 listenEnabled=false、talkEnabled=false。
- 使用 reliable、定向 data topic cubee.voice.control.v1、schemaVersion=1，正文上限 1024 UTF-8 字节；不能把 MQTT 的时间/ACK 或 AI 的 session.end、Turn/TTS、1.5 秒退出预算套到 IPC。
- viewer 请求只允许 audio.state.get、audio.mic.set、audio.talk.set；设备上报 audio.state。真实 viewer identity 为 viewer:{十进制 userId 字符串}:{本次 sessionId}；回包必须来自精确的 device:{deviceId}。不接受自报身份、任意 metadata 或轨道名称作为依据，不新增授权 API、租约或逐包平台查询。
- 请求、状态和带状态的 ACK 均有正安全整数 seq。每端在本会话内使用自身递增序号，设备 ACK/状态共用设备序号；原包重试与缓存 ACK 重发保持原序号/ID/时间。先查幂等，再处理新请求序号水位；缓存淘汰不得让旧序号复活，过旧新请求为 STALE_SEQ。同 ID 改内容 BAD_PAYLOAD。
- audio.state.get 的 COMPLETED 必须同时带 capabilities 与 state，不能触发采播。capabilities.listen/talk/aec 必须为真实布尔值；duplexMode 在双向能力齐备时为 FULL_DUPLEX/HALF_DUPLEX，缺方向为 null。未实现或启用 AEC 如实 aec=false。
- state 必填 microphoneEnabled、listenEnabled、micState、talkEnabled、talkState。micState 为 unsupported/disabled/idle/publishing/error；talkState 为 unsupported/idle/ready/playing/error。发话开启时带 talkTrackSid，关闭省略；error 时带 errorCode，恢复后省略。其他控制 ACK 必须带真实 state，失败时可安全关联也回状态。
- audio.state 只在变化时上报完整 payload.state，无 reqId/ackOf/expiresAt，无独立 ACK；无操作时不高频轮询。状态按设备 seq 防止倒退，ACK 的 ackOf 单独完成对应请求。
- audio.mic.set.enabled 必须为布尔值，只改变本次发布意图。实际采集器/发布路径就绪才 COMPLETED/publishing；ACCEPTED 保持当前事实。全局 microphoneEnabled=false 取消在途准备并停止全部设备采集/发布及录像音频；再全局开启不恢复旧听音。该全局开关不禁止 App 到设备扬声器的下行。
- 对讲采用开关式全双工，不暂停已启用的设备上行；开启发话也不自动打开原本关闭的听音。半双工设备返回 DUPLEX_UNSUPPORTED，仍应执行停止清理。
- App 先静音预发布 microphone，携 SDK trackSid 开启。设备绑定真实 viewer，验证 publication SID、kind=audio、source=microphone，只订阅该轨道。轨道尚未传播可在有界准备中等待，不能立即误判 TRACK_MISMATCH；实际错误归属/类型/来源明确拒绝。
- 播放路径就绪才 COMPLETED/ready，App 收到当前操作且匹配 SID 的最终成功 ACK 后才解除静音；首个有效 PCM 完整写入 AO 后 audio.state=playing。以上均不等于声学出声。
- 初始静音预发布不作为停止依据；同轨道已解除静音后再次 muted，以及 unpublished/unsubscribed、viewer 离开，均关闭门禁并清缓冲。RTP 暂停或 DTX 不视为结束。
- 更大 seq 的停止先关闭门禁并取消旧准备，清旧 PCM/可清的 SDK 缓冲、取消消费与订阅，完成后 COMPLETED/idle，不改变原听音。停止不要求 SID，不能因开启队列满而继续播放；旧任务、旧 SID、旧 ACK 不能恢复。当前同 SID 已就绪再次开启回当前状态，其他 SID 占用 BUSY；下一次开启重新发布新 SID。
- 请求 expiresAt=ts+5 秒；单次 SDK 发送最多 750 ms，未确认可原包重发一次；收到 ACCEPTED 后只等最终结果。发送/重试/最终等待共享自构包起 5 秒总预算，授权系统麦克风的等待不计入。设备准备最多 5 秒并可取消；预算不是实测时延，本地超时是未确认，不能伪造设备 TIMEOUT。
- 失败码包括 UNSUPPORTED_TYPE、BAD_PAYLOAD、STALE_SEQ、SESSION_MISMATCH、EXPIRED、MICROPHONE_DISABLED、DUPLEX_UNSUPPORTED、TRACK_MISMATCH、BUSY、MEDIA_ERROR、TIMEOUT、INTERNAL_ERROR。失败清对应 enabled 和受影响资源、保留 error/errorCode，视频默认继续。
- 双方标准 Opus、逻辑单声道、优先 20 ms，RTP 时钟 48000 Hz。接收处理标准合法分帧，不将 opus/48000/2 的 SDP 字样当成必须双声道。板端 PCM 为实际 16/48 kHz、16 bit signed mono，媒体适配层处理转换，不把厂商私有封装直接发 RTP。
- 停止发话先释放 App 本地采集，再发送较新停止；无法确认停止则走已有停止观看接口并断房。后台/离页/切流/停止观看释放本次采播/音轨/缓冲/等待器。设备在 viewer 离开、LiveKit 断开或重连、MQTT 断开、stopLive、全局关摄像时按协议回收；新观看新 sessionId，不自动恢复旧听音/发话。
- TSL 保持 13 属性、4 服务、0 事件，临时音频状态不持久化为属性。全双工同时有声与 AEC 回声效果分别验收，不静音或切换采播冒充全双工。

## 板端当前基础

工作区 Windows：\\wsl.localhost\Ubuntu\home\licn\cubee\cubee-IPC；WSL：/home/licn/cubee/cubee-IPC。

- SC4336P 真 H.264、C/Go Unix socket、LiveKit 手机观看已实板通过；现有媒体后端仅视频，play_opus 尚未实现。
- Linux/MMZ 已固定 64/64，普通 Linux MemTotal 58236 KiB；overcommit_memory=0。当前 MAIN/FIRMWARE 0.1.1，型号 CB-CAM-001、芯片 Hi3516CV610。OTA 不做；新增已完成音频能力按 SemVer 考虑 0.2.0，不加 dev。
- C 负责采集、PCM/Opus、播放和真实 AEC 参考；Go RTC 负责 LiveKit 传输与控制，MQTT 只协调设备/会话。所有通道、帧、抖动缓冲、队列、等待器、重试均有容量/时限和明确释放路径。
- 固定环境 source scripts/dev-env.sh；GCC 10.3.0 / musl 配套工具链和 Go 1.27.4。MPP 根 sdk/hi3516cv610-v1.2-20261030/Hi3516CV610_SDK_V1.0.2.0/smp/a7_linux/source，B051 头文件/驱动/库已对照。SDK 有 Opus 相关库，但来源、版本、许可、API 和标准帧输出仍需针对新实现核验。
- 厂家资料 D:/BaiduNetdiskDownload/iTOP-Hi3516CV610开发板；实际使用了快速手册、V1.1/V1.2 原理图、音频调优指南和 SDK sample_audio。新提供的 SC4336P 测试手册主要为图像例程。

## 挂测与部署约束

最后一次真实核验：bootId b9c46349-2822-4c07-846d-a62cd9e64b36，MAIN PID 1342（runsv 父 1148，start tick 54339），监控 PID 1378（start tick 65882），OOM=0。地址 192.168.0.102/24，电脑当时 192.168.0.111。以上为快照，新会话先只读核对，不直接假定当前在线。

- 主控 /tmp/cubee-go-check-66ad9641/bin/cubee-ipc；C 媒体同目录 bin/cubee-media；配置 live-main-0.1.1.json；清单 main-installed.json；持久幂等日志 control-state.json。
- 监督入口 /opt/cubee/sbin/cubee-service；当前日志 /run/cubee/logs/main/current；挂测 /run/cubee-soak-main-0.1.1-boot-20261117/samples.csv。
- 专用身份已配置，设备密钥在 /etc/cubee/device-secret（0600），不用聊天提供、不要输出文件或完整环境。不要与桌面 demo 共用设备身份。
- 串口 COM8 / 115200 / 8N1，无流控、DTR/RTS=false。已有 build/verification-20261116/serial-query.ps1，每次关闭端口；通过 PowerShell ScriptBlock 加载可避 UNC 脚本执行策略。Netcatty 过去只有只读屏幕，不把 MCP 可读当作可写 PTY。
- 开发保持当前主控挂测，先完成源码/测试/ARM 构建，候选产物与生产安装隔离。普通实现不自动授权切换主控、重启板卡、刷机、GPIO、分区或格式化；部署按届时用户授权处理，上次“一次重启”授权不外推。
- 厂家样例/诊断与视频共用 /run/cubee-media.lock，禁止同通道多管理者。

## 麦克风事实与最新开发假设

扬声器 8Ω 2W 已接，提示音确认能听到。三段 TRS 麦克风在用户电脑链路测试正常，截图设备 AULA-GS8、单声道 16 bit/48 kHz、测试电平 68%；该设备实际接法尚未确认。

此前板卡原厂 sample_audio 0 与自有录放音尚未验收到有效人声；差分/IN0/IN1 对照中 IN0 全段升高来自首秒瞬态，后续近底噪，不能写成已修复。用户要求暂停物理排查，随后明确“开发暂时按麦克风正常来做”，因此继续实现而不等待此问题定位；实机验收保持真实，不生成假硬件数据或假成功。

本轮新增但尚未提交：tools/board-audio-probe/{main.c,CMakeLists.txt,README.md}、docs/audio-hardware-20261117.md。工具仅在 /run/cubee-audio-20261117 临时使用，未更换生产 Go/C、未重启板卡或主控。

当前 probe-v5 101892 字节，SHA-256 7695f89037f6d90d489dcb6b6aebc5b43021f1f8b012ff5c394ce3018922f120。支持 record/play/tone 及离线 inspect，录音可选 diff/in0/in1；最多 15 秒。已移除早期 SYS init，仅 audio init/exit；早期测试曾使共享内核 MMZ 从 392 到 652 KiB，该 260 KiB 差额不是音频通道泄漏，也不能写成已回到 392 KiB。当前音频诊断均已退出，输入最后恢复 diff。

## 工作区保留

本轮读取 HEAD=7968c1086a928d8727ae0bd6594db99a962e655f，前两次提交为 029387d（自启动网络时间）和 24f6980（0.1.1 部署）。工作区另有大量用户/其他工作产生的中文注释改动，覆盖 AGENTS、Makefile、CMake、Go/C 和脚本；不重置、不批量格式化、不把这些默认纳入新功能提交。新会话重新检查 status/diff 后确定自身范围。

## 实施与完成标准

1. 直接读取固定提交 9b5e2dde 的完整第 9 节与配套快照，启动板端实现；在 docs/interfaces.md 标明实际实现和兼容边界。Core 权限代码已推送，线上部署与客户端适配是联合验收依赖，不阻塞本地实现、隔离验证和交叉构建。
2. 实现有界控制解析、真实来源/SID 校验、状态机、幂等/乱序/取消/5 秒总预算；协议测试不依赖真实麦克风。
3. C 层按配套公开 API 实现同时采集/播放和标准 Opus、有界上下行帧与播放缓冲，接入既有构建；Go 只传输，资源收口用 context 和明确所有权。没有 AEC 时明确报告，不以静音上行伪装全双工。
4. 保持原视频回归，完成适当主机验证和 ARMv7 构建；区分模拟音频、交叉编译、真实硬件和手机验收，CPU/RSS/MMZ 记文档，不新增 TSL 属性。
5. 跨端权限与部署条件具备后再做真实双向并发、快速开关、旧 SID/会话、停止/故障回收与资源测试；未满足条件明确记录，不伪报整项完成。

本会话已按用户后续要求开始实施；早期基线说明保留用于区分已安装程序与候选源码，最新结果见音频实施记录。没有创建新的 Codex 会话。

## 本会话实施更新

0.2.0 候选已加入 #65 控制状态机、独立音频 IPC、标准 Opus、LiveKit microphone 发布与指定 viewer/SID 的 AO 播放，以及全局 microphoneEnabled；当前 aec=false。实际构建、测试、挂测保留与后续联合验收见 [音频实施记录](audio-implementation-20261117.md)。随后获用户明确授权，已更新到 0.2.0，仅重启主控并继续挂测，板卡未重启；见实施记录中的实际部署与远程 Web 验证。

再次读取 #65：updatedAt=2026-11-17T04:39:43Z，Core/Web 已部署 v0.2.102，发布提交 d0f2f42be8013f5e2a90e131f322b72e4aedba25；App 仍待适配。完整协议与 issue 新快照位于 downloads/cubee-ipc-audio-contract-d0f2f42b/，已逐字复核 9.1～9.5 与 9b5e2dde 一致，9 个音频 JSON 示例可解析且均不超过 1024 UTF-8 字节。9.6 末段更新 C 端实现状态。旧“Core 尚未部署”是此前快照，不再代表当前 issue。联合测试须结束旧观看并领取新 Token。
