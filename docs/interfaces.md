# 接口约定

## Cubee MQTT

正式依据为 [2026-11-16 服务端交接](server-handoff-20261116.md)所列固定提交。产品 RNHLKVOHWCHQ 的完整 TSL 包含 13 个属性、4 个服务、0 个事件；CPU / 进程内存 / MMZ 暂不属于平台遥测属性。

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

服务端已经交付正式合同；本工程 MQTT TLS/getConfig 已实板验证，C 后端已实板取得真实 H.264；RTC 和按次观看状态机已有源码与主机验证，真实客户端播放已验收，含 0.1.1 主控切换后的手机复验。完整报文与 API 以服务端 [IPC 直播接入](https://github.com/cubeeAi/AiBot/blob/66ad964118c671d4c1d386d136755c88c8ba6f02/doc/接入/设备/IPC直播接入.md) 为准。

1. 用户在 Cubee 客户端发起观看，平台分配独立 sessionId 并下发 startLive，含 sessionId 和 streamType。
2. 设备校验并预留容量后，对原命令回 ACCEPTED；准备中的观看也占容量，超额回 BUSY。
3. 设备用新的设备请求 reqId 发送 startLiveSession，payload.sessionId 取自原命令，从受信任 resp 领取本次凭据。
4. 入房、发布 camera 来源的 H.264 并完成首帧准备后，才对原 startLive 回 DONE；客户端收到真实视频帧才显示播放中。
5. stopLive 只释放匹配 sessionId；writeProperty(cameraEnabled=false) 全局关闭全部观看。故障后释放旧观看，由平台重新授权新会话。

每次观看有独立房间 ipc/{deviceId}/{sessionId} 和设备媒体连接。设备与客户端进入该次观看的同一房间；设备 identity 为 device:{deviceId}，观看者为 viewer:{userId}:{sessionId}。可以共享采集和编码资源，但各观看的停止、失败和回收边界独立。

凭据含 sessionId、room、livekitUrl、token、identity、expiresAt，新入房有效期 120 秒，expiresAt 为 UTC ISO 8601。已连接会话不能只依赖 Token 到期回收。凭据不进入 ACK、遥测、持久状态或普通日志，设备不保存 LiveKit API Secret。

手动 Token 仅用于隔离媒体库的辅助调试，正式联调采用平台预留及 req/resp 流程。视频、SDP、ICE 不经 MQTT 传输。桌面 Python demo 的 RGB 编码和默认 3 路容量不作为板端接口或资源结论。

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

kind：1=H.264 上行，2=Opus 上行，3=Opus 下行，4=请求 IDR（payload 为空）。未知版本、消息类型、非零保留字段和超长 payload 拒绝处理。

H.264 payload 为完整 Annex B access unit，关键帧包含 SPS/PPS；Opus payload 为标准编码帧，duration_us 反映实际帧时长。timestamp_us 不能冒充 Unix 时间；后续适配需明确映射 RTP 时钟和音视频同步。

Go 中 Frame 的 payload 由调用方拥有；C 回调借用 SDK 数据时必须在返回前发送或复制，随后释放 SDK 缓冲区。C 原生结构体不直接 memcpy 到 socket。

C 已实现显式序列化、Unix server、完整帧与 IDR 请求；Go 拥有 C 子进程及单订阅者一帧队列，溢出时丢弃直到新 IDR，实际单帧上限 512 KiB。两侧进程退出与 SDK 缓冲释放有界。音频播放和抖动缓冲尚未实现；当前无音频链路。

## MQTT 基础实现状态

完整包优先级与本地验证见 [MQTT 验证记录](mqtt-verification-20261116.md)。配置 media.executable 后启用真实 cameraEnabled 执行器、容量 1 的观看控制与持久幂等日志。cameraEnabled 表示采集许可：启用时实际起采集并验证首个可恢复帧后释放空闲采集器，观看时再启动；关闭则停止当前观看并释放硬件，完成后才回执和增量上报。启动验证失败时报告 false，不伪报成功。其余属性与服务仍明确 UNSUPPORTED。

control_state_file 为私有原子日志，保留最多 128 条命令结果、64 个待发 ACK、512 个结束 sessionId，文件上限 256 KiB。源码已改为回收已完成且回执确认的记录；执行中、存在待发 ACK、观看尚未结束的成功 startLive 都受保护。为已接单动作预留最终 ACK 的条数和字节空间；无法安全接纳新命令时回 BUSY，不退出主控、不覆盖未确认结果。实际存储写入/同步失败仍停止控制，避免未持久化动作继续执行。

日志 schemaVersion=2 新增原命令 issuedAt、持久 retiredThrough 时间边界和最多 128 个旧格式 legacyRetired 请求 ID。先查已有 reqId，命中即按原字节重放最新结果，载荷冲突回 BAD_PAYLOAD。回收时只选择命令时间早于新命令的安全记录，推进平台命令时间边界；不使用板端当前时间猜测 TTL。未知请求的 ts 小于等于该边界、缺少正数时间或命中旧格式退休 ID 时回 BUSY，不能重新执行。仍在缓存内的命令即使比边界早也可重放。满 128 条且全部来自同一秒时，新身份可能被拒绝，后续时间的新命令可继续接纳。

这是板端有界去重的保守策略；上游合同未规定无限历史结果查询或明确重试保留期。已回收的旧请求不能再恢复原 ACK，只安全拒绝；未见过但延迟到达且落在边界以前的请求同样拒绝。合法重投须保持原 reqId、ts 和 payload，新动作使用新身份。v1 日志没有原 cmd.ts，迁移时保留其原始 ID，不能用 ACK 时间代替。升级后写入 v2，旧程序不能直接读取 v2，回退前须单独处理兼容与状态保留，不可删除日志绕过去重。

ACK 既有保留预算仍为 24 小时；过期未确认 ACK 不被覆盖，仍按原故障策略处理。重启保留 ACCEPTED/最终 ACK 顺序，结束旧观看并拒绝复活，不保存 Token。配置缺少真实媒体执行器时保持基础控制明确拒绝的行为。修复的主机/交叉编译见 [命令日志修复记录](command-journal-verification-20261116.md)，后续已获授权上线 0.1.1 并继续挂测，实板及手机结果见 [部署记录](command-journal-deployment-20261116.md)。

首个媒体配置固定 1280x720@15 H.264 Baseline，main/sub 暂使用同一实际配置，不宣称双码流。正式 SDK 只转封装预编码 Annex B，未解码/重编码；当前 OnRemoteOpus 和 PublishOpus 明确未实现。完整播放及资源结论见 [联调记录](live-bringup-20261116.md)。

## 应用版本及启动信息

按用户最新规范，两个应用进程是一个发布/升级对象：仅报 MAIN / FIRMWARE。产品型号报 CB-CAM-001，芯片型号保留 Hi3516CV610；当前 VERSION 为 0.1.1，固件版本只使用数字 MAJOR.MINOR.PATCH，不带 dev/预发布/构建后缀。两个执行文件摘要放在本地 component-checksums.json；当前没有正式 OTA 包，模块级 sha256 省略，不借用任一执行文件或配置归档的摘要。

后续若开展 OTA，按一个应用包同时交付主控、媒体与配套配置；本次不实现打包、下载、安装、切换或回滚。详细现状与旧编码迁移见 [版本与部署记录](version-reporting-20261116.md)。

versionInfo.boot.bootId 直接读取 Linux /proc/sys/kernel/random/boot_id，应用启动时捕获一次，重报、MQTT 重连及同次系统启动内的应用重启保持同一 UUID；缺失或非标准 UUID 时拒绝生成版本报告，不以进程随机值代替。

bootReason 总是给出实际观测结果。当前实现仅在标准 watchdog bootstatus 明确含 WDIOF_CARDRESET 时给 WATCHDOG_RESET；无证据、零、全 1、异常或不支持时给 UNKNOWN。没有打开 /dev/watchdog、操作寄存器或写入重启意图。本板当前无该 sysfs 接口，也无 chosen boot-reason/其他已核对启动原因节点，因此现有系统只能可靠上报 UNKNOWN。POWER_ON、SOFTWARE_RESET、OTA_REBOOT 的板端识别尚未接入，不能固定推断；OTA 本次明确不做。上述原因字符串是板端约定，TSL 本身允许长度最多 100 的字符串而未列出枚举。
