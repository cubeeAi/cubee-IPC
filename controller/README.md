# C 主控模块

`controller/` 面向 ARMv7 Linux。模块按设备职责划分。对外接口放在模块自己的 `include/`，实现和内部头文件由该模块的 CMake 目标管理。主机、交叉编译、串口诊断及当前迁移范围见[复测说明](../docs/c-controller.md)。

## 代码入口

| 要改的行为 | 模块和入口 | 责任边界 |
| --- | --- | --- |
| 命令行、读取配置与诊断 | [app](app/) 的 [main.c](app/main.c)、[config_probe.c](app/config_probe.c) | [常驻会话](app/session.c)、[命令分发](app/dispatch.c)、[遥测](app/telemetry.c)和独立诊断 |
| 设备配置与权限 | [config](config/) 和 [properties](properties/) | 配置校验、相机与麦克风许可、设置持久化和热插拔恢复 |
| 说话和听音 | [audio](audio/) | 对讲许可、说话者校验与音轨订阅，硬件播放由媒体服务负责 |
| 本地片段与检测 | [recording](recording/) | 处理检测策略，保存事件、MP4、时间索引和待上报记录 |
| 卡与文件系统 | [storage](storage/) | TF 卡识别、挂载、介质一致性检查和格式化 |
| 历史媒体 | [playback](playback/) 和 [export](export/) | 回放控制与输出、授权导出会话和文件传输 |
| 事件报告 | [reports](reports/) | 上报队列、封面上传授权及结果回执 |
| 启动证据 | [device](device/) 的 [boot.c](device/boot.c) | 从 Linux 读取启动标识和复位证据 |
| 平台主题、版本、字段及请求指纹 | [protocol](protocol/) 的 [cubee_message.h](protocol/include/cubee_message.h)、[command.c](protocol/command.c) | 核对消息及操作身份，定义正文借用边界 |
| TLS 连接、报文号、订阅、PUBACK | [mqtt](mqtt/) 的 [client.c](mqtt/client.c) | 只传递设备主题的消息，连接层不操作摄像头或磁盘 |
| 业务接单、重放和重启恢复 | [control](control/) 的 [journal.c](control/journal.c)、[journal_store.c](control/journal_store.c) | 状态迁移与落盘分开，发送方取出待发字节，确认成功后出队 |
| 直播授权、启停和资源回收 | [live](live/) 的 [view.c](live/view.c)、[admission.c](live/admission.c)、[publish.c](live/publish.c) | 控制线程管理观看槽和日志，工作线程管理取流及房间 |
| 读取编码帧、请求关键帧、队列 | [media](media/) 的 [source.c](media/source.c)、[video.c](media/video.c) | 消费 Unix socket。MPP 硬件归仓库根目录的 [media 服务](../media/) 独占 |
| 入房、建轨、网络和媒体发送 | [rtc](rtc/) 的 [livekit](rtc/livekit/) 和 [webrtc](rtc/webrtc/) | 前者处理房间、信令和轨道回执，后者适配 PeerConnection、RTP 和数据通道 |
| 第三方裁剪和 ARM 适配 | [cmake](cmake/) 和 [patches](patches/) | 只在构建副本应用补丁，保留上游检出和许可 |

## 依赖方向

下图的箭头从调用方指向所依赖的模块。控制消息沿业务路径传递，媒体帧不经过 MQTT。诊断程序按运行模式使用部分模块。常驻模式由应用层组装会话、设置、录像和报告模块。

```mermaid
flowchart TD
    App["app 服务与诊断"] --> Device["device 启动信息"]
    App --> MQTT["mqtt 设备连接"]
    App --> RTC["rtc/livekit 房间与信令"]
    Test["tests/integration 跨模块测试"] --> MQTT
    App --> Live
    App --> Properties["properties 设备设置"]
    App --> Reports["reports 录像报告"]
    App --> Export["export 下载"]
    Properties --> Recording["recording 录像与检测"]
    Recording --> Storage["storage 介质"]
    Live --> Playback["playback 回看"]
    Live --> Audio["audio 语音控制"]
    Test --> Live["live 观看协调"]
    Test --> RTC
    Live --> Control["control 接单与恢复"]
    Live --> Source["media 本机取流"]
    Live --> RTC
    Control --> Protocol["protocol 平台合同"]
    MQTT --> Protocol
    Live --> Protocol
    RTC --> Peer["rtc/webrtc 发布端"]
    RTC --> Video["media 帧校验"]
    Peer --> Video
    Source --> Video
```

- [顶层 CMake](CMakeLists.txt) 配置工具链约束和模块顺序。每个模块在自己的 `CMakeLists.txt` 显式列出源文件、公开头目录、内部编译选项和测试。公共头引用的依赖通过 `PUBLIC` 传递，其余实现依赖为 `PRIVATE`。
- `control` 与 `mqtt` 各自依赖平台消息定义。控制日志只有一条待确认的出站结果。收到对应的传输确认后才移除队头，断线时保留原始结果。开始直播必须等接单回执送达，首帧提交成功后才可报告完成。
- `live` 持有单一观看槽。媒体读取线程按档位复用主码流或排空副路，发布工作者独占房间，控制线程独占日志。关播先请求取消，等工作线程退出并回收资源之后才释放槽位。主录像与检测仍由现有媒体链路管理。
- `rtc/include` 只公开房间、授权检查和全局初始化接口。`rtc/internal` 留给房间和发布端适配，官方 protobuf 结构及 KVS 的头文件不传给观看业务。只有 RTC 自身的白盒测试额外取得内部头路径。
- [LiveKit 消息转换](rtc/livekit/messages.c)负责 protobuf 编解码、ICE 列表展开和数据包封装。[WebRTC 适配](rtc/webrtc/publisher.c)只通过[内部 C 接口](rtc/internal/peer.h)接收普通数据，单独构建 `cubee_publisher` 无需编译 curl 或 LiveKit 协议。应答由房间层解码一次，同步传递给发布端。
- 直播、回放的发布连接先发送 Offer，再把 WebRTC 核心产生的本地候选逐条通过 LiveKit Trickle 发出。回调只复制候选，信令线程负责发送。主机、STUN 与 TURN 候选共用原收集窗口，建轨仍须确认传输、数据通道和媒体轨道均已就绪。对讲订阅连接继续在 Answer 中返回完整候选。
- [回放预热](playback/player.c)只建立控制通道。在观看者刚加入房间时，收到状态查询并不能确认对方已收到能力快照。即使设备已看到观看者 ACTIVE，浏览器也可能尚未识别发布方。名册更新和定时补发共用四次预算。收到选片操作后不再补发空窗口状态。
- 首次播放录像时，读者在提交首个关键帧后最多等待 250 毫秒再读取后续帧。窗口内收到 PLI 时只补发一次原始关键帧，音视频发送时钟同步顺延。后续拖动、恢复播放和正常播放期间的丢帧恢复沿用原有流程。
- 新业务按实际入口增加独立模块。录像写入与直播使用同一帧格式，回放通过同一房间接口发布文件中的媒体。业务实现不应放入 MQTT 报文解析器、RTC 回调或硬件驱动。

## 如何做局部验证

先在仓库根目录运行一次 `make build-controller`。模块单测放在模块内的 `tests/`。同时涉及多个模块或进程的测试放在 [tests/integration](tests/integration/)。

```sh
cmake --build build/controller-host --target cubee-journal-test cubee-view-test
ctest --test-dir build/controller-host -R 'controller-(journal|view)$' --output-on-failure

cmake --build build/controller-host --target cubee_publisher
cmake --build build/controller-host --target cubee-video-test
ctest --test-dir build/controller-host -R 'controller-video$' --output-on-failure
```

涉及 MQTT、RTC 或协议变化时，按[复测说明](../docs/c-controller.md#隔离验证)执行主机与 ARM 模拟器测试。隔离 SFU 用例使用实际 MQTT 线报文和官方 LiveKit Server，覆盖错误授权、正式开播、重复下发及停止后的回执。

## 参考项目

| 项目 | 核对过的组织方式 | 本项目采用的部分 |
| --- | --- | --- |
| [OpenIPC Divinus](https://github.com/OpenIPC/divinus/tree/master/src) | 在 `src` 下独立组织 `hal`、`fmt`、`rtsp`，应用层也保留若干直接配对的 C 文件和头文件 | 保持硬件与上层传输隔离，本项目已通过独立媒体进程管理硬件 |
| [LiveKit ESP32 SDK](https://github.com/livekit/client-sdk-esp32/blob/dcb6a57bf37f115f1f1a3082981aedc51cc350c5/components/livekit/CMakeLists.txt) | `include` 对外公开，`core`、`protocol` 与底层库依赖保留在组件内 | 通过 CMake 限制内部头文件可见性 |
| [KVS WebRTC C](https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c/blob/daa6be1ead78ab511218a772af4a4a2baa9e945c/CMakeLists.txt#L576-L640) | WebRTC 核心和云信令分别建库 | 只编译所需的 WebRTC 传输，LiveKit 房间和信令单独维护 |
| [Eclipse Mosquitto](https://github.com/eclipse-mosquitto/mosquitto/blob/master/CMakeLists.txt) | 分开组织库、命令行客户端、应用和测试 | 诊断入口与传输库分离，跨模块测试单独构建 |
