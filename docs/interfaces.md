# 接口约定

## Cubee MQTT

基础连接仍以 [服务端交接](server-handoff-20261116.md)为准；本轮候选采用用户交付模型、[#66](https://github.com/cubeeAi/AiBot/issues/66)及本次确认的差异。审查副本 [RNHLKVOHWCHQ.tsl.json](../configs/products/RNHLKVOHWCHQ.tsl.json)包含产品属性、设备服务及事件（录像删除与格式化进度的新增定义见[删除同步方案](recording-deletion-sync-20261121.md)）；导入模型不代表后端接口已经上线。CPU / 进程内存 / MMZ 仍不属于产品遥测属性。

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
4. `stopLive` 只释放匹配的 `sessionId`。关闭摄像头许可时会结束当前观看。

`supportedVideoCodecs` 接受最多两个小写编码名 `h264`、`h265`。包含 `h265` 时选 H.265，省略、空数组或仅声明 `h264` 时选 H.264。同一会话首次接单确定编码，同一 `reqId` 的重投沿用原回执。如果客户端声明 H.265 后协商或解码失败，结束原会话，再以 `["h264"]` 和新的会话身份重建一次。设备协议按 [Issue #3](https://github.com/cubeeAi/cubee-IPC/issues/3) 更新，上游应同步使用新的建会载荷。

每次观看有独立房间 ipc/{deviceId}/{sessionId} 和设备媒体连接。设备与客户端进入该次观看的同一房间；设备 identity 为 device:{deviceId}，观看者为 viewer:{userId}:{sessionId}。可以共享采集和编码资源，但各观看的停止、失败和回收边界独立。

凭据含 sessionId、room、livekitUrl、token、identity、expiresAt，新入房有效期 120 秒，expiresAt 为 UTC ISO 8601。已连接会话不能只依赖 Token 到期回收。凭据不进入 ACK、遥测、持久状态或普通日志，设备不保存 LiveKit API Secret。

手动 Token 仅用于隔离媒体库的辅助调试，正式联调使用平台随建会签发的凭据。视频、SDP、ICE 不经 MQTT 传输。桌面 Python demo 的 RGB 编码和默认 3 路容量不作为板端接口或资源结论。

## 直播画质控制

设备端按 [issue #2](https://github.com/cubeeAi/cubee-IPC/issues/2) 实现以下档位，组合负载和手机实际接收规格待实板验收。四档沿用已有画质控制和会话权限。回放按 TF 原录像编码发布，详见 [回放画质](playback.md#回放画质)。

| quality | 档位 | 分辨率 | 目标帧率 | CBR 起测值 |
| --- | --- | --- | --- | --- |
| economy | 省流 | 640×360 | 30 fps | 700 kbps |
| standard | 标准（默认） | 1280×720 | 30 fps | 2000 kbps |
| hd | 高清 | 1920×1080 | 30 fps | 3500 kbps |
| uhd | 超高清 | 2560×1440 | 30 fps | 4000 kbps |

每次直播从标准档起播。`media-1440p.conf` 的 TF 主录像使用 2560×1440、30 fps H.265。H.265 超高清复用主路码流。H.264 超高清共享 1440p30 的 VPSS 原图输出，由独立 VENC 编码，避免重复分配 1440p 原图池。其他档位由独立 VPSS 输出缩放后交给同一副路 VENC。旧 720p 配置仅支持标准档，保留所配置的 15 或 30 fps。H.265 标准档复用录像主路，H.264 直播使用同规格副路。

客户端沿用 WebRTC 实时控制协议的 `cubee.voice.control.v1`、可靠定向发送、1024 字节上限、viewer 身份和 v1 信封。客户端固定展示表中的四档，起播绑定设备的首条 camera 轨。选择档位时发送 `live.quality.set`，在 `payload.quality` 传档位名称。用实际会话和设备 ID 替换示例值，时间为当前 Unix 秒，`expiresAt = ts + 5`，同一次重试沿用原包。

~~~json
{"schemaVersion":1,"topic":"cubee.voice.control.v1","type":"live.quality.set","reqId":"quality-02","sessionId":"ls_example","deviceId":"ipc-example","source":"viewer","target":"device","seq":2,"ts":1794873600,"expiresAt":1794873605,"payload":{"quality":"hd"}}
~~~

设备以 `type=ack`、`ackOf` 关联请求，`payload.ok` 和 `payload.code` 给出业务结果。切档的 `COMPLETED` 表示同房间新轨道已交付首个 IDR，旧轨已撤销。客户端用设备身份和 ACK 中的 `payload.state.videoTrackSid` 匹配新轨道，用 `generation` 忽略迟到的旧状态。回执状态还包含实际生效的 `quality`、`width`、`height`、帧率 `fps` 和编码 `videoCodec`。

非法参数、重复 ID 冲突、过期与旧序号分别按既有协议失败。板型未提供目标档报 `UNSUPPORTED_QUALITY`。新源准备失败时，设备尝试恢复原档，成功恢复会回 `MEDIA_ERROR` 并附上仍生效的原轨状态。无法确认发布或恢复结果时，设备在 DataChannel 仍可用的情况下先尝试返回 `MEDIA_ERROR`，随后结束观看会话。该回执省略轨道状态。

## C/Go 本地帧协议 v1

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

Go 中 Frame 的 payload 由调用方拥有；C 回调借用 SDK 数据时必须在返回前发送或复制，随后释放 SDK 缓冲区。C 原生结构体不直接 memcpy 到 socket。

C 已实现显式序列化、Unix server、完整帧与 IDR 请求；Go 拥有 C 子进程及单订阅者一帧队列，溢出时丢弃直到新 IDR，实际单帧上限 512 KiB。两侧进程退出与 SDK 缓冲释放有界。0.2.0 候选新增独立音频端点和标准 Opus 播放/抖动缓冲，见下节；0.2.0 两个程序已同时部署，旧 0.1.1 只启用视频，不能混用两版端点。

## MQTT 基础实现状态

完整包优先级与本地验证见 [MQTT 验证记录](mqtt-verification-20261116.md)。配置 media.executable 后启用真实 cameraEnabled 执行器、容量 1 的观看控制与持久幂等日志。cameraEnabled 表示采集许可：启用时实际起采集并验证首个可恢复帧后释放空闲采集器，观看时再启动；关闭则停止直播、采集和写入新录像，完成后才回执和增量上报。历史回放依据平台会话授权独立运行。启动验证失败时报告 false，不伪报成功。0.2.0 候选新增 microphoneEnabled 全局采集许可；其余属性与服务仍明确 UNSUPPORTED。

control_state_file 为私有原子日志，保留最多 128 条命令结果、64 个待发 ACK、512 个结束 sessionId，文件上限 256 KiB。源码已改为回收已完成且回执确认的记录；执行中、存在待发 ACK、观看尚未结束的成功 startLive 都受保护。为已接单动作预留最终 ACK 的条数和字节空间；无法安全接纳新命令时回 BUSY，不退出主控、不覆盖未确认结果。实际存储写入/同步失败仍停止控制，避免未持久化动作继续执行。

日志 schemaVersion=2 新增原命令 issuedAt、持久 retiredThrough 时间边界和最多 128 个旧格式 legacyRetired 请求 ID。先查已有 reqId，命中即按原字节重放最新结果，载荷冲突回 BAD_PAYLOAD。回收时只选择命令时间早于新命令的安全记录，推进平台命令时间边界；不使用板端当前时间猜测 TTL。未知请求的 ts 小于等于该边界、缺少正数时间或命中旧格式退休 ID 时回 BUSY，不能重新执行。仍在缓存内的命令即使比边界早也可重放。满 128 条且全部来自同一秒时，新身份可能被拒绝，后续时间的新命令可继续接纳。

这是板端有界去重的保守策略；上游合同未规定无限历史结果查询或明确重试保留期。已回收的旧请求不能再恢复原 ACK，只安全拒绝；未见过但延迟到达且落在边界以前的请求同样拒绝。合法重投须保持原 reqId、ts 和 payload，新动作使用新身份。v1 日志没有原 cmd.ts，迁移时保留其原始 ID，不能用 ACK 时间代替。升级后写入 v2，旧程序不能直接读取 v2，回退前须单独处理兼容与状态保留，不可删除日志绕过去重。

ACK 既有保留预算仍为 24 小时；过期未确认 ACK 不被覆盖，仍按原故障策略处理。重启保留 ACCEPTED/最终 ACK 顺序，结束旧观看并拒绝复活，不保存 Token。配置缺少真实媒体执行器时保持基础控制明确拒绝的行为。修复的主机/交叉编译见 [命令日志修复记录](command-journal-verification-20261116.md)，后续已获授权上线 0.1.1 并继续挂测，实板及手机结果见 [部署记录](command-journal-deployment-20261116.md)。

新板级配置使用 `boards/hi3516cv610-sc4336p/media-1440p.conf` 作为 `media.board_config` 的来源。主路为 SC4336P 原生 2560×1440、30 fps H.265 Main，CBR 起测值 4000 kbps。板端仍识别同规格的显式 H.264 配置，便于对比测试。Go 经 `<socket_path>.live` 建立副路，首字节低七位 1～4 对应四档，最高位为 1 选择 H.265，后续字节 0 请求 IDR。关闭连接释放副路，TF 主路持续生产。升级时 C 和 Go 程序及板级配置配套使用。

## 应用版本及启动信息

按用户最新规范，两个应用进程是一个发布/升级对象：仅报 MAIN / FIRMWARE。产品型号报 CB-CAM-001，芯片型号保留 Hi3516CV610；当前 VERSION 为 0.1.1，固件版本只使用数字 MAJOR.MINOR.PATCH，不带 dev/预发布/构建后缀。两个执行文件摘要放在本地 component-checksums.json；当前没有正式 OTA 包，模块级 sha256 省略，不借用任一执行文件或配置归档的摘要。

后续若开展 OTA，按一个应用包同时交付主控、媒体与配套配置；本次不实现打包、下载、安装、切换或回滚。详细现状与旧编码迁移见 [版本与部署记录](version-reporting-20261116.md)。

versionInfo.boot.bootId 直接读取 Linux /proc/sys/kernel/random/boot_id，应用启动时捕获一次，重报、MQTT 重连及同次系统启动内的应用重启保持同一 UUID；缺失或非标准 UUID 时拒绝生成版本报告，不以进程随机值代替。

bootReason 总是给出实际观测结果。当前实现仅在标准 watchdog bootstatus 明确含 WDIOF_CARDRESET 时给 WATCHDOG_RESET；无证据、零、全 1、异常或不支持时给 UNKNOWN。没有打开 /dev/watchdog、操作寄存器或写入重启意图。本板当前无该 sysfs 接口，也无 chosen boot-reason/其他已核对启动原因节点，因此现有系统只能可靠上报 UNKNOWN。POWER_ON、SOFTWARE_RESET、OTA_REBOOT 的板端识别尚未接入，不能固定推断；OTA 本次明确不做。上述原因字符串是板端约定，TSL 本身允许长度最多 100 的字符串而未列出枚举。

## #65 音频控制与本地扩展（0.2.0）

音频正式合同为 [WebRTC 实时控制协议第 9 节](https://github.com/cubeeAi/AiBot/blob/d0f2f42be8013f5e2a90e131f322b72e4aedba25/doc/接入/设备/WebRTC实时控制协议.md#9-ipc-直播听音与对讲)，定稿 9b5e2dde；已复核 d0f2f42b 的 9.1～9.5 未变化。topic 为 cubee.voice.control.v1，可靠定向传输、完整 JSON 最多 1024 UTF-8 字节。仅接受当前 viewer:{十进制 userId}:{sessionId} 的 audio.state.get、audio.mic.set、audio.talk.set，回复来自 device:{deviceId}；不接受 AI 退出、持久属性写入或新发话授权类型。

新观看 listenEnabled/talkEnabled 均为 false。state.get 只发现完整实现能力，不打开 AI/AO。实际 C 音频执行器支持双向时上报 FULL_DUPLEX，当前 aec=false。mic 开启只有在真实 AI/Opus 与 LiveKit microphone 轨道首个样本成功后完成；talk 开启核对精确 publication SID、实际 viewer、音频类型和 microphone source，在 AO 与该轨道订阅准备好后回 ready，首个有效 PCM 成功写入 AO 后才发 playing。该状态不代表声学出声或 AEC 通过。

先接纳回 ACCEPTED，再按真实结果回 COMPLETED 或明确失败；两种 ACK 都带实际状态。请求 seq 为正安全整数，设备 ACK/状态共用递增序号；原包重复回原字节。每会话最多 32 条回执、8 个已验证来源、每方向一个可替换待执行目标和 8 个同目标等待者。完成回执至少保留 60 秒，淘汰后仍保留来源水位。最多记住 64 个已使用 SID；达到上限时新开启回 BUSY，停止及状态查询继续处理，新观看重建集合。停止使旧代际先失效，缓存满也执行清理，不能因 BUSY 继续播放；下一次开启必须新 SID。

每个准备动作总窗口至多 5 秒，执行器预留 1.5 秒用于失败清理。客户端仍有自己的总期限，超时只能视作未确认。SDK 的发布响应等待为 10 秒；对不可取消接口只容许一个在途调用，超时后立即禁用本地音轨，迟到结果只撤销发布；原调用退出前新听音准备回 BUSY。信令经公开 WebSocket Dialer 包装为每次写至多 750 ms，证书链和主机名校验保持启用。不修改模块缓存或 SDK 源码。

本地音频使用同一 C 媒体进程、同一私有目录内的 `<videoSocket>.audio`，容量一个连接，socket 0600。沿用 CIPC v1 的 32 字节头，该端点的消息类型如下。必须同一次 MAIN 更新两个程序，不把新类型发给旧媒体端点。

| kind | 载荷与边界 |
| --- | --- |
| 5 控制 | 12 字节：requestId u32、generation u32、op u8（0 查询、1 mic、2 talk）、enabled u8、reserved u16=0；小端；头部时间、维度、flags 全零 |
| 6 状态 | 16 字节：requestId u32、generation u32、op、enabled、capabilityBits、event、code i32；能力位 listen=1/talk=2/full=4；event=0 回复/1 首写/2 错误；事件 requestId=0 |
| 7 上行 | generation u32 + 一个完整标准 Opus 包；实际 AI 16 kHz、单声道、signed16、320 点/20 ms；头部为 SDK 采集微秒和 20000 us 时长 |
| 8 下行 | generation u32 + 一个完整标准 Opus 包；允许 2.5～120 ms，标准解码器输出 16 kHz 单声道；AO 以本机单调时钟和 320 点分帧 |

代际标签只存在于本地 IPC，送 RTP 前剥除；Opus RTP 时钟固定 48000 Hz，SDP opus/48000/2 不表示强制双声道。上下行编码包各最多 65536 字节，另加 4 字节标签。上行三包（60 ms）；下行四包（最坏 480 ms）满时丢旧；RTP 重排八包、空洞最多等 60 ms，无积压时阻塞读取，停止主动唤醒。AO 五个 20 ms 驱动帧，单次写等待 40 ms，120 ms 包最多六次写。上述是容量/预算，实际端到端延迟未测量。

writeProperty(microphoneEnabled) 接通独立全局许可。false 取消采集准备和发布，不禁止手机到扬声器；true 只允许新的听音请求，不恢复旧意图。新建/旧日志缺字段时许可缺省 true，但没有 viewer 开启不开始采音。日志升级到 schemaVersion=3，兼容读 1/2，并保留原命令水位和缓存保护。0.1.1 不能读新版日志；回退应用必须配套恢复升级前日志，部署前保存原始备份。没有录像实现，不伪造录像音频控制成功。

观看结束、viewer 离开、指定轨道卸载或解除静音后再次静音，会收口相应资源；RTP 停顿/DTX 不判断离线。MQTT/LiveKit 故障、重连或 cameraEnabled=false 沿原观看取消路径回收。新观看新 sessionId，不恢复旧听音/发话。音频错误保留真实 error/errorCode，默认保留视频。实现与实际验证范围见 [实施记录](audio-implementation-20261117.md)。

部署补充：0.2.0 已在不重启板卡的条件下上线并续开挂测；手机 Web 发话时真实 AI/AO 同时运行、退出后释放已观测。声学听感/AEC 与未执行的异常场景仍待验收，具体数据见实施记录。

## 本地录像接口（2026-11-17，0.3.0）

Process.Acquire(ctx, Viewer/Recorder) 为固定角色取得一次本地采集引用；每角色容量为一，返回 Lease 及只读完整 AU 队列。Lease.Release(ctx) 摘除自己的队列，仅最后一个引用停止媒体进程；清理使用独立预算。Process.Stop(ctx) 用于全局关闭和故障，撤销所有旧引用，旧引用不能影响后来启动的进程。Start/Subscribe/Stop 保留用于独占诊断，不应与正式共享引用混用。

Viewer 主副路均最多 24 帧、2 MiB 总载荷，Recorder 最多 120 帧，每帧最多 512 KiB。Recorder 同时按已排队载荷限制为 2 MiB，录像工作者拒绝排队超过 4 秒的输入。共享载荷由 Go 持有并且只能读取。队列溢出时清空本角色旧帧、等待自带编码恢复参数的新 IDR，关键帧请求有既有限速。完整 AU 读取期限为两秒，失败取消当前源并清空队列；不让失效采集无限保留旧帧。没有在分发路径执行磁盘、网络或用户回调。

独立 cubee-storage-probe 只读验证显式块设备、独立挂载点、录像子目录、身份和容量；失败不创建或改写任何目录。其快照不代替录像器逐次写入保护。以上接口已随 0.3.0 部署，全时视频写入、循环覆盖及本地查询/定位实板通过；没有增加 MQTT 或客户端远程回放能力。录像控制和音频许可仍需依据正式合同实施。

## 全时/事件录像与回看（设计提案）

用户确认全时和事件是互斥单选模式；一个录像器先提交旧模式片段，再进入新模式，共用 fMP4、片段索引和读取接口。两模式均采用循环覆盖，按实际录像开始时间清理最早已完成片段及关联索引，不永久保留事件文件。事件模式使用有界预录/延录及合并，真实检测源单独验收。结构、参考与验证要求见 [录像与回看设计](recording-design-20261117.md)。

固定合同 66ad9641 的 recordingSettings 已有 audioEnabled、clipDurationSec（1～60）、retriggerSec（0～60）、stopWhenInactive；全局 microphoneEnabled 对录像音频同样生效。模式/启停、预录/延录、事件身份与回放授权/查询/seek 需新增正式合同；新增平台合同保持提案；本轮全时录制由显式本地配置启用，既有控制器仍明确拒绝尚无执行器的后端录像配置，不发布新的 MQTT 类型。

## 全时录像部署进展（2026-11-17）

MAIN 0.3.0 已实现共享采集消费者、H.264 fMP4 写入、持久时间索引、本地分页/定位、最旧已完成文件循环回收和提交边界恢复，主机竞态、静态检查及 ARM 构建通过；已部署 0.3.0，真实 TF 全时写入、小配额最旧回收、时间定位及完整/分片解码均通过，正常参数持续录像。旧配置不自动开启录像，事件模式/AAC/远程回放没有伪支持。配置、内存/目录预算、故障与平台合同边界见 [实施记录](recording-implementation-20261117.md)。

## 本轮属性与全时录像候选

本节描述新增源码，尚未安装到板端。旧 0.3.0 的实测继续按原记录解释，不能代替新增音轨、OSD 和 COS 实传验收。

- 普通属性与完整版本分开发送。连接后普通首包随机等待 0～60 秒，全量间隔采用 getConfig 基准的 80%～120%；实际变化立即按顶层增量发送，不重置全量定时器。versionInfo 在启动/重连时独立用 QoS 1 完整上报，不随每个普通周期重复。
- 设备停录后可将已提交的录像库交给删除任务，同一 TF 卡挂载上的批次复用历史索引。执行前核对实际卷和挂载代际；删除使用原有持久提交与结果上报。
- 已完成录像的汇总目录以有界快照保存在 TF。启动复核卷号、目录及文件元数据，对新增、已改变和未完成的事务沿用正式索引恢复。快照缺失或校验失败时重建。
- 普通快照包含 cameraEnabled、microphoneEnabled、完整 recordingSettings、真实 storageInfo，以及能够确认的 timeZone/timeFormat。每项 storageInfo.volumeId 取当前挂载介质已核实的 8 位十六进制 FAT 卷序列，缺卡或未知时省略。全量普通属性快照带 notificationMode，当前固定为 off。未实现的 PIR、检测、功耗和夜视不填模拟值。
- 设备启动时在首次挂载已登记 FAT32 TF 卡之前检查文件系统。仅在确认现有文件与目录簇链完整时修复非正常卸载标记、空闲计数和孤立的未引用尾簇。先将修改前后的扇区保存到卡外，完成修复及复查后再挂载。修复期间设备控制继续运行。
- 自检导致介质不可用时，设备在 storageInfo 的 sd0 项上报 state=error，并附可选 reason。fat_file_truncation_required 表示已登记目录项的文件簇链与长度不符，fat_cluster_cross_link 表示文件或目录共享簇或存在环，fat_directory_repair_required 表示目录结构或名称项损坏，fat_orphan_data_recovery_required 表示存在可能需要人工恢复的未引用簇链，fat_copies_differ 表示 FAT 副本冲突，fat_io_error 表示介质读写异常。上述情况保留卡上文件及目录供诊断。
- `networkInfo` 是实际平台通信有线口的只读快照，与其他普通属性同包。首次连接及重连沿用错峰全量，链路、IPv4 地址、默认路由或 DNS 变化会触发完整对象增量，连续通知读取到相同值时不重发。采集通过 Linux 网络通知和解析器目录文件事件驱动，沿用既有全量周期校准。启动脚本传入 `CUBEE_IFACE` 和 `CUBEE_RESOLV`，旧启动入口可由实际 MQTT 连接源地址定位物理有线口，默认读取 `/etc/resolv.conf`。
- `connectionType` 固定为 `ethernet`。`linkUp` 来自物理载波，可确认断线时传 `false`。`mac` 为大写冒号分隔。`ipAddress` 和点分 `subnetMask` 来自同一条当前 IPv4 记录，`gateway` 为该口实际默认网关。`dnsServers` 按系统配置顺序取最多三个 IPv4 或 IPv6；明确无配置传 `[]`，无法读取则省略。每次重新构建对象，失效的地址和掩码随下次快照移除。
- timeZone 为可读写 IANA 名称，未配置时默认 Asia/Shanghai；启动在实际应用并保存后上报，已有明确地区选择保持。固件携带固定时区数据，真实替换系统 TZif 并持久化属性后回 DONE；OSD 使用该规则，录像 UTC 时间与历史画面不变。timeFormat 的 12h 必须显示 AM/PM，SDK 实际更新成功才能完成；媒体未运行时不会为了设置显示而绕过许可启动摄像头。
- nightVisionMode 仅保留 infrared/off，移除 color。用户已确认当前模组没有安装红外外设，仅预留 GPIO 扩展口；本期不实现夜视，两个模式均返回 UNSUPPORTED，不生成夜视遥测。后续外设、板级映射与切换验收单独处理。
- recordingSettings 八字段必填并整体替换。启用仅支持 continuous；全时保存但忽略四个事件参数，事件模式启用拒绝。首次无许可保持关闭，既有显式本地全时许可可以迁移。实际启动须等到非空录像分片已提交，不能只登记后台任务就回 DONE。正常配置切换先结束旧文件，再交接原存储对象和排他锁；重启、介质变化或故障仍走正常恢复，失败候选未退出时不另起写入器。
- 同一 C AI 将真实 PCM 供给 Opus 与 AAC-LC。录像 AAC 为 16kHz 单声道、1024 点、标准 ADTS；Go 去除公开 ADTS 头后封装 fMP4，不重编码。microphoneEnabled 约束全部采音，audioEnabled 只控制录像音轨。观看退出保留录像采音引用；AEC 仍未实现。

### 本地协议扩展与持久格式

CIPC 音频端点新增 kind=9（四字节代际 + 标准 ADTS）、op=3（录像采音），能力 bit3 表示 AAC 录像接口。旧 bit0/1/2 和 Opus 格式保留，新 Go 对没有 bit3 的媒体服务明确拒绝录音轨。新功能需要匹配 MAIN/C 媒体产物，不能混装后宣称可用。

设备控制使用同目录 `.control` Unix stream，权限 0600。请求为 `CCP1`、一字节操作、三字节零保留、四字节小端长度及最多 32 字节载荷；响应为四字节有符号错误码、四字节长度和最多 512 KiB 数据。操作 1 更新/清除时间 OSD，操作 2 抓取 320×180 JPEG，操作 3 的红外硬件当前未实现。JPEG 前八字节是原始采集 PTS，仅作本地校验，不上传此前缀。0.3.5 操作 4 读取分析观察，5 释放分析资源，均要求空输入。观察头为一字节版本 1、一字节框数、两个零字节、八字节小端采集 PTS。每个框九字节，依次为类别（1 人、2 车辆、3 宠物）及四个 uint16 小端原图万分比坐标；最多 32 框。空场仍带 PTS。

schema 2 引入独立 recordingId、实际 AAC 标记和冻结事件。0.3.5 开启本地录像检测时，新段写 schema 3 并持久保存段内微秒标记。该版本兼容读取 schema 1、2，原历史冻结报告按原字节重发。0.3.4 无法读取 schema 3，回退需保留新版索引及未确认事件并使用兼容读取器。

### 录像与缩略图上行

每个完成全时段上报 recordingIndexed，来源为 local/sd0。新录像的本地来源可附 volumeId，取写入时保存在索引中的 FAT 卷序列。全时段及跨物理段的事件录像均沿用同一已核实原卷，换卡后补发仍使用原报文。历史缺字段或归属不明时省略。detections 携带已确认的 person、vehicle、pet 在场区间，以及已配置规则命中的 behavior 和 ruleId。没有命中时为 []。目标或行为的 startAt 减段 startAt 即段内出现秒数。检测只随段末上报，每包至多 32 条检测、32 个覆盖区间和 16 KiB JSON；检测续包允许 media 为空。分包身份、原时间和字节冻结。独立 TF `.event` 发件箱在视频淘汰后仍保留未确认业务事实，上限 16384 条/64 MiB；满时拒绝新关键提交，保留旧项，不无限缓存或覆盖未确认事实。PUBACK 后才推进持久进度。

缩略图只在段内真实抓取，上传前核对 PTS 属于该完成段的实际覆盖。事件录像按逻辑录像 ID 采集一张，首次失败可在后续物理段补抓。图片若跨切段返回，等待同一事件的物理分片提交，再按实际 PTS 归属。申请使用 req/resp 的 getMediaUploadUrl；[请求 Schema](../configs/products/getMediaUploadUrl.request.schema.json)将五个 payload 字段列为必填。图片按 HTTPS PUT 原始字节直传，成功后冻结 mediaUploadCompleted；失败省略 mediaRef/ranges。预留 mediaRef 不当作已生效 thumbnailRef，签名 URL 不写入属性、索引、缓存或日志。

`thumbnail_upload.allowed_hosts` 必须显式配置，缺省关闭；只接受最多四个精确 COS 桶域名。用户本轮确认的域名已放入 device.example.json。其他返回域名、HTTP、非标准端口和重定向拒绝。失败最多三次有界尝试，过期重申用新 reqId，不给原请求续期。

0.3.5 实板验收使用本地检测参数。事件触发录像、夜视、云视频和循环覆盖后的平台可用性同步仍待单独实现。[历史集成验收](recording-detection-20261118.md)

### 通道侦测属性（当前源码）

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
- CCP1 操作 4 保留旧空请求和三字节版本 1 请求。新主控发六字节：版本 2、类别掩码、移动档位、人/车/宠物接续下限。v3 响应使用 12 字节头，每个九字节矩形追加一字节分数（0～100），最多 32 框。头部强证据仅使用移动位。Go 与 C 配套发布，新主控收到无分数的旧结果会报错。操作 5 释放分析通道、录像索引、MQTT 属性和既有段末上报格式沿用原合同。
- 已确认的人形按类别汇总在场区间。距上次确认不超过 3 秒的再命中沿用同一个 detectionId，区间结束于最后一次实际命中。车、宠物和通用移动的在场区间沿用 750 毫秒续接窗口。录像分段时按各段时间裁剪对应标记。
- 移动区间通过既有 `recordingIndexed.params.detections[].target="motion"` 表达，与已确认目标一样按录像实际覆盖裁剪。通用移动不产生几何规则行为。

### 事件录像（当前源码）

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

独立回放会话由 startPlayback / stopPlayback 管理，实际播放控制走 cubee.ipc.playback.v1；设备与直播共用观看槽，不取得现场采集引用。复用 recordingId 与真实 ranges，支持无声一倍速播放、暂停、IDR 拖动和恢复。实现、取消与循环覆盖约束、完整协议入口及平台配套边界见 [设备端全时回放](playback.md)。代码接入和构建通过不等于客户端实板播放已验收。
## OSD 三种模式（2026-11-18，MAIN 0.3.6 已部署）

新增可读写 `osdMode`，取值 `off`（关闭两层）、`time`（仅左上角时间）、`timeLogo`（时间及右下角固定 Cubee 水印）。复用现有 `timeZone` 和 `timeFormat`：按 IANA 地区转换，`24h` 输出 `YYYY-MM-DD HH:mm:ss`，`12h` 输出 `YYYY-MM-DD hh:mm:ss AM/PM`。关闭 OSD 时修改时间设置仍保持隐藏；切换模式不改变时区、小时制、UTC 时钟或历史录像。

新安装默认 `timeLogo` / `24h`，旧属性文件缺模式时，已有非空 `timeFormat` 迁移为 `time`，否则为 `off`；明确模式保持。空闲时可持久保存配置，不为 OSD 新开摄像头。每次媒体进程重建在 Viewer/Recorder 取得订阅前恢复覆盖层；运行时设置须完成 SDK 调用及属性持久化后才回 `DONE`，失败恢复原模式并明确失败。秒级更新、启动恢复和显示属性事务共用串行边界，防止旧定时任务重放旧设置。

本地 `CCP1` 新增操作 `6`，载荷首字节 `0/1/2` 对应三态。`off` 总长一字节，其余为模式加完整 19 或 22 字节时间文本，成功响应载荷为空。原操作 `1` 保留：非空时间只显示时间，空输入清除时间与品牌。无效版本、保留字节、长度、日期及模式拒绝；新 Go 和旧 C 混装会明确失败，不静默忽略 logo。

时间 Region 0 与品牌 Region 1 均绑定唯一 VENC0，主 H.264 完整 AU 经原共享采集路径同时供直播及 TF 录像使用，不修改 LiveKit 推送与录像封装。SVG 原件、生成器、依赖、许可与验证边界见 [OSD 实现说明](osd-implementation-20261118.md)。MAIN 0.3.6 已配对部署；用户确认直播可见，真实 TF 首个完整提交分片解码确认包含时间和 logo，生产配置为 timeLogo / Asia/Shanghai / 24h。实板三态及 AM/PM、同 PTS 共享 AU 和短期资源快照见实现记录；长时间组合负载仍需独立验收。


## 批量保存到电脑

[IPC 录像导出 WebRTC 协议](recording-export-webrtc.md) 定义一次建会、一次 MQTT 启动和入房后的选片、流控、保存确认与恢复。

设备能力仍使用整数 `recordingExportVersion=1`。开发板已安装 MAIN `0.3.51`，固件在专房内校验清单、按序发送并确认保存。已核对运行程序及平台 `getConfig` 响应，录像导出端到端联调待完成。
