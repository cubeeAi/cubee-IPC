# 设备端架构

设备端包含两个 C 程序。`cubee-ipc` 管理平台连接、权限、媒体会话和本地存储，`cubee-media` 独占海思 MPP 采集与编解码。两者通过本机 Unix socket 交换完整帧和控制消息。当前目标为 Hi3516CV610 的 ARMv7 Linux musl。CB-CAM-001 的原监督服务已从应用 B 槽启动 MAIN 0.3.56，实测范围及限制见[C 主控复测](c-controller.md)。

```text
Cubee 平台 <── MQTT/TLS ──> cubee-ipc <── WSS / WebRTC ──> LiveKit SFU <──> Web / App
                               │
                    ┌──────────┴──────────┐
                    │                     │
            TF 卡录像与索引         Unix socket
                                          │
                                     cubee-media <── 板载检测模型
                                          │
                            摄像头、麦克风、扬声器、NPU
```

## 主控模块

各模块在自己的 `include/` 中声明公共 API，私有头文件随实现维护，源文件与单元测试由各自的 CMake 目标登记。编译入口见[主控 CMake](../controller/CMakeLists.txt)。

| 责任 | 模块 | 关键约束 |
| --- | --- | --- |
| 初始化与常驻调度 | [app](../controller/app/)、[config](../controller/config/)、[device](../controller/device/) | 解析本地配置，读安装清单和启动证据，只有常驻模式启动业务循环 |
| 设备协议与接单 | [protocol](../controller/protocol/)、[mqtt](../controller/mqtt/)、[control](../controller/control/) | 区分传输确认、业务接单和执行结果。按 `reqId` 与请求指纹重放，断线保留未确认回执 |
| 属性与设备接入 | [properties](../controller/properties/)、[media](../controller/media/) | 主线程提交许可与业务结果，设备工作线程执行属性变更。主控侧媒体模块负责子进程、套接字和采集租约 |
| 直播与音频控制 | [live](../controller/live/)、[audio](../controller/audio/) | 管理观看容量，复核听音、对讲身份和音轨 SID。对讲只播放当前授权参与者的输入 |
| 房间与传输 | [rtc/livekit](../controller/rtc/livekit/)、[rtc/webrtc](../controller/rtc/webrtc/) | 分别负责 LiveKit 信令和 PeerConnection、RTP、可靠数据通道 |
| 存储与录像 | [storage](../controller/storage/)、[recording](../controller/recording/) | 核验卡和目录，处理文件写入、事件窗口、时间索引、循环覆盖与恢复 |
| 回放、导出与上报 | [playback](../controller/playback/)、[export](../controller/export/)、[reports](../controller/reports/) | 回放按时钟发布帧，导出按授权清单发送文件，录像报告和封面上传另行排队 |

仓库根目录的 [media](../media/) 是独立媒体服务。它管理 VI、ISP、VPSS、VENC、音频输入输出和检测硬件。主控通过有界帧队列共享一次采集。直播结束只释放观看者持有的租约，录像可以继续。最后一个消费者退出后才能释放采集通道。

## 控制与观看

按 [AiBot #71 联调交接](https://github.com/cubeeAi/AiBot/issues/71#issuecomment-7190154267)，平台分别签发本次会话的短期凭据。主控校验命令顶层 `mediaConnection` 中的设备身份、房间、会话及过期时间，入房后再次比对实际身份。直播与回放共用一个观看槽，准备阶段也占用容量。直播在首帧提交成功后才报告完成。回放选片和播放状态经房间数据通道传送。

设备从 [LiveKit 官方 SDK](../THIRD_PARTY.md#armv7-c-主控) 编译 protobuf C 绑定及配套 nanopb，WebRTC 由裁剪后的 KVS C 核心提供。平台只下发授权，LiveKit 信令走 WSS。设备不会启用 AWS 信令或默认公共 STUN/TURN 服务。DTLS-SRTP 保护传输链路，当前未实现 E2EE。

本机帧按协议长度读取，配置上限为 2 MiB。视频以完整编码帧交付，关键帧携带解码参数，队列丢帧后等待可恢复点。直播直接转发编码视频。监听和对讲使用标准 Opus，媒体服务负责实际编解码与播放。Hi3516 的 TalkVQE 从实际播放通道取得同步参考，采集路径启用声学回声消除。主控从媒体能力位读取 `aec`，旧媒体未声明时仍为 false。回放 AAC 音轨经媒体服务的 `--playback-audio` 模式转为 Opus，该进程无需占用摄像头。

## 直播、回放与检测

[直播主控](../controller/live/publish.c)按录像主路和客户端编码能力选择视频源。主路为 1440p 时，手动选择 1080p 或需要独立编码的 1440p 会暂时释放检测资源。改用主路、较小的副路或结束直播时，主控解除暂停，保留原录像与检测策略。详见[画质规则](interfaces.md#直播画质控制)。

[回放读取器](../controller/playback/prepare.c)从已完成的录像中读取编码帧，沿用文件的分辨率。回放与直播共用观看名额，回放不申请实时视频编码器，也不调用直播的检测暂停接口。检测仍处理摄像头当前采集的画面。

## 持久化与可更换存储

- 板载文件系统保存控制日志、属性和维护状态。已有日志的持久许可与本次硬件自检结果分别记录。撤销摄像头或麦克风许可时先写日志，用户重新开启后按实际执行结果提交。
- 检测模型固定在 `/etc/cubee/models/recording-640.om`。TF 卡保存录像、时间索引和相关文件。应用、凭据、日志与模型的安装路径应独立于录像卡。
- 自动挂载按本机配置的 CID、分区几何和 FAT 卷号核验。观察线程与录像器共用 FAT32 启动检查，缺卡期间保留已提交的录像策略。插卡后先检查目录和容量，再尝试恢复录像。换卡不能沿用不匹配的自动挂载授权。
- 格式化作业使用单独的持久进度，先暂停写入并核验目标分区，完成后验证新卷并记录身份。掉电恢复只对已有新卷证据的作业继续核验，不能重复执行格式化。只读探针不会挂载、修复或格式化。
- 全时和事件录像互斥。写入器按 GOP 提交 fMP4 与索引，事件模式使用预录、延录和重触发窗口。导出通过独立数据房间校验清单摘要、接收者、卷号及录像范围，按浏览器反馈控制发送进度。
