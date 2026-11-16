# 架构

```text
SC4336P -> VI/ISP/VPSS/VENC -> 完整 H.264 帧 -> C/Go Unix bridge
麦克风 -> VQE/AEC -> Opus 编码 ----------------> bridge
bridge -> Go LiveKit 客户端 -> 自有 LiveKit SFU -> Web/App
App 对讲 -> LiveKit -> Go -> bridge -> Opus 解码 -> AO/扬声器
                                                  -> AEC 播放参考

Go Cubee MQTT 适配 -> Cubee 设备认证、控制、状态和会话协调
```

视频通路已在实板和手机 App 验证；图中的麦克风、Opus 下行播放及 AEC 为后续设计，尚未接通。

C 层管理硬件和编码，Go 层传输已经编码的媒体。视频不经过软件解码/重编码；不在 C 层嵌入 Go runtime 或让网络回调直接操作 SDK。

本地通信使用 Unix stream socket，帧按长度读取，单帧上限 2 MiB。当前真实视频限制为 512 KiB 完整 AU，单订阅者一帧队列、溢出等待 IDR、写入超时与子进程退出已实现；音频队列及播放时钟策略仍待接入。

已固定官方 LiveKit server-sdk-go/v2 v2.19.0/Pion，完成平台 Token 入房、预编码 H.264 发布及关键帧反馈。Opus 发布、授权发话者订阅和下行播放仍未实现，按下一阶段逐项验收。

MQTT 适配遵循正式 [服务端交接](server-handoff-20261116.md)：平台按次下发 startLive，设备预留容量并 ACCEPTED，再用 startLiveSession 获取本次房间凭据；入房/发布/首帧准备后才 DONE。每次观看独立 sessionId、房间和媒体连接，首路容量为 1，准备态占容量。自动触发 AI 语音会话不属于监控启动流程。

网络端点只来自显式配置，样例使用不可用的 example.invalid 域名。不会内置厂商云或默认公共 STUN/TURN。通过自有 LiveKit 的 DTLS-SRTP 属于传输加密；尚未实现 E2EE，不宣称 SFU 无法接触媒体。

Flash 负责基础系统与恢复；TF 可用于应用和录像，两类数据分开管理。程序依赖 TF 时需要明确无卡行为。存储部署、认证和文件权限需要在实际启动方案中实现。
