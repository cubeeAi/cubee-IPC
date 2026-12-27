# 接口约定

## Cubee MQTT

设备消息遵循[平台接入合同](server-handoff-20261116.md)与[产品物模型](../configs/products/RNHLKVOHWCHQ.tsl.json)。CPU、进程内存和 MMZ 统计仅用于本地诊断。设备侧录像删除及进度上报见[按逻辑录像删除](#按逻辑录像删除)。

设备连接 mqtt.cubee.chat:8883，验证 TLS 证书链与主机名；ClientId = Username = deviceId，密码为设备密钥。绑定授权码不作为 MQTT 密码，密钥不写日志。

| 方向 | Topic 后缀 | QoS |
| --- | --- | --- |
| 设备订阅 | cmd、resp | 1 |
| 设备发布 | 普通 telemetry | 0 |
| 设备发布 | 完整 versionInfo、cmd/ack、event、req | 1 |

完整 Topic 前缀为 cubee/{deviceId}/。当前 cmd.ts 及设备上行 ts 为 Unix 秒整数；历史字符串及 resp.ts 十进制字符串按秒兼容解析。reqId、sessionId 均按字符串保存，重试保持业务身份和载荷不变。

Keep Alive 为 40 秒；getConfig 返回普通全量基准周期，缺省 60 秒，设备按 80%～120% 独立随机调度，变化立即增量。重连、发送额度和缓存遵守固定版 MQTT 主稿。

ACCEPTED 表示接单，DONE 表示实际执行完成，与 MQTT PUBACK 不同。没有真实执行器的属性和服务明确失败，不保存或上报伪状态。

## IPC 观看与 LiveKit 凭据

新固件联调使用已包含并行入房实现的 Core。建会与短期凭据约定见 [AiBot #71 联调交接](https://github.com/cubeeAi/AiBot/issues/71#issuecomment-7190154267)。

1. 客户端发起建会，Core 分配独立 `sessionId`，随建会响应交付客户端观看凭据。Core 向设备下发 `startLive`，`payload` 含 `sessionId` 和可选 `supportedVideoCodecs`，发布凭据位于 MQTT 信封顶层 `mediaConnection`。
2. 设备核对本次会话、房间、设备身份和短期凭据。接纳并预留容量后，以原命令 `reqId` 回 `ACCEPTED`。准备中的观看占容量，超额回 `BUSY`。
3. 设备直接加入授权房间，发布所选编码的 camera 轨道并向 SDK 交付首个可恢复 IDR 后，对原 `startLive` 回 `DONE`。客户端收到真实视频帧后显示播放。
4. `stopLive` 只释放匹配的 `sessionId`。关闭摄像头许可时会结束当前观看。直播发布连接就绪后，若 15 秒内未见合法观看者，或最后一个观看者离房后 3 秒内无人重新进入，设备会关闭该房间连接并释放观看槽。回放和导出沿用各自的会话规则。

`supportedVideoCodecs` 接受最多两个小写编码名 `h264`、`h265`。包含 `h265` 时选 H.265，省略、空数组或仅声明 `h264` 时选 H.264。同一会话首次接单确定编码，同一 `reqId` 的重投沿用原回执。如果客户端声明 H.265 后协商或解码失败，结束原会话，再以 `["h264"]` 和新的会话身份重建一次。设备协议按 [Issue #3](https://github.com/cubeeAi/cubee-IPC/issues/3) 更新，上游应同步使用新的建会载荷。

新固件允许 `startLive.mediaConnection.direct`（`{"version":1,"stun":""}`）、本次 `viewerIdentity` 和 `activeUntil`。支持空地址或单个自有 `stun:IPv4:端口`。原房间首帧后通过定向可靠主题 `cubee.ipc.direct.v1` 协商，终端实际呈现后才停交原轨视频，失联或进度过期从新 IDR 恢复。保留语音、控制、授权与停止合同。详见[直连 v1](live-p2p.md#v1-实现与验收)。

每次观看有独立房间 ipc/{deviceId}/{sessionId} 和设备媒体连接。设备与客户端进入该次观看的同一房间；设备 identity 为 device:{deviceId}，观看者为 viewer:{userId}:{sessionId}。可以共享采集和编码资源，但各观看的停止、失败和回收边界独立。

凭据含 sessionId、room、livekitUrl、token、identity、expiresAt，新入房有效期 120 秒，expiresAt 为 UTC ISO 8601。已连接会话不能只依赖 Token 到期回收。凭据不进入 ACK、遥测、持久状态或普通日志，设备不保存 LiveKit API Secret。

视频、SDP 和 ICE 通过 LiveKit 传输。MQTT 只负责建会、权限和业务回执。

## 直播画质控制

四档直播使用相同的会话授权和[画质控制协议](https://github.com/cubeeAi/cubee-IPC/issues/2)。下表对应 SC4336P 的 1440p 录像配置。[回放](playback.md#回放画质)按 TF 卡上的原始编码和分辨率发布。

| quality | 档位 | 分辨率 | 目标帧率 | CBR 起测值 |
| --- | --- | --- | --- | --- |
| economy | 省流 | 640×360 | 30 fps | 700 kbps |
| standard | 标准 | 1280×720 | 30 fps | 2000 kbps |
| hd | 高清 | 1920×1080 | 30 fps | 3500 kbps |
| uhd | 超高清 | 2560×1440 | 30 fps | 4000 kbps |

**起播选档**

启用录像及通道检测，终端声明支持 H.265，且录像主路实际为 2560×1440 H.265 时，设备默认选择 `uhd` 并复用主码流。其他情况默认选择 `standard`。客户端按实际轨道尺寸显示画质。

**手动切档**

在 1440p 录像配置下，360p 和 720p 使用缩放副路，AI 检测继续运行。1080p 会临时释放检测资源。手动选择 1440p 且直播编码与主路不同时也需要独立编码器，同样暂停检测。暂停期间保留原设置，无法触发依赖检测的新事件。切回可复用的主路、360p 或 720p，或结束直播后，设备按原策略和内存条件恢复检测。

旧 720p 板级配置仅支持标准档，沿用所配置的 15 或 30 fps。编码一致时直播复用录像主路，编码不一致时使用同尺寸副路。

客户端沿用 WebRTC 实时控制协议的 `cubee.voice.control.v1`、可靠定向发送、1024 字节上限、viewer 身份和 v1 信封。客户端固定展示表中的四档，起播绑定设备的首条 camera 轨。选择档位时发送 `live.quality.set`，在 `payload.quality` 传档位名称。用实际会话和设备 ID 替换示例值，时间为当前 Unix 秒，`expiresAt = ts + 5`，同一次重试沿用原包。

~~~json
{"schemaVersion":1,"topic":"cubee.voice.control.v1","type":"live.quality.set","reqId":"quality-02","sessionId":"ls_example","deviceId":"ipc-example","source":"viewer","target":"device","seq":2,"ts":1794873600,"expiresAt":1794873605,"payload":{"quality":"hd"}}
~~~

设备以 `type=ack`、`ackOf` 关联请求，`payload.ok` 和 `payload.code` 给出业务结果。切档的 `COMPLETED` 表示同房间新轨道已交付首个 IDR，旧轨已撤销。客户端用设备身份和 ACK 中的 `payload.state.videoTrackSid` 匹配新轨道，用 `generation` 忽略迟到的旧状态。回执状态还包含实际生效的 `quality`、`width`、`height`、帧率 `fps` 和编码 `videoCodec`。

非法参数、重复 ID 冲突、过期与旧序号分别按既有协议失败。板型未提供目标档报 `UNSUPPORTED_QUALITY`。新源准备失败时，设备尝试恢复原档，成功恢复会回 `MEDIA_ERROR` 并附上仍生效的原轨状态。无法确认发布或恢复结果时，设备在 DataChannel 仍可用的情况下先尝试返回 `MEDIA_ERROR`，随后结束观看会话。该回执省略轨道状态。

## CIPC 本地帧协议 v1

Unix stream socket，不依赖一次 read 对应一帧。32 字节头部之后紧跟 payload；所有多字节字段为 little-endian。

| 字节偏移 | 大小 | 字段 |
| --- | --- | --- |
| 0 | 4 | ASCII CIPC |
| 4 | 1 | version=1 |
| 5 | 1 | kind |
| 6 | 2 | flags，bit0 表示关键帧 |
| 8 | 8 | timestamp_us：生产端单调时钟 |
| 16 | 4 | duration_us |
| 20 | 4 | payload_bytes，最多 2 MiB |
| 24 | 2 | width，非视频为 0 |
| 26 | 2 | height，非视频为 0 |
| 28 | 4 | reserved=0 |

视频端点使用 `kind=1`（H.264 上行）、`kind=5`（H.265 上行）和 `kind=4`（空载荷 IDR 请求）。独立 `.audio` 端点的 `kind=5` 表示音频控制，`2/3` 保留。未知版本、端点不支持的类型、非零保留字段和超长载荷会被拒绝。

H.264 和 H.265 payload 均为完整 Annex B access unit。关键帧携带 IDR 及 SPS/PPS，H.265 另携带 VPS。音频采用标准编码帧，`duration_us` 反映实际帧时长。`timestamp_us` 使用单调采集时钟，RTP 由发布层换算。

媒体服务在归还 SDK 缓冲区前发送或复制借用的数据。主控只在约定的生命周期内使用帧载荷，跨线程交付时由队列管理其所有权。进程间按字段显式序列化。

主控负责启动与回收 `cubee-media`，通过私有 Unix socket 收取完整帧并请求 IDR。视频读取器的单帧上限为 512 KiB。音频走[独立端点](#音频控制与本地扩展)。

## 设备控制与命令去重

`cameraEnabled` 控制实时采集许可。关闭摄像头会停止直播、采集及新录像，历史回放按会话授权独立运行。`microphoneEnabled` 控制麦克风采集许可。属性与命令由[主控分发](../controller/app/dispatch.c)，回执由[控制日志](../controller/control/)管理。

control_state_file 为私有原子日志，保留最多 128 条命令结果、64 个待发 ACK、512 个结束 sessionId，文件上限 256 KiB。源码已改为回收已完成且回执确认的记录；执行中、存在待发 ACK、观看尚未结束的成功 startLive 都受保护。为已接单动作预留最终 ACK 的条数和字节空间；无法安全接纳新命令时回 BUSY，不退出主控、不覆盖未确认结果。实际存储写入/同步失败仍停止控制，避免未持久化动作继续执行。

日志 schemaVersion=2 新增原命令 issuedAt、持久 retiredThrough 时间边界和最多 128 个旧格式 legacyRetired 请求 ID。先查已有 reqId，命中即按原字节重放最新结果，载荷冲突回 BAD_PAYLOAD。回收时只选择命令时间早于新命令的安全记录，推进平台命令时间边界；不使用板端当前时间猜测 TTL。未知请求的 ts 小于等于该边界、缺少正数时间或命中旧格式退休 ID 时回 BUSY，不能重新执行。仍在缓存内的命令即使比边界早也可重放。满 128 条且全部来自同一秒时，新身份可能被拒绝，后续时间的新命令可继续接纳。

这是板端有界去重的保守策略；上游合同未规定无限历史结果查询或明确重试保留期。已回收的旧请求不能再恢复原 ACK，只安全拒绝；未见过但延迟到达且落在边界以前的请求同样拒绝。合法重投须保持原 reqId、ts 和 payload，新动作使用新身份。v1 日志没有原 cmd.ts，迁移时保留其原始 ID，不能用 ACK 时间代替。升级后写入 v2，旧程序不能直接读取 v2，回退前须单独处理兼容与状态保留，不可删除日志绕过去重。

重启后按接单顺序恢复待发回执，旧观看会话不复活。设备不在日志或状态文件中保存 Token。

新板级配置使用 `boards/hi3516cv610-sc4336p/media-1440p.conf` 作为 `media.board_config` 的来源。主路为 SC4336P 原生 2560×1440、30 fps H.265 Main，CBR 起测值 4000 kbps。板端仍识别同规格的显式 H.264 配置，便于对比测试。C 主控经 `<socket_path>.live` 建立副路，首字节低七位 1～4 对应四档，最高位为 1 选择 H.265，后续字节 0 请求 IDR。关闭连接释放副路，TF 主路持续生产。升级时一并核对主控、媒体服务和板级配置。

## 应用版本及启动信息

设备将 `cubee-ipc` 与 `cubee-media` 作为同一个 `MAIN / FIRMWARE` 模块上报。型号为 `CB-CAM-001`，芯片型号为 `Hi3516CV610`。固件版本来自 [VERSION](../VERSION)，只使用三段数字。首刷安装清单配套的 `component-checksums.json` 分别记录两个程序的摘要。首刷时没有独立应用包，省略模块级 `sha256`。OTA 安装后上报签名清单对应的整个应用包摘要。

使用 `make prepare-inventory` 为交叉编译的两个产物生成安装清单，步骤见[开发说明](development.md)。

每个 MAIN 进程首次启动时从 Linux `/proc/sys/kernel/random/uuid` 读取一次 `versionInfo.boot.bootId`。升级、恢复和服务重启都会生成新值。同一进程内的重报与 MQTT 重连使用原值。平台对快照内容去重，仅更新 `reportedAt` 无法证明相同版本已经重新启动。

`--probe-boot` 仍读取 Linux `/proc/sys/kernel/random/boot_id`，用于辨别整机重启。只有 watchdog 的 `bootstatus` 明确包含 `WDIOF_CARDRESET` 才报告 `WATCHDOG_RESET`，其余情况报告 `UNKNOWN`。应用重载不推断整机复位原因。

## MAIN 应用升级

当前实现面向 `CB-CAM-001` 的单个 `MAIN / FIRMWARE`，只支持已配置的应用卷和 `firmware` 安装处理器。首刷的 `cubee-ipc` 保持监督进程 PID。在应用目录交替使用 `.ota0` 和 `.ota1`，底包原文件和开机校验清单保持不变。OTA 只重载 MAIN 应用，不改 boot、内核、根文件系统、分区表、设备身份或用户设置。

1. 设备在 `cmd` 接收 `ota.switch`。核对产品、硬件、来源、版本方向、签名清单和策略。只接受允许回滚和安装后重载的单模块任务。观看、导出、属性变更和格式化期间拒绝新升级。接单记录原子落盘后在 `cmd/ack` 发送 `ACCEPTED`，不持久化下载授权。
2. 使用预置的 P-256 发布公钥验证平台原始清单上的 SHA256withECDSA 签名。仅从设备允许的 HTTPS 桶获取数据，验证文件长度、版本、ELF 头和整个包的 SHA-256。所有目标文件名固定，包里没有命令或路径字段。
3. `event` 上的 `otaProgress` 使用 QoS 1。按 DOWNLOADING、VERIFYING、INSTALLING、REBOOTING 顺序推进。等待 PUBACK 时重连沿用原有报告身份和时间。接单后下载中断且进程丢失，需要平台重新发起尝试。
4. 切换前先写入一次性试启动状态。主控完成初始化并收到配置响应后才提交活动槽。相机已授权时要求媒体自检通过。试启动异常退出或看护超时则由监督器恢复原槽，恢复程序上线后报告 ROLLBACKING 和 ROLLED_BACK。激活前错误报告 FAILED。恢复程序自身无法运行时需通过本地监督日志排查，离线设备无法上报终态。
5. SUCCESS 或 ROLLED_BACK 之后发送完整的 `versionInfo`，设备任务最终结果由平台对账。平台授权的 DOWNGRADE 与试启动失败自动恢复是两种独立操作。

`.ota-state` 使用版本一小端定宽布局，监督器随首刷保留。改动记录布局前必须处理与已安装监督器的兼容性。镜像准备及密钥说明见[开发说明](development.md#制作-main-应用包)。

## 音频控制与本地扩展

音频正式合同为 [WebRTC 实时控制协议第 9 节](https://github.com/cubeeAi/AiBot/blob/d0f2f42be8013f5e2a90e131f322b72e4aedba25/doc/接入/设备/WebRTC实时控制协议.md#9-ipc-直播听音与对讲)，定稿 9b5e2dde；已复核 d0f2f42b 的 9.1～9.5 未变化。topic 为 cubee.voice.control.v1，可靠定向传输、完整 JSON 最多 1024 UTF-8 字节。仅接受当前 viewer:{十进制 userId}:{sessionId} 的 audio.state.get、audio.mic.set、audio.talk.set，回复来自 device:{deviceId}；不接受 AI 退出、持久属性写入或新发话授权类型。

新观看 listenEnabled/talkEnabled 均为 false。state.get 只发现完整实现能力，不打开 AI/AO。实际 C 音频执行器支持双向时上报 FULL_DUPLEX。aec 独立取自媒体能力位，旧媒体未声明时为 false。mic 开启只有在真实 AI/Opus 与 LiveKit microphone 轨道首个样本成功后完成；talk 开启核对精确 publication SID、实际 viewer、音频类型和 microphone source，兼容 LiveKit 发布声明中的 `audio/red`，接收 SDP 仍只协商 Opus，在 AO 与该轨道订阅准备好后回 ready，首个有效 PCM 成功写入 AO 后才发 playing。该状态不代表声学出声或 AEC 通过。

先接纳回 ACCEPTED，再按真实结果回 COMPLETED 或明确失败；两种 ACK 都带实际状态。请求 seq 为正安全整数，设备 ACK/状态共用递增序号；原包重复回原字节。每会话最多 32 条回执、8 个已验证来源、每方向一个可替换待执行目标和 8 个同目标等待者。完成回执至少保留 60 秒，淘汰后仍保留来源水位。最多记住 64 个已使用 SID；达到上限时新开启回 BUSY，停止及状态查询继续处理，新观看重建集合。停止使旧代际先失效，缓存满也执行清理，不能因 BUSY 继续播放；下一次开启必须新 SID。

每个准备动作总窗口至多 5 秒，执行器预留 1.5 秒用于失败清理。客户端仍有自己的总期限，超时只能视作未确认。SDK 的发布响应等待为 10 秒；对不可取消接口只容许一个在途调用，超时后立即禁用本地音轨，迟到结果只撤销发布；原调用退出前新听音准备回 BUSY。信令经公开 WebSocket Dialer 包装为每次写至多 750 ms，证书链和主机名校验保持启用。不修改模块缓存或 SDK 源码。

本地音频使用同一 C 媒体进程、同一私有目录内的 `<videoSocket>.audio`，容量一个连接，socket 0600。沿用 CIPC v1 的 32 字节头，该端点的消息类型如下。必须同一次 MAIN 更新两个程序，不把新类型发给旧媒体端点。

| kind | 载荷与边界 |
| --- | --- |
| 5 控制 | 12 字节：requestId u32、generation u32、op u8（0 查询、1 mic、2 talk）、enabled u8、reserved u16=0；小端；头部时间、维度、flags 全零 |
| 6 状态 | 16 字节：requestId u32、generation u32、op、enabled、capabilityBits、event、code i32；能力位 listen=1/talk=2/full=4/record=8/aec=16；event=0 回复/1 首写/2 错误；事件 requestId=0 |
| 7 上行 | generation u32 + 一个完整标准 Opus 包；实际 AI 16 kHz、单声道、signed16、320 点/20 ms；头部为 SDK 采集微秒和 20000 us 时长 |
| 8 下行 | generation u32 + 一个完整标准 Opus 包；允许 2.5～120 ms，标准解码器输出 16 kHz 单声道；AO 以本机单调时钟和 320 点分帧 |

发布和订阅连接各自通过 LiveKit Trickle 发送候选。订阅端先发送 Answer，观看线程不等待 ICE 收集结束，期间继续发送听音帧。直播编码使用 Opus 语音模式和带内 FEC，24 kbps 总码率下按 8% 预期丢包分配冗余。回放转码沿用原配置。

Hi3516 采集开启时由 TalkVQE 将 AI 0/0 与共享时钟的 AO 0/0 绑定，每块 320 点。首次注册 AEC 失败时不声明音频能力，绑定或启动失败会拒绝本次采音。对讲停止时清空并静音 AO，监听和录音仍持有 AI 时保留绑定，最后一个采音引用释放时先解绑再停 AI。

代际标签只存在于本地 IPC，送 RTP 前剥除；Opus RTP 时钟固定 48000 Hz，SDP opus/48000/2 不表示强制双声道。上下行编码包各最多 65536 字节，另加 4 字节标签。上行三包（60 ms），以首包硬件时间为锚点对齐 20 ms 的 Opus 帧时基，保留整帧空洞；下行 Opus 经八包 RTP 序号窗口重排，完整的顺序包立即交付；缺包时从最早到达的后续包开始计时，60 ms 后由会话轮询跳过空洞，序号超出窗口时跳到新包。停止订阅时清空窗口。AI、AO 各五个 20 ms 驱动帧，AO 输出音量 -3 dB；单次写等待 40 ms，120 ms 包最多六次写。上述是容量/预算，实际端到端延迟未测量。

`writeProperty(microphoneEnabled)` 设置全局采音许可。关闭后不再发布现场声音，已授权的手机到扬声器方向独立处理。重新开启采音许可不会自动恢复上一次听音会话。录像是否包含音轨还取决于 `audioEnabled`。

观看结束、viewer 离开、指定轨道卸载或解除静音后再次静音，会收口相应资源；RTP 停顿/DTX 不判断离线。MQTT/LiveKit 故障、重连或 cameraEnabled=false 沿原观看取消路径回收。新观看新 sessionId，不恢复旧听音/发话。音频错误保留真实 error/errorCode，默认保留视频。扬声器故障仅结束本次发话，设备听音和录像采音可继续。

## 本地录像接口

[采集管理器](../controller/media/process.c)为观看与录像分别维护一份引用。两者共享采集源，退出时仅释放本角色的引用。最后一个消费者退出后才停止媒体进程。

主路视频分别交给观看和录像[队列](../controller/media/queue.c)，观看最多 24 帧，录像最多 120 帧，每个队列的总载荷上限为 2 MiB。直播[副路](../controller/media/source.c)有三个循环槽，满时保留消费者正在使用的帧，丢弃后续增量帧直到收到新的 IDR。副路读取单个完整 AU 的期限为两秒。

[cubee-storage-probe](../tools/board-storage-probe/) 只读核对显式块设备、挂载点、录像目录、身份和容量。录像器在实际写入时还要核验介质状态。

## 录像模式与设备属性

全时与事件录像互斥，共用 fMP4、时间索引及读取接口。两种模式均按录像的实际开始时间回收最早完成的片段。事件模式按触发时间合并预录和延录窗口。

- 普通属性与完整版本分开发送。连接后普通首包随机等待 0～60 秒，全量间隔采用 getConfig 基准的 80%～120%；实际变化立即按顶层增量发送，不重置全量定时器。versionInfo 在启动/重连时独立用 QoS 1 完整上报，不随每个普通周期重复。
- 设备停录后可将已提交的录像库交给删除任务，同一 TF 卡挂载上的批次复用历史索引。执行前核对实际卷和挂载代际；删除使用原有持久提交与结果上报。
- 已完成录像的汇总目录以有界快照保存在 TF。启动复核卷号、目录及文件元数据，对新增、已改变和未完成的事务沿用正式索引恢复。快照缺失或校验失败时重建。
- 普通快照包含 cameraEnabled、microphoneEnabled、完整 recordingSettings、真实 storageInfo，以及能够确认的 timeZone/timeFormat。每项 storageInfo.volumeId 取当前挂载介质已核实的 8 位十六进制 FAT 卷序列，缺卡或未知时省略。全量与差量快照使用已提交的 notificationMode。未实现的 PIR、功耗和夜视不填模拟值。
- 设备启动时在首次挂载已登记 FAT32 TF 卡之前检查文件系统。除修复非正常卸载标记、空闲计数和孤立的未引用尾簇外，还会把已登记文件最后一簇缺失的 FAT 终止项恢复为链尾，保留原目录项和文件长度；其他簇链与长度不符仍拒绝。先将修改前后的扇区保存到卡外，完成修复及复查后再挂载。修复期间设备控制继续运行。
- 自检导致介质不可用时，设备在 storageInfo 的 sd0 项上报 state=error，并附可选 reason。fat_file_truncation_required 表示已登记目录项的文件簇链与长度不符，fat_cluster_cross_link 表示文件或目录共享簇或存在环，fat_directory_repair_required 表示目录结构或名称项损坏，fat_orphan_data_recovery_required 表示存在可能需要人工恢复的未引用簇链，fat_copies_differ 表示 FAT 副本冲突，fat_io_error 表示介质读写异常。上述情况保留卡上文件及目录供诊断。
- `networkInfo` 是实际平台通信有线口的只读快照，与其他普通属性同包。首次连接及重连沿用错峰全量，链路、IPv4 地址、默认路由或 DNS 变化会触发完整对象增量，连续通知读取到相同值时不重发。采集通过 Linux 网络通知和解析器目录文件事件驱动，沿用既有全量周期校准。启动脚本传入 `CUBEE_IFACE` 和 `CUBEE_RESOLV`，旧启动入口可由实际 MQTT 连接源地址定位物理有线口，默认读取 `/etc/resolv.conf`。
- `connectionType` 固定为 `ethernet`。`linkUp` 来自物理载波，可确认断线时传 `false`。`mac` 为大写冒号分隔。`ipAddress` 和点分 `subnetMask` 来自同一条当前 IPv4 记录，`gateway` 为该口实际默认网关。`dnsServers` 按系统配置顺序取最多三个 IPv4 或 IPv6；明确无配置传 `[]`，无法读取则省略。每次重新构建对象，失效的地址和掩码随下次快照移除。
- timeZone 为可读写 IANA 名称，未配置时默认 Asia/Shanghai；启动在实际应用并保存后上报，已有明确地区选择保持。固件携带固定时区数据，真实替换系统 TZif 并持久化属性后回 DONE；OSD 使用该规则，录像 UTC 时间与历史画面不变。timeFormat 的 12h 必须显示 AM/PM，SDK 实际更新成功才能完成；媒体未运行时不会为了设置显示而绕过许可启动摄像头。
- nightVisionMode 仅保留 infrared/off，移除 color。用户已确认当前模组没有安装红外外设，仅预留 GPIO 扩展口；本期不实现夜视，两个模式均返回 UNSUPPORTED，不生成夜视遥测。后续外设、板级映射与切换验收单独处理。
- `recordingSettings` 整体替换，支持 `continuous` 全时录像与 `events` 事件录像。全时模式保留事件参数，事件模式按检测结果触发。首次未获录像许可时保持关闭。
- 媒体服务的同一音频输入将真实 PCM 供给 Opus 与 AAC-LC。录像 AAC 为 16kHz 单声道、1024 点、标准 ADTS。主控去除 ADTS 头后封装 fMP4，不重编码。microphoneEnabled 约束全部采音，audioEnabled 只控制录像音轨。观看退出保留录像采音引用。直播 Opus 和录像 AAC 使用同一路消回声后的 PCM。

### 本地协议扩展与持久格式

CIPC 音频端点新增 kind=9（四字节代际 + 标准 ADTS）、op=3（录像采音），能力 bit3 表示 AAC 录像接口。旧 bit0/1/2 和 Opus 格式保留，主控对没有 bit3 的媒体服务明确拒绝录音轨。主控与媒体服务需要配套使用。

设备控制使用同目录 `.control` Unix stream，权限 0600。请求为 `CCP1`、一字节操作、三字节零保留、四字节小端长度和载荷。操作 1～6 的载荷仍限 32 字节，操作 7 的区域载荷上限为 512 字节。响应为四字节有符号错误码、四字节长度和最多 512 KiB 数据。操作 1 更新/清除时间 OSD，操作 2 抓取 320×180 JPEG，操作 3 的红外硬件当前未实现。JPEG 前八字节是原始采集 PTS，仅作本地校验，不上传此前缀。0.3.5 操作 4 读取分析观察，5 释放分析资源，均要求空输入。观察头为一字节版本 1、一字节框数、两个零字节、八字节小端采集 PTS。每个框九字节，依次为类别（1 人、2 车辆、3 宠物）及四个 uint16 小端原图万分比坐标；最多 32 框。空场仍带 PTS。

索引 schema 2 引入独立 `recordingId`、实际 AAC 标记和冻结事件。带检测信息的 schema 3 还保存段内微秒标记。历史冻结报告按原字节重发。

### 实时侦测告警

小瞳通过 `writeProperty` 设置 `notificationMode`，支持 `off`、`textOnly` 和 `rich`。首次安装或旧属性文件缺少字段时默认 `off`。非法类型或枚举返回 `BAD_PAYLOAD`，保留已确认值。通知策略在属性文件提交成功后生效，不重启录像器。见 [#6](https://github.com/cubeeAi/cubee-IPC/issues/6)。

- `off` 停止产生新告警，重新开启后不补发关闭期间的命中。`textOnly` 只发事件，不为通知额外抓拍或上传。`rich` 先抓拍并上传，再按最终结果发送一条图文或文字告警。三种模式均保留原有侦测、录像、索引和录像封面策略。
- 全时和事件录像中，已启用的人形、移动、宠物或车辆首次确认命中时记录时间和身份，按通知模式通过原 MQTT 事件通道上报 `detectionTriggered`（`eventType=alert`）。同一过程持续命中或跨段只触发一次。传输重试保留原 `messageId`、时间和载荷，图片就绪不再触发告警。
- `params` 必填 `detectionId`、`channel`（当前为 0）、`target`（`person`、`motion`、`pet`、`vehicle`）及 `occurredAt`（首次确认命中的采集时间，UTC ISO 8601，毫秒精度）。已知时携带 `recordingId`，否则省略。后续 `recordingIndexed.params.detections[]` 用同一 `detectionId` 关联各段录像。
- 可选 `imageExpected` 仅在通知图上传成功并已上报成功结果后为 true，false 或缺省按文字处理。0.3.66 的 true 仅代表已安排抓拍。通知图片使用 `mediaType=notificationImage`，申请及结果只携带 `detectionId` 作为业务标识，独立于录像封面。详见[图文通知图片关联](notification-image-model.md)。

**设备执行边界**

- 检测依赖录像器取得采集租约。关闭录像、无卡或分析暂停时不会为通知另启分析通道。同一类别共用存在区间，人形超过 3 秒、其余类别超过 750 毫秒无命中后再次确认才分配新 ID。行为规则的瞬时标记不额外发告警。
- 首次确认按采集 PTS 暂存，下一张追上该时刻的视频帧提供 UTC 映射。最多等待 16 条，超过时淘汰最早的待换算项。录像号未分配或不能确认跨段归属时省略。复用既有 MQTT 连接，控制回执优先，其后投递实时告警，再处理历史索引。
- 进程内最多排队 32 条告警（含在途及等待图片的预留位置），满时拒收新告警并汇总计数。告警和图片结果共用一个独立的 QoS 1 在途位置，PUBACK 后释放。断线重投保留原文，重启不恢复内存队列。录像索引仍走 TF 发件箱。
- `rich` 使用现有 `thumbnail_upload.allowed_hosts` 白名单。离线、无白名单或四个图片槽均被占用时降级为文字。单独的抓拍线程串行请求 CCP1 操作 2，时间偏差超过 1 秒或 JPEG 无效则报告失败。每槽至多持有一个 512 KiB 采集缓冲，原图不落盘，结果确认前不复用槽位。
- 上传沿用 `getMediaUploadUrl` 和 HTTPS PUT，按 `detectionId` 申请，文件名为 `notification.jpg`。每张图片最多三轮，申请超时重用请求，授权过期换新 `reqId`。关闭相机、退出图文模式或变更遮挡会使旧任务失效，断线放弃未完成的图片。每个已安排的图片任务先上报一条 `mediaUploadCompleted`，收到该结果的 MQTT PUBACK 后才将同一 `detectionId` 的 `detectionTriggered` 放入发送队列。HTTP PUT 返回 2xx 且成功结果已编码才发送图文。抓拍、授权、上传最终失败或断线中断时，结果带失败原因，告警降级为文字。若结果编码失败，保留文字告警并计入丢失结果数。没有安排图片任务时直接发文字。PUBACK 只表示传输确认，平台仍需核验对象。

### 录像与缩略图上行

每个完成全时段上报 recordingIndexed，来源为 local/sd0。新录像的本地来源可附 volumeId，取写入时保存在索引中的 FAT 卷序列。全时段及跨物理段的事件录像均沿用同一已核实原卷，换卡后补发仍使用原报文。历史缺字段或归属不明时省略。detections 携带已确认的 person、vehicle、pet、motion 在场区间，以及已配置规则命中的 behavior 和 ruleId。没有命中时为 []。目标或行为的 startAt 减段 startAt 即段内出现秒数。完整检测时间轴随录像段或事件窗口结束上报，每包至多 32 条检测、32 个覆盖区间和 16 KiB JSON；检测续包允许 media 为空。分包身份、原时间和字节冻结。独立 TF `.event` 发件箱在视频淘汰后仍保留未确认业务事实，上限 16384 条/64 MiB；满时拒绝新关键提交，保留旧项，不无限缓存或覆盖未确认事实。PUBACK 后才推进持久进度。

缩略图只在段内真实抓取，上传前核对 PTS 属于该完成段的实际覆盖。事件录像按逻辑录像 ID 采集一张，首次失败可在后续物理段补抓。图片若跨切段返回，等待同一事件的物理分片提交，再按实际 PTS 归属。申请使用 req/resp 的 getMediaUploadUrl；[请求 Schema](../configs/products/getMediaUploadUrl.request.schema.json)要求录像封面携带 `recordingId`、`mediaType=thumbnail`、`fileName`、`contentType` 和 `size`，禁止携带 `detectionId`。图片按 HTTPS PUT 原始字节直传，成功后冻结 mediaUploadCompleted；失败省略 mediaRef/ranges。预留 mediaRef 不当作已生效 thumbnailRef，签名 URL 不写入属性、索引、缓存或日志。

`thumbnail_upload.allowed_hosts` 必须显式配置，缺省关闭；只接受最多四个精确 COS 桶域名。用户本轮确认的域名已放入 device.example.json。其他返回域名、HTTP、非标准端口和重定向拒绝。失败最多三次有界尝试，过期重申用新 reqId，不给原请求续期。

### 隐私遮挡与侦测区域

MAIN 0.3.57 支持两个独立的可读写属性，沿用 MQTT JSON 的 `writeProperty`、`reqId` 幂等与实际值上报。首次升级时两项均为 `[]`。发送空数组清除对应属性的所有区域。

两项属性各自按完整数组替换。每项包含 `channel`、`enabled` 和 `regions`，同一通道只出现一次。本机使用通道 0。启用时必须提供 1～4 个区域，关闭时可保留选区或传空的 `regions`。

- `privacyZones` 使用不透明黑色矩形，左上角为 `(x1,y1)`，右下角为 `(x2,y2)`，必须满足 `x1 < x2` 和 `y1 < y2`。VPSS 组级遮挡覆盖主副码流、新录像、封面和侦测输入。已保存的历史录像和封面保持原样。
- `detectionZones` 的每个区域包含 `points`，按顺序提供 3～8 个 `{x,y}` 顶点，首尾自动闭合，不允许自交或零面积。启用时取多边形并集，关闭时取全画面，两种情况都扣除隐私区。侦测总开关及类别仍由 `detectionSettings` 控制。

坐标以通道最大分辨率的完整有效画面为基准，本机为 2560×1440。左上角为原点，向右、向下分别为 X、Y 正方向。两个轴独立归一化为 0～10000 的整数，10000 表示右边界或下边界。像素边界 `(u,v)` 对应 `(u × 10000 / 2560, v × 10000 / 1440)`，例如画面中心为 `(5000,5000)`，在 640×360 的侦测输入中对应 `(320,180)`。换算隐私矩形时左、上向下取整，右、下向上取整，硬件对齐也向外扩展。预览黑边和模型补边不计入有效画面，编辑端需先还原缩放、裁剪、镜像和翻转。

本板给隐私矩形的每条边再向外留 32 个源像素，向外对齐偶数并裁至有效画面。此余量用于隔离缩放和编码边缘，见[实测](vpss-cover-20261221.md)。水印独立叠加，设备回读保留原坐标。移动侦测用 80×45 亮度网格的中心判断有效范围。人和车取目标框底边中心，宠物取框中心。边界算区内，隐私优先。首次出现于区内的目标沿用原有跨帧确认条件。区外目标可维持轨迹关联，不能触发或续录，也不生成标记。

变更通过校验并送达 `ACCEPTED` 后才执行。有效遮挡变化时暂停实时发布，关闭当前监听和对讲，释放旧采集并清空预录、待处理命中与侦测基线。媒体进程在绑编码器前逐项安装并回读遮挡。相机启用时需通过 IDR 验证，属性落盘后才完成命令并允许恢复直播，监听和对讲需重新开启。直播协商失败时终止该会话。相机已关闭时仅保存配置，下次开启时先验证再供帧。仅改侦测区域不会撤下直播轨道，录像及分析会按新选区重新启动。硬件失败时恢复旧策略并返回错误，无法确认恢复时停止服务。

本地 `.properties` 版本 2 同时保存两个属性与 `privacyEpoch`。从版本 1 迁移时默认代际为零，实际遮挡变化才递增。待发封面在上传前与当前代际核对，不匹配时终止旧图重试，报告 `PRIVACY_POLICY_CHANGED`。旧图仍可在本地读取。回退旧版主控需配套恢复升级前的属性文件。

#### CCP1 操作 7

主控与媒体服务须配套更新。区域载荷按下表顺序逐字节编码，响应成功时无正文。未知版本、非零保留位、截断、多余字节和几何错误均拒绝。平台端不传二进制载荷。

| 字段 | 编码 |
| --- | --- |
| 版本、通道 | 各 1 字节，固定为 1、0 |
| 隐私列表、侦测列表 | 依次各 1 字节标志和 1 字节区域数，随后紧跟该列表的区域。标志 bit 0 表示通道存在，bit 1 表示启用 |
| 每个区域 | 1 字节顶点数，矩形固定为 2，多边形为 3～8。每个顶点依次为小端 uint16 的 x 和 y |

配置任一列表时，主控通过私有 Unix `SOCK_SEQPACKET` 在启动前放入完整 CCP1 请求，媒体服务带 `--zones` 从标准输入读取。解析失败直接退出。两个列表均未配置时沿用原启动参数。运行中的 `.control` 仅接受有效遮挡不变的区域快照，直接修改遮挡返回 `-EBUSY`。

### 通道侦测属性

`writeProperty(detectionSettings)` 使用现有命令 Topic、reqId 和业务回执。零号为本板唯一视频通道。整份数组替换，空数组清空策略，空类型或关闭通道释放分析资源。平台编辑时带回完整数组。每行必填 `channel`、`enabled`、`types`，选填 `sensitivity` 和 `autoSensitivity`。缺项采用 50 与 false，设备回报每行全部五个字段。非法类型、范围或同通道重复返回 BAD_PAYLOAD，合同内但本板没有的通道返回 UNSUPPORTED。旧属性文件缺项时迁移本地侦测开关，保留已有规则及人、车、宠物三类。显式清空后重启仍为空。

只有实际录像持有采集引用时才运行侦测。停录、无卡或摄像头关闭时只保存设置。全时录像中热切换由串行分析线程完成，启动或更新时等待首帧有效观察，关闭时等待硬件释放。确认并持久化后回 DONE，再补报属性。事件录像待命时同样持有 Recorder 引用，复用已配置的检测类别与灵敏度。检测设置为空时不会触发。

灵敏度按原值持久化并回报，同档内调节沿用现有确认历史。设置界面可用 0、50、100 分别选择三档。人形、车辆和宠物的模型分数以整数百分值表示，下表为首轮固件参数，现场误报和按实际出现次数计算的检出率仍需挂测标定。

| 灵敏度 | 选项 | 人形新建 | 车辆新建 | 宠物新建 |
| --- | --- | ---: | ---: | ---: |
| 0～33 | 减少误报 | 80 | 80 | 60 |
| 34～66 | 均衡（默认 50） | 65 | 70 | 50 |
| 67～100 | 优先检出 | 60 | 60 | 40 |

- 人、车、宠物按产品类别、框大小和位置分别关联。手动和自动均要求最近三次有效观察中同一目标至少两次达到新建门槛，确认时取当前采集 PTS。若投票期间已越线或入区，在确认帧结算该规则。同一帧的多个框不能相互投票。已确认轨迹的接续门槛暂取新建门槛减 10 分，允许中间缺一次观察，距上一次匹配最多 750 ms。低分框只可接续已经确认的同一目标。
- 开启自动模式后，每 90 次有效观察（3 fps 时约 30 秒）逐类结算。某类有至少三个新建候选只出现一次、随后两个采样均未达到新建条件时，该类新事件改为连续三次命中。连续两个无孤立候选的窗口后恢复。采样间断超过 750 ms、时钟回退、读失败或执行策略变更时重新预热。
- 通用移动使用 80×45 亮度网格。先依据邻域亮度变化抑制局部光照，再按连通区域过滤离散小点。三个档位分别要求区域中心相对起点移动至少 4、3、2 格。当前区域必须与上一有效采样的相近区域关联，单帧面积再大也不会触发。确认后，区域面积达到门槛两倍才视为强移动。手动模式上报已确认移动，自动模式下已确认强移动直接通过，弱移动通常连续两帧，反复单帧干扰后收紧到三帧。纯移动不装载 OM。
- CCP1 操作 4 保留旧空请求和三字节版本 1 请求。新主控发六字节：版本 2、类别掩码、移动档位、人/车/宠物接续下限。v3 响应使用 12 字节头，每个九字节矩形追加一字节分数（0～100），最多 32 框。头部强证据仅使用移动位。主控收到无分数的旧结果会报错。操作 5 释放分析通道、录像索引、MQTT 属性和既有段末上报格式沿用原合同。
- 已确认的人形按类别汇总在场区间。距上次确认不超过 3 秒的再命中沿用同一个 detectionId，区间结束于最后一次实际命中。车、宠物和通用移动的在场区间沿用 750 毫秒续接窗口。录像分段时按各段时间裁剪对应标记。
- 移动区间通过既有 `recordingIndexed.params.detections[].target="motion"` 表达，与已确认目标一样按录像实际覆盖裁剪。通用移动不产生几何规则行为。

### 事件录像

设备接受完整的八字段 `recordingSettings`。选择 `enabled=true, mode=events`，再在通道 0 的 `detectionSettings` 中开启所需类别。空场可以完成配置。就绪要求 TF 目录恢复、视频已从可解码的关键帧开始，以及已启用的分析通道返回有效观察。启用音轨还需全局麦克风许可和真实 AAC 输入。

- 待命期间仅在内存中保存压缩媒体，确认的人、车、宠物或移动均可触发。预录目标 0～60 秒，已完成 GOP 的音视频载荷总计最多 4 MiB、120 组，组装中的 GOP 使用既有单组预算。实际预录从窗口内可用的最早 IDR 开始；预录为零且触发落在 P 帧时请求新的 IDR。
- 同一活动窗口共用一个 `recordingId`。重触发间隔允许 0～360 秒，持续命中延长窗口，窗口结束后的独立事件可立即另起录像。事件录像的最短延录为 750 毫秒，并按延录设置计算收尾时间。允许提前结束时，最后活动达到延录目标后收尾；关闭提前结束时还需到达目标消失所在物理段的目标边界。
- 已完成事件通过原有 `recordingIndexed` 上报，模式为 `events`。逻辑起点包含真实触发时刻；首个 IDR 若晚于触发，可播区间从 IDR 起算。整次事件都没有可提交的视频时，仅上报真实检测，`media` 为空。播放按实际 `local/sd0` 覆盖范围读取，跨物理段沿用同一业务身份。录像许可、摄像头隐私开关、音轨许可和切回全时模式均走现有串行切换与持久化流程。

事件长于卡内可保留时长时，循环覆盖最旧的已完成物理段。录像器暂留其检测索引，窗口结束时一起上报；已淘汰的视频从可播范围移除。待冻结的历史索引最多 16,384 份、合计 64 MiB；预算耗尽会报告存储错误。掉电恢复使用同一事件身份完成已持久化部分的上报。

### 按逻辑录像删除

平台通过 cmd Topic 下发 deleteRecording，使用当前 storageId=sd0、8 位十六进制 volumeId 和 1～128 个互不重复的 recordingId。设备先核对实际挂载的目标卷，再整段删除同一逻辑录像的已完成物理成员、索引和本地封面。当前联调版本暂时跳过录像索引的原卷号核对，正在录制的目标仍报告失败。相同卷上已经确认不存在的录像按已删处理。

单段和多段均先持久接单并回 ACCEPTED。单段在实际删除完成后回 DONE，失败回实际结果。多段确认卡槽与卷号后在 15 秒内回 DONE，再执行实际删除。每包 recordingDeletionProgress 带原 commandReqId、累计 processedCount、totalCount 和本包新增 deletedIds、failures。设备每包最多 16 个结果，两个数组始终存在，终态 finished 的累计数等于总数。命令和进度都使用 QoS 1、完整 JSON 不超过 16 KiB。

卡外任务日志保存清单、阶段和进度原包。断线时已启动的删除继续执行，重连或重启后按原 reqId、messageId、时间和字节补报。实板与平台验收按 [Issue #1 的固件接入协议](https://github.com/cubeeAi/cubee-IPC/issues/1) 执行。

## 录像回放

`startPlayback` 与 `stopPlayback` 管理回放会话。播放控制使用 `cubee.ipc.playback.v1`。回放和直播共用观看槽，回放读取已完成的录像，支持 1 倍速播放、授权音频、暂停、定位及恢复。回放不会主动暂停实时检测，详见[设备端回放](playback.md)。

## OSD 三种模式

新增可读写 `osdMode`，取值 `off`（关闭两层）、`time`（仅左上角时间）、`timeLogo`（时间及右下角固定 Cubee 水印）。复用现有 `timeZone` 和 `timeFormat`：按 IANA 地区转换，`24h` 输出 `YYYY-MM-DD HH:mm:ss`，`12h` 输出 `YYYY-MM-DD hh:mm:ss AM/PM`。关闭 OSD 时修改时间设置仍保持隐藏；切换模式不改变时区、小时制、UTC 时钟或历史录像。

新安装默认 `timeLogo` / `24h`，旧属性文件缺模式时，已有非空 `timeFormat` 迁移为 `time`，否则为 `off`；明确模式保持。空闲时可持久保存配置，不为 OSD 新开摄像头。每次媒体进程重建在 Viewer/Recorder 取得订阅前恢复覆盖层；运行时设置须完成 SDK 调用及属性持久化后才回 `DONE`，失败恢复原模式并明确失败。秒级更新、启动恢复和显示属性事务共用串行边界，防止旧定时任务重放旧设置。

本地 `CCP1` 新增操作 `6`，载荷首字节 `0/1/2` 对应三态。`off` 总长一字节，其余为模式加完整 19 或 22 字节时间文本，成功响应载荷为空。原操作 `1` 保留：非空时间只显示时间，空输入清除时间与品牌。无效版本、保留字节、长度、日期及模式拒绝。旧端点不支持水印时应明确失败。

时间和品牌水印使用独立的 Region。SVG 原件、生成器、依赖和许可见 [OSD 实现说明](osd-implementation-20261118.md)。


## 批量保存到电脑

[IPC 录像导出 WebRTC 协议](recording-export-webrtc.md) 定义一次建会、一次 MQTT 启动和入房后的选片、流控、保存确认与恢复。

设备能力仍使用整数 `recordingExportVersion=1`。开发板已安装 MAIN `0.3.51`，固件在专房内校验清单、按序发送并确认保存。已核对运行程序及平台 `getConfig` 响应，录像导出端到端联调待完成。
