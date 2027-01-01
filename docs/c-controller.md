# ARMv7 C 主控的迁移与复测

## 当前可用范围

本板使用 Hi3516CV610、32 位 ARMv7 和 musl。C11 [主控](../controller/README.md)的常驻入口为 `cubee-ipc --config PATH --connect`。启动脚本负责监督服务与传入设备密钥，独立媒体进程仍然独占 MPP。设备安装清单、控制状态文件和录像目录沿用既有格式。

- [会话](../controller/app/session.c)负责 MQTT 的连接、重连、配置申请、可靠消息确认和遥测。属性、录像和存储维护各自处理状态与持久化。
- 启用检测时，观看端支持 H.265 且实际录像主路为 2560×1440 H.265，直播优先复用主路。否则回退标准档。仍可手选省流、标准、高清和超高清，切换副路会增加 MMZ 占用。
- 录像检测模型保存在板载 `/etc/cubee/models`，录像和事件索引随卡保存。卡的格式化不应触及模型。
- [回放](../controller/playback/)及[导出](../controller/export/)分别处理房间控制与文件交付。MQTT 仅负责申请、授权和回执。

## 编译

Linux 或 WSL2 需要 Bash、Git、Make、CMake 3.20+、Ninja、C11 工具链、Python 3.12+ 和 OpenSSL 命令行工具。初次构建通过 HTTPS 下载[固定依赖](../THIRD_PARTY.md#armv7-c-主控)至忽略目录 `third_party/`。后续检查完整提交和工作树状态。镜像的默认 CA 文件为 `/etc/ssl/certs/ca-certificates.crt`。生产环境需要匹配的可信 CA 和正确的系统时间。

```sh
make test-controller
source scripts/dev-env.sh
make build-controller-arm
```

已有完整开发环境可直接使用上述脚本。若只安装了配套交叉工具链，可以单独设置 `CROSS_COMPILE` 为含尾部连字符的绝对前缀，C 目标不调用 Go。主机输出位于 `build/controller-host/`，目标板输出位于 `build/controller-armv7/`。每个构建目录下的 `licenses/` 存放随程序分发的第三方声明。

[官方 C 绑定](https://github.com/livekit/client-sdk-esp32/tree/dcb6a57bf37f115f1f1a3082981aedc51cc350c5/components/livekit/protocol)与 SDK 内的 nanopb 一起编译，不需要 ESP-IDF。房间控制使用 LiveKit 信令，WebRTC 传输只编入 [KVS WebRTC C](https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c/tree/daa6be1ead78ab511218a772af4a4a2baa9e945c) 的本地传输组件。构建时在独立副本上修正 32 位回调长度为 `size_t`。不编入 AWS 云信令和凭据服务。设备只消费平台颁发的短时授权，ICE 服务来自核对身份后的入房响应。

## 隔离验证

`make test-controller` 覆盖系统启动证据、TLS MQTT、日志事务、准备期撤销和断线重投、WSS 分片、双端 WebRTC 回环、离线 SDP 和 CIPC 帧边界。ARM 模拟验证另需 `qemu-arm` 及配套 SDK sysroot，运行于 `build/controller-qemu/`。若模拟器不在 PATH，可指定 `QEMU_ARM=/绝对路径/qemu-arm`。

```sh
source scripts/dev-env.sh
make test-controller-arm
```

SFU 集成要求主机允许非特权用户及网络命名空间，提供 `unshare`、`ip`、Python 的 PyJWT 模块和显式指定的主机版 LiveKit Server。测试使用 [v1.14.1 Linux amd64 发布包](https://github.com/livekit/livekit/releases/tag/v1.14.1)，归档 SHA-256 为 `29343c0fec9fd0ef87e68fd339eb7aae4b8c9c22217db7b5695bb0290f91eb54`。已有对应服务器时直接传入路径。

```sh
export LIVEKIT_SERVER="$PWD/build/controller-sfu/livekit-server"
make test-controller-sfu
make test-controller-arm-sfu
```

隔离网络无默认路由。主机临时创建 MQTT 服务端、回环 TLS 证书、SFU 开发房间和模拟 Unix 媒体源。先拒绝错误房间和明文地址，再验证合法授权、持久接单、轨道 SID、提交至少八帧视频、完成回执及原请求重投。最后下发 stopLive，检查媒体资源回收后才收到停止终态，重读日志确认发件箱为空。两组分别使用 H.264 视频及 H.265 加标准 Opus 静音包。测试没有使用摄像头素材，也没有验证真实观看端解码、对讲和画质。测试服务的 Python 代码和开发端签发凭据均不进入设备程序。

## 诊断与实板证据

使用 TURN/TLS 前，确认固件在 `/etc/ssl/certs/ca-certificates.crt` 提供可读的系统 CA 集合。信令的 `ca_cert_file` 只配置 WSS，不能替代 KVS WebRTC 校验中继证书所用的系统路径。若镜像缺失该文件，在制备阶段安装与 WSS 同源且已验证的公共 CA 集合，保留已有系统信任设置。用中继域名校验完整证书链，并在实板阻断测试进程的 UDP 后验证媒体和控制通道。不要跳过证书校验。

运行 `make build-storage-probe-arm` 会另行生成板上只读诊断程序。部署路径使用 `build/armv7/cubee-ipc`，主机功能测试使用 `build/host/cubee-ipc`。原始 CMake 二进制保留在各架构构建目录，便于定位错误。离线检查可用 `--probe-rtc` 和 `--probe-boot`，配置检查默认不联网。

在 CB-CAM-001 上通过串口临时运行 C 主控，使用 C 端浏览器检查实际解码。以下为优化前的基线。默认直播实测 2560×1440，MMZ 总量 65,536 KiB，余量 10,076 KiB，NPU 接收计数在观看期间从 242 增至 290。主控当次 VmRSS 为 8,780 KiB。这个数属于 Linux，不能换算为 MMZ。

| 设备侧分配 | 实测占用（KiB） |
| --- | ---: |
| 4 块主路 YUV 帧 | 21,600 |
| 3 块分析帧 | 1,800 |
| 4 块 svp_npu | 14,392 |
| H.265 重建帧、码流和信息块 | 11,444 |
| 其余 VI、ISP、音频及运行时 | 6,224 |

主路帧池的历史最小空闲块数为 0。手动启用 720p 副路时实测余量一度只有 1,408 KiB，低于检测模块的 8,192 KiB 保护值。保持保护值和主路帧池块数，复用主路时没有第二路编码器的开销。以上为单次场景读数，不代表所有场景的峰值。

## SC4336P 的 MMZ 优化

本板物理内存 128 MiB，启动时给 Linux 与 MMZ 各分配 64 MiB。Linux 的 MemTotal 实测 58,236 KiB。程序常驻内存和硬件帧池分别核算。原始 NV21 每个像素需要一个字节的亮度，四个像素共用两个字节的色度。一帧 2560×1440 因而需要 5,529,600 字节。码率限制作用于编码结果，无法缩小送进编码器的原始画面。

[OpenIPC Waybeam 的 CV610 实现](https://github.com/OpenIPC/waybeam/blob/212fcf83d7091178c3fdc3f57d01b95e96bb28e9/src/cv610_pipeline.c#L269-L271)也使用四块帧缓冲。根据[海思调优指南](https://docs.hisilicon.com/projects/Hi3516CV610/main/samples/调试调优/MPP/性能╱带宽╱延时╱内存调优指南/性能╱带宽╱延时╱内存调优指南.html)和本板 B051 SDK，保留四块主路缓冲及超大帧重编，不开启与重编冲突的 VPSS 卷绕。

1. VPSS 通道 0 直连 VENC 的主路使用 `OT_COMPRESS_MODE_SEG_COMPACT`，池大小和通道格式同时切换。实板每块对齐到 3,740,416 字节，四块合计 14,612 KiB，节省 6,988 KiB。分析与封面仍按未压缩 NV21 读取。
2. 普通 P 帧编码启用重建帧与参考帧共用。主路 H.265 分配从 11,444 KiB 降至 7,784 KiB，再省 3,660 KiB。目标码率、帧率和超大帧上限保持原配置。

同时运行事件录像、检测和 1440p 直播时，实板 MMZ 从 10,076 KiB 增至 20,724 KiB。手动 1080p 优先满足副路，释放检测资源，原有录像策略和模型文件不变。回到 720p 时检测恢复，余量 12,816 KiB。以串口的 `/proc/umap/media-mem`、`/proc/umap/vb`、`/proc/umap/svp_npu` 以及浏览器接收分辨率、已解码帧数联合判断。单独收到控制回执不能证明播放已切换。

主机与 ARM 模拟器的 SFU 测试使用临时签发的测试身份，覆盖定向数据、媒体发布、切档和音轨订阅。实板测试需另看网页解码帧数、实际分辨率和串口检测计数。房间建立、命令成功和 SDK 接受帧均不能单独证明浏览器收到视频。

## MAIN 0.3.57 实板升级

CB-CAM-001 的应用 B 槽已安装主控和媒体程序，构建标识 `files-6773ab76e502e8aa`。两程序、安装清单及组件校验文件在板上核对通过。原监督服务重新拉起 MAIN，未重启整板。安装前的[硬件遮挡与首帧记录](vpss-cover-20261221.md)和[区域属性合同](interfaces.md#隐私遮挡与侦测区域)分别说明实测与协议范围。

安装后约 3 秒内 VENC 0 计数从 30 到 122，NPU 接收计数从 1 到 11。服务运行 104 秒时相同进程的计数分别为 3051 和 304。Cubee CLI 确认设备在线并上报 MAIN 0.3.57，两项区域遥测均为 `[]`。未设置用户选区。

0.3.56 的两个程序以 `.prev-c0356` 后缀保留在应用 `bin` 下，旧清单及升级前的 `control-state.json.properties` 保存在应用目录的 `rollback-0356/`。旧版不支持区域功能。若已配置遮挡，回退会失去保护，应先停用相机并确认隐私风险。回退需在停止 MAIN 后成套还原程序、清单和属性文件，不覆盖身份或控制日志。

## MAIN 0.3.56 实板升级

CB-CAM-001 的应用 B 槽使用构建标识 `files-c7ef192651c3abce`。本次只更新主控和安装清单。媒体程序、板载模型、录像策略及分区保持原样。重编译的 ARMv7 主控与实测候选逐字节一致，原监督服务已启动新版本，安装校验通过。

在升级前的实机对照中，启用事件录像和 AI，ego 连续五轮从设备列表进入直播，再从回看页选择同一条录像。以浏览器首次观察到可用视频帧计，直播中位数从 5.27 秒下降至 2.60 秒，回看入口至出画从 8.23 秒下降至 6.39 秒。回看包含列表加载和关播。停录时默认直播切至 720p，三轮中位数分别为 3.32 秒和 6.97 秒。样本仅反映当次设备和网络条件。

正式安装后，串口确认 1440p 主路发布成功，实时检测持续运算。观看端出现大量 RTP 丢包，直播间歇出画，回看未能稳定解码。临时使用 0.3.55 主控对照时也复现了 20 秒未出画。已恢复 0.3.56，丢包所在链路尚未定位。下表的四档测试属于上一版。

## MAIN 0.3.55 实板验收

在 CB-CAM-001 上更新 `ubi1:app_b` 中的主控和配套媒体服务，使用原监督服务启动。安装清单为 `files-d0c9250d5d94508f`。删除原项目的 Go 源码和模块文件后重新交叉编译，两个组件的 SHA-256 及安装清单均与板上版本一致。没有更改内核、根文件系统镜像或分区布局。

| 实测场景 | 剩余 MMZ（KiB） | 实时检测 |
| --- | ---: | --- |
| 2560×1440 主路 | 20,724 | 保持，主控当次 VmRSS 为 9,388 KiB |
| 640×360 副路 | 17,852 | 保持 |
| 1280×720 副路 | 12,816 | 保持 |
| 1920×1080 直播副路 | 18,472 | 暂停检测后的读数 |
| 回放 2560×1440 事件录像 | 20,724 | 保持，检测实时画面 |

表中直播使用 H.265。若客户端仅支持 H.264，手动选择 1440p 需要独立编码，也会暂停检测。回放直接读取已编码的录像，不受这一选档规则影响。

- 串口和浏览器共同验证了默认主路、360p、720p、1080p、1440p、1080p 和关播。各次切换后均解码超过 30 帧，且本地抓图的 JPEG 标记与 PTS 有效。两次退出 1080p 分别通过切回主路和关播，NPU 都恢复运算。关播后连续两个 30 秒窗口各完成 90 次检测。手动 1080p 期间不会产生依赖 AI 检测的新事件。
- 初始画面实测为 2560×1440，网页画质按钮仍显示“标准”。核对实际分辨率时使用视频元素尺寸和接收统计。选档显示属于观看端，本仓库没有修改观看端代码。
- 测试时临时程序曾占用 `/run` 的内存。切回 720p 后 Linux 可用内存仅 16,316 KiB，低于模型首次装载的 18 MiB 门槛。移除闲置测试程序再走相同路径，实测可用 26,456 KiB，NPU 计数递增。MMZ 和 Linux 的保护值均保留。
- [数据通道补丁](../controller/patches/webrtc-data-channel.patch)分开可靠流和有损流的 SCTP 发送参数，控制包保持有序。等待同一条流的 DCEP 确认再发送状态，兼容 [RFC 8832](https://www.rfc-editor.org/rfc/rfc8832.html#section-5.2) 的单字节 ACK 和 Pion 补三个零的 ACK。回环测试直接检查传给 SCTP 的发送选项。
- 在串口日志里，回放发布音视频轨道后、退出前能看到两个不同统计窗口各完成 90 次实时检测，均为 `model=1`、`late=0`、`backpressure=0`。四次回放期间没有出现 `recording detection paused`。回放本身不会开启未启用的检测。
- 正式版通过 C 端连续四次从主页进入回放，均解码出 2560×1440 画面。从选择事件到观察到至少 30 帧约 9.3 至 12.3 秒，包含建房和缓冲时间。实测覆盖本版新录事件和历史片段，直播与回放均收到音频。串口检查最近四次封面上报均成功，三次并发抓图未增加检测错误计数。
- 主机、ASan、ARMv7 QEMU 各通过 21 项测试，主机和 ARMv7 的隔离 SFU 验证覆盖定向数据、后建轨及接收 Opus。未在本轮执行断电冷启动、实卡格式化或换卡、真人双向对讲与 AEC、大文件导出及长期压力测试。

验收后已删除本轮试运行文件、旧程序及历史备份，复核在用 B 槽可用 30,376 KiB。板载模型 `/etc/cubee/models/recording-640.om` 为 7,547,906 字节。当前版本仍使用原设备身份、控制状态和 TF 录像目录。
