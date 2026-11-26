# 架构

```text
SC4336P -> VI/ISP/VPSS/VENC -> 完整 H.264 帧 -> C/Go Unix bridge
麦克风 -> VQE/AEC -> Opus 编码 ----------------> bridge
bridge -> Go LiveKit 客户端 -> 自有 LiveKit SFU -> Web/App
App 对讲 -> LiveKit -> Go -> bridge -> Opus 解码 -> AO/扬声器
                                                  -> AEC 播放参考

Go Cubee MQTT 适配 -> Cubee 设备认证、控制、状态和会话协调
```

视频通路已在实板和手机 App 验证。0.2.0 已接入并部署图中的麦克风/标准 Opus/下行 AO 路径，已观察到实际 AI/AO 并行及退出回收，声学效果尚待现场验收；AEC 算法尚未实现，保留实际 AO 参考入口并报告 aec=false。

C 层管理硬件和编码，Go 层传输已经编码的媒体。视频不经过软件解码/重编码；不在 C 层嵌入 Go runtime 或让网络回调直接操作 SDK。

本地通信使用 Unix stream socket，帧按长度读取，单帧上限 2 MiB。当前真实视频限制为 512 KiB 完整 AU，单订阅者一帧队列、溢出等待 IDR、写入超时与子进程退出已实现；音频走同进程独立 .audio 端点，C 管理共享时钟与 AI/AO、标准 Opus，Go 用有限代际队列和八包重排，详见接口音频扩展。

已固定官方 LiveKit server-sdk-go/v2 v2.19.0/Pion，完成平台 Token 入房、预编码 H.264 发布及关键帧反馈。候选新增受 #65 控制的 Opus 发布及精确 viewer/SID 订阅，媒体执行仍由 C 独占；功能需配套部署与真实双向验收。

按 [AiBot #71 联调交接](https://github.com/cubeeAi/AiBot/issues/71#issuecomment-7190154267)，Core 建会时分别签发双方的短期入房凭据。固件从启动命令顶层的 mediaConnection 校验本次授权，接纳后直接加入对应房间。直播首帧交给 SDK 后回 DONE。回放通过独立控制通道报告选片和媒体状态。每次观看独立 sessionId、房间和媒体连接，首路容量为 1，准备态占容量。自动触发 AI 语音会话不属于监控启动流程。

网络端点只来自显式配置，样例使用不可用的 example.invalid 域名。不会内置厂商云或默认公共 STUN/TURN。通过自有 LiveKit 的 DTLS-SRTP 属于传输加密；尚未实现 E2EE，不宣称 SFU 无法接触媒体。

Flash 负责基础系统与恢复；用户已指定 TF 专用于录像，现已准备为 FAT32、以 noexec 挂载并设置 root 私有文件权限，应用仍按现有 NAND 安装方案运行。TF 已运行全时视频写入与循环覆盖；持久自动挂载、远程认证与回放仍按后续步骤实现。

## TF 录像与后续回看

0.3.0 已部署固定 Viewer/Recorder 引用和独立有界队列，观看结束释放自身引用，最后一个引用才停止唯一 C/MPP 通道。全时视频写入、时间索引和最早淘汰已通过本轮真实 TF 闭环，观看并行及退出不断录的实板组合验收仍待执行。全时/事件是互斥单枚举，事件检测、预录/延录、AAC 和远程回放仍是后续实现；模式与平台合同边界见 [设计](recording-design-20261117.md)。

## 全时录像部署进展（2026-11-17）

MAIN 0.3.0 已实现共享采集消费者、H.264 fMP4 写入、持久时间索引、本地分页/定位、最旧已完成文件循环回收和提交边界恢复，主机竞态、静态检查及 ARM 构建通过；已部署 0.3.0，真实 TF 全时写入、小配额最旧回收、时间定位及完整/分片解码均通过，正常参数持续录像。旧配置不自动开启录像，事件模式/AAC/远程回放没有伪支持。配置、内存/目录预算、故障与平台合同边界见 [实施记录](recording-implementation-20261117.md)。
