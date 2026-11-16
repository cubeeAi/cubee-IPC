# 服务端交接记录：2026-11-16

依据：[AiBot #64 交接回复](https://github.com/cubeeAi/AiBot/issues/64#issuecomment-6906183907)，固定提交 66ad964118c671d4c1d386d136755c88c8ba6f02。issue 早期正文中的“尚无 IPC 建会请求”已过时。

## 资料

- [固件开发指南](https://github.com/cubeeAi/AiBot/blob/66ad964118c671d4c1d386d136755c88c8ba6f02/doc/接入/设备/IPC固件开发指南.md)
- [IPC 直播合同](https://github.com/cubeeAi/AiBot/blob/66ad964118c671d4c1d386d136755c88c8ba6f02/doc/接入/设备/IPC直播接入.md)
- [MQTT 主稿](https://github.com/cubeeAi/AiBot/blob/66ad964118c671d4c1d386d136755c88c8ba6f02/doc/接入/设备/MQTT通讯文档.md)
- [完整 TSL](https://github.com/cubeeAi/AiBot/blob/66ad964118c671d4c1d386d136755c88c8ba6f02/deploy/products/RNHLKVOHWCHQ.tsl.json)
- [Python demo 说明](https://github.com/cubeeAi/AiBot/blob/66ad964118c671d4c1d386d136755c88c8ba6f02/scripts/README-ipc-live.md)

这五份原文保存到忽略目录 downloads/cubee-server-contract-66ad9641/，保留上游路径；这是合同快照，不是完整 ZIP 资料包。

服务端报告桌面离线回归 66/66 通过，使用虚构凭据和模拟 MQTT、LiveKit、媒体。真实板端到 Cubee 客户端的联合验收仍待完成。

## 完整 Release 资料包

原始 ZIP 已下载并解压，共 18 个文件，源码基准与上述固定提交相同：
- ZIP：downloads/cubee-ipc-firmware-kit-20261116-66ad9641.zip
- 解压目录：downloads/cubee-ipc-firmware-kit-20261116-66ad9641/
- 先读解压目录根 README.md，再按其顺序阅读开发指南、IPC/MQTT 合同、完整 TSL 和 demo 说明。
- SHA-256：bef326c43484f2307a688bb3249d1b014f1da940d1ed668a916fd0789c70ee49，与 GitHub Release 元数据一致。
- 核对记录：downloads/cubee-ipc-firmware-kit-20261116-66ad9641.manifest.json。
- 已检查 ZIP CRC、18 个解压文件与原包字节一致、包内两份 TSL 一致；没有安装依赖或运行 demo / 测试。
- 原包将未纳入 ZIP 的文档链接改为同一固定提交的在线链接，属于打包说明中的调整。开发优先参考完整包，早先的五文件快照保留作源码合同对照。

## 已定合同

- 产品 RNHLKVOHWCHQ：13 个属性、3 个平台下行服务、1 个设备上行服务、0 个事件。CPU、进程内存和 MMZ 不在当前 TSL 中，先记录在固件联调结果。
- MQTT 为 mqtt.cubee.chat:8883，校验证书链和主机名；ClientId = Username = deviceId，密码为设备密钥。绑定授权码不能作为 MQTT 密码，同一设备身份不同时运行桌面 demo 和板端程序。
- Keep Alive 40 秒；普通全量基准缺省 60 秒，按 80%～120% 独立随机调度，变化立即增量。普通遥测 QoS 0，完整 versionInfo QoS 1，重连和缓存额度遵守 MQTT 主稿。
- cmd.ts 及设备上行 ts 为 Unix 秒 JSON 整数；历史字符串和 resp.ts 十进制字符串按同一秒级时间兼容解析。
- 用户点击观看后，平台分配独立 sessionId 并下发 startLive。设备预留容量后回 ACCEPTED，再用新的设备请求 reqId 发送 startLiveSession，payload.sessionId 来自原命令。
- 响应含 sessionId、room、livekitUrl、token、identity、expiresAt。命令 reqId、设备请求 reqId、sessionId 分别关联。凭据只从受信任 req/resp 获取，不进入 ACK、遥测、状态文件或普通日志。
- 每次观看有独立房间 ipc/{deviceId}/{sessionId} 和设备媒体连接。可共享采集器和编码器，但各观看独立接纳、停止、失败与回收。准备中的观看也计入容量；先实现容量 1，第 2 路返回 BUSY，不照搬桌面 demo 默认 3 路。
- 设备 identity 为 device:{deviceId}，观看者为 viewer:{userId}:{sessionId}。视频用 camera 来源发布。新入房 Token 有效期 120 秒，expiresAt 为 UTC ISO 8601；不依靠 Token 到期管理已连接会话。
- 入房、发布和首帧准备完成后才对原 startLive 回 DONE；客户端收到真实视频帧才算播放成功。
- stopLive 只停止匹配 sessionId；cameraEnabled=false 全局关闭。没有真实执行器的属性/服务明确失败，不上报伪状态。
- 退出、无人入房超时、MQTT/LiveKit 故障后释放资源；恢复后重新授权新会话，不恢复已结束 sessionId。

## 接续顺序

TLS/MQTT、getConfig、真实 versionInfo/已实现属性 → cameraEnabled 实际执行与回执 → startLive 接纳与 startLiveSession 凭据 → 一路 SC4336P H.264 到 Cubee 客户端 → 容量、幂等、独立停止与回收。

Python demo 将 RGB 帧交给 SDK 编码，不是 C/Go 接收预编码 Annex B access unit 的现成接口。手动 Token 可用于隔离媒体库调试，正式联合验收采用平台按次观看流程。双向音频/AEC、录像与检测按后续月份推进。

## 板端本地推进记录

完整包已按指定顺序阅读；V1.2 NAND SDK 配套及恢复资料见 [SDK 索引](sdk-recovery-index.md)，MQTT 基础源码及诊断入口的 19 项主机测试见 [MQTT 验证记录](mqtt-verification-20261116.md)。本轮未运行 Python demo 或其离线回归，专用身份已在 WSL 主机通过实际 TLS/订阅/getConfig 单次诊断，连接已关闭且未上报硬件状态；实板只完成网口 TCP 和最小 C 程序测试，Go MQTT、客户端版本与媒体联合验收仍待完成。

后续内存评估新增 --probe-hold 和监测工具，主机测试增至 22 项；Go 上板离线装载失败，板端 MQTT 认证仍未开始。详情见 [Go 内存验证](go-memory-verification-20261116.md)，主机实际 getConfig 与板卡结果继续分开记录。
