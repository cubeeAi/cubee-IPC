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

新增直播程序实际链接的 76 个 Go 模块及 99 份原始许可/NOTICE 记录在 [清单](licenses/go-modules/manifest.json)。文件从固定版本模块缓存原样复制，未删除声明；校验由 go.sum 保留。早期根目录的旧版 Paho 间接依赖许可证继续保留作为历史资料，当前实际版本以上表及模块清单为准。

MPP 构建使用匹配 SDK 的 sample_common_vi.c、sample_common_isp.c、sample_common_sys.c 与原 MPP 静态库，源码及库仍位于忽略的 SDK 目录，按原有声明使用。未删除/修改其厂商版权，未重新分发完整 SDK 或替用户接受许可；对外分发实际含厂商库的产物前仍需核对其适用条款。本轮为用户本地开发板验证。
