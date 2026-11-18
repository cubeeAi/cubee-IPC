# 第三方组件

当前 Go 依赖版本固定在 go.mod / go.sum，开发工具来源和校验见 [构建记录](docs/build-verification-20261116.md)。

| 组件 | 固定版本 | 来源 | 许可原文/声明 |
| --- | --- | --- | --- |
| Eclipse Paho MQTT Go | v1.5.1 | [上游固定版本](https://github.com/eclipse-paho/paho.mqtt.golang/tree/v1.5.1) | [EPL-2.0 / EDL-1.0 原文](licenses/paho-mqtt-golang-LICENSE.txt)、[NOTICE](licenses/paho-mqtt-golang-NOTICE.md.txt) |
| Gorilla WebSocket | v1.5.4-0.20250319132907-e064f32e3674 | go.mod / go.sum | licenses/go-modules/github.com__gorilla__websocket_v1.5.4-0.20250319132907-e064f32e3674/ |
| golang.org/x/net | v0.59.0 | go.mod / go.sum | licenses/go-modules/golang.org__x__net_v0.59.0/ |
| golang.org/x/sync | v0.23.0 | go.mod / go.sum | licenses/go-modules/golang.org__x__sync_v0.23.0/ |
| LiveKit server-sdk-go/v2 | v2.19.0 | https://github.com/livekit/server-sdk-go/tree/v2.19.0 | licenses/go-modules/github.com__livekit__server-sdk-go__v2_v2.19.0/ |
| Pion WebRTC v4 | v4.2.19 | https://github.com/pion/webrtc/tree/v4.2.19 | licenses/go-modules/github.com__pion__webrtc__v4_v4.2.19/ |
| Go 工具链与标准库 | go1.27.4 | [Go 官方下载](https://go.dev/dl/) | [BSD 原文](licenses/Go-LICENSE.txt) |

许可证和 NOTICE 原样保留，分发应用时须一并保留相应声明。虽然 Paho 引入 WebSocket 依赖，本工程 MQTT 入口只启用经过证书校验的 TCP/TLS。

厂商 SDK、MPP 库、驱动和交叉工具链不纳入源码交付；已观察到驱动的 Proprietary 声明，未替换或删除厂商声明，未接受额外 EULA。来源、实际使用范围和恢复资料见 [SDK 索引](docs/sdk-recovery-index.md)。

新增直播程序实际链接的 78 个 Go 模块及 101 份原始许可/NOTICE 记录在 [清单](licenses/go-modules/manifest.json)。文件从固定版本模块缓存原样复制，未删除声明；校验由 go.sum 保留。早期根目录的旧版 Paho 间接依赖许可证继续保留作为历史资料，当前实际版本以上表及模块清单为准。

MPP 构建使用匹配 SDK 的 sample_common_vi.c、sample_common_isp.c、sample_common_sys.c 与原 MPP 静态库，源码及库仍位于忽略的 SDK 目录，按原有声明使用。未删除/修改其厂商版权，未重新分发完整 SDK 或替用户接受许可；对外分发实际含厂商库的产物前仍需核对其适用条款。本轮为用户本地开发板验证。

## 标准 Opus（0.2.0 候选）

音频使用 [Xiph Opus 1.5.2](https://opus-codec.org/release/stable/2024/04/12/libopus-1_5_2.html)，官方归档 SHA-256 为 65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1。来源 https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz；BSD-3-Clause 版权/免责与免版税专利许可入口原样保留于 [COPYING](licenses/opus-1.5.2-COPYING.txt)。真实 C 媒体 install 同时安装这份材料。没有使用版本标成 unknown 的厂家私有 Opus 流封装，不修改或替用户接受额外许可。

scripts/build-audio-opus.py 校验官方包，源码保留在忽略目录 third_party/opus-1.5.2，主机/ARM 输出隔离于 build/audio-opus，固定点、单声道、静态链接，编解码在 C 完成。生成清单记录实际库摘要。构建脚本及配置进入源码，下载包、完整 SDK/工具链和二进制不提交。

## fMP4 录像封装（0.3.0）

录像使用 MIT 许可的 [mediacommon v2.10.0](https://github.com/bluenviron/mediacommon/tree/059ab2e28705f0c8cac17465bf969ee39d9ba73d)（完整提交 059ab2e28705f0c8cac17465bf969ee39d9ba73d）和其固定间接依赖 [go-mp4 v1.7.4](https://github.com/abema/go-mp4/tree/v1.7.4)。go.mod/go.sum 固定版本和模块摘要，完整来源与原版 MIT LICENSE 已加入 [许可清单](licenses/go-modules/manifest.json)。测试中的 SPS/PPS 短样例来自该固定 mediacommon 的 fMP4 测试，同样保留其原始许可；人工切片不作为真实可播放视频素材提交。未引入 Majestic 专有录像二进制。

主机解码验证单独使用 FFmpeg 7.1.1 官方提交 db69d06eeeab4f46da15030a80d539efb4503ca8，源码归档 SHA-256 173ba614d8636491106cba08d79db469b5dee4b479388bc4fbcead8ca1fb79b1，原始许可保留在忽略的验证源码目录。构建仅启用本地文件解析与 H.264 解码，无网络；不链接到产品、不安装到板卡、不分发验证工具。构建配置和实际工具摘要记录于 build/recording-write-20261117/verifier/manifest.json。

## 本轮录像属性适配依赖

- IANA 归档来自固定 Go 1.27.4 的 `lib/time/zoneinfo.zip`，设备副本为 `internal/device/tzdata/zoneinfo.zip`，SHA-256：`b2d18a7c8fa8142097a48c99609fb3c92db5ee98bc740294e57eab8ae9f94779`。原版 BSD 许可位于 `licenses/go-tzdata-LICENSE`；不包含完整工具链。
- AAC 使用原有配套 Hi3516CV610 MPP V1.0.2.0 B051 SDK 的公开 `ss_aacenc_*`、`libaac_enc.a` 和 `libaac_comm.a`。厂家 V1.2 / 20261030 SDK 来源、原包摘要及版本见 `docs/sdk-recovery-index.md`。原头文件保留 Shenshu Tech. 声明；SDK 库不纳入源码交付，本轮没有替用户接受新 EULA。
- OSD/JPEG 使用同一 SDK 的 MPI Region、VPSS、VENC，不引入额外厂商云或来源不明的媒体二进制。

## Hi3516CV610 录像目标检测（0.3.5）

开发板使用 iTOP 配套 B051 SDK 的 `svp_acl`、`protobuf-c` 及其原始声明。模型取自厂家资料包 `07_NPU开发配套资料/01_测试例程/02_目标检测/yolo.zip` 内的 `yolo/model/yolov8_cpu_original.om`，固定 7,547,906 字节，SHA-256 为 `70b787fbaaaea957e8412818d39c501cb7b429cfbae62f2e3a8518d145fb5e5d`。权重、原厂 SDK 与库不纳入源码仓库。厂家示例可在本地核验，商业分发这些权重与库仍需核对各自授权。[静态验证与模型来源](docs/detection-static-test-20261118.md)

## OSD 离线素材生成（2026-11-18）

- 用户交付的 `assets/osd/CubeeIPC_OSD_Editable_v2.svg` 原样保留，来源、摘要及版式见 [OSD 实现](docs/osd-implementation-20261118.md)。不提交参考场景照片。
- 开发机生成使用已安装的 librsvg 2.61.3（Ubuntu `2.61.3+dfsg-3ubuntu0.1`，LGPL-2.0-or-later（依已安装 Ubuntu 包声明））、Cairo 1.18.4（Ubuntu `1.18.4-3`，LGPL-2.1 / MPL-1.1）和 DejaVu fonts 2.37（Ubuntu `2.37-8build1`）。生成器固定库版本、字体文件 SHA-256 与独立字体配置；这些动态库不链接进 ARM 固件，不自动下载或安装。
- 原 SVG 列出的 DejaVu Sans 用于品牌和受限时间字模，派生素材随固件保留 [原版字体版权及许可](licenses/dejavu-fonts-copyright.txt)，CMake 安装至 `share/licenses/dejavu-fonts/`。字体二进制不提交或安装到设备，生成数组只存在构建目录。

## 录像回放 AAC 解码

AAC 使用 FFmpeg 6.1.2 的 `aac_fixed` 定点解码器，静态链接 libavcodec 和 libavutil，配置为 LGPL 2.1 或更高版本。源码包 SHA-256 为 `3b624649725ecdc565c903ca6643d41f33bd49239922e45c9b1442c63dca4e38`。开发机使用 `bash scripts/build-playback-aac.sh armv7` 构建，`make build-media-arm` 用本仓库媒体源码和生成的静态库重新链接。构建目录保留库和可重链接目标文件。[原始源码包](https://ffmpeg.org/releases/ffmpeg-6.1.2.tar.xz) · [许可证](licenses/ffmpeg-6.1.2-LGPL-2.1.txt)
