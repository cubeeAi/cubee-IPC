# 后续开发入口

当前接续见 [2026-11-16 工作计划](work-plan-20261116.md) 与 [服务端交接](server-handoff-20261116.md)。摄像头建会已由平台交付按次观看合同，使用 startLive / startLiveSession / stopLive，不沿用早期“待设计”的状态。

## 骨架现状

- Go 使用固定 Paho MQTT v1.5.1，最低版本为 Go 1.24；go.mod / go.sum 与许可证已保留。
- MQTT 基础控制链路已实现并完成 17 项主机测试和 race 检查，见 [MQTT 验证记录](mqtt-verification-20261116.md)；LiveKit 构造函数仍返回 ErrNotImplemented。
- C 的 stub 和 hi3516 后端均返回 -ENOSYS；不存在真实采集、播放、AEC 或 Unix server。
- OpenIPC 目录仅含集成说明，没有上游检出、镜像构建包或刷机脚本。
- 2026-11-16 已安装固定版本开发工具，完成 C/Go 主机构建、ARMv7 交叉编译、go vet 和主机占位退出检查，见 [构建验证记录](build-verification-20261116.md)。之后已增加 MQTT 依赖和必要测试；尚未连接正式平台或部署。厂家系统的串口基线和用户 USB UVC 验证结果见 [板卡基线](board-baseline.md)。

## 建议接续顺序

1. 以板卡基线中已确认的 Linux 5.10.221、MPP V1.0.2.0 B051、128 MiB SPI NAND 和 32 MiB Linux / 96 MiB MMZ 布局为起点，获取配套工具链和 SDK；继续核对完整 PCB / SDK 版本、TF 设备及 MIC/AO/功放与 AEC 参考接线。
2. MQTT 已固定 Paho Go；继续评估并固定 LiveKit Go realtime SDK，核对 ARMv7、musl、编码帧入口与实际服务端协议。
3. MQTT 的 TLS、订阅确认、有界收发、getConfig 和拒绝回执已完成主机验证；接着做真实 TLS/getConfig 联调、真实属性执行器及持久幂等，按正式合同逐步接入观看。
4. 实现 internal/rtc：Token 入房、H.264/Opus 轨道、指定对讲者订阅、远端音频回送与 IDR 请求。
5. 实现 C/Go Unix bridge 和海思后端：先完整 H.264 帧，再麦克风与 Opus，最后下行播放和 AEC。
6. 先用受控的测试输入区分传输问题与硬件问题，再检查真实 720p/15 fps 视频与双向音频。
7. 基础链路稳定后再加入高分辨率录像、TF 行为和 OpenIPC 启动集成。

## 后续可使用的构建入口

```sh
source scripts/dev-env.sh
make build-go
make build-media
make build-go-arm
make build-media-arm CROSS_COMPILE=/absolute/path/to/arm-v01c02-linux-musleabi-
```

MQTT 已有协议边界、TLS、退出和队列验证；后续随真实执行器增加控制/重连/掉电恢复验证。媒体占位没有摄像头可用性或资源占用结论。

板端核对命令可从 uname -a、cat /proc/mtd、cat /proc/meminfo、ls /proc/umap 和实际媒体节点入手。不要在板型未知时调整分区、GPIO 或驱动。
