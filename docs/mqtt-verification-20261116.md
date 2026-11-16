# 2026-11-16 MQTT 基础实现与主机验证

依据完整包 downloads/cubee-ipc-firmware-kit-20261116-66ad9641/，固定提交 66ad964118c671d4c1d386d136755c88c8ba6f02。已按顺序读取根 README、固件开发指南、IPC/MQTT 合同、完整 TSL 和 demo 说明，并核对 versionInfo 补充规则。包内 Python 依赖、demo 和离线回归均未运行；服务端的 66/66 不计为本轮结果。

## 已实现

- MQTT 3.1.1 传输，固定 Paho Go v1.5.1；TLS 1.2+ 校验证书链和主机名，仅接受显式 TLS URL。ClientId = Username = deviceId，设备密钥只读指定环境变量。
- Keep Alive 40 秒。等待 cmd 和 resp 均获得 QoS 1 SUBACK 后才就绪；订阅失败或认证拒绝不会伪报成功。
- 单次连接/订阅预算 15 秒，拨号/TLS 预算 10 秒，写入/发布预算 5 秒。上下文取消关闭底层 socket，退出不等待网络无限恢复。
- 首次连接随机 0～30 秒；失败窗口 2/4/8/16/32/64/120 秒，每次在后半段随机等待。只有连接就绪且稳定满 120 秒才重置退避。单个运行循环管理重连；认证拒绝停止重试。
- getConfig 同时最多一项，按 reqId 和 type 关联，校验设备、产品及协议版本。每项最多三次发送、响应等待间隔 5 秒，重试保留完整报文、reqId 和原时间；匹配成功响应后应用 telemetryIntervalSec。缺省 60 秒，本机接受 1～86400 秒的配置预算。
- 秒级时间戳接受 JSON 整数和历史十进制字符串，拒绝小数、指数、负数、超范围和毫秒误用；业务身份按字符串保留。
- versionInfo 使用实际安装清单、Linux /proc/sys/kernel/random/boot_id 与实际 UTC 报告时间生成，QoS 1 发布。首包随机 0～60 秒，此后按基准周期的 80%～120% 随机报告版本快照。
- 没有真实普通属性采集器，因此当前仅上报完整 versionInfo，不发送空的 QoS 0 心跳，也不虚构摄像、电量、RSSI、存储或 CPU/MMZ 属性。今后接入实际属性时再补变化增量逻辑；当前没有可执行的属性变化来源。
- 可解析的下行控制返回 ok=false / UNSUPPORTED；非对象 payload 返回 BAD_PAYLOAD。不会对缺失执行器的动作 ACCEPTED/DONE，不执行 startLive、stopLive、writeProperty、formatStorage、reboot 或 OTA，也不领取媒体凭据。
- 最近 128 条拒绝回执在内存中去重，重复 reqId 复用原回执字节。可靠待发报告上限 16 条/64 KiB；同一进程重连时沿用原字节重发。本机保留预算为 24 小时，重连/发送前发现过期即停止控制，不覆盖已有记录。此阶段没有硬件动作或成功接单，尚未实现跨掉电持久执行记录，接入真实动作前必须补齐。

## 收发与输入上限

| 范围 | 本机预算/策略 |
| --- | --- |
| 单个 MQTT 应用 payload | 16 KiB |
| 入站 Remaining Length | 16 KiB + 1024 字节协议余量；在库分配 payload 前拦截 |
| 应用收件队列 | 默认 8 条，可配置 1～64 条 |
| 收件溢出或非法保留消息 | 关闭连接；未接纳报文不发 PUBACK，交由 Broker 重投 |
| 发布在途额度 | 最多 4 条；QoS 1 等 PUBACK 后释放 |
| 普通离线采样 | 不建立积压队列 |
| 可靠待发 | 16 条、64 KiB、24 小时本机保留预算；过期停止控制，不覆盖旧报告 |
| 安装清单 / 配置 / 自定义 CA 文件 | 16 KiB / 64 KiB / 256 KiB |

Paho 的 SetMessageChannelDepth 在该版本已废弃，不能当作队列边界；应用自行实现有界收件。该版本没有入站长度上限选项，增加 net.Conn 包装，在交出 Remaining Length 之前拦截超长包。以上是应用限额，未把它们当作进程总内存实测。

## 使用入口与真实清单

默认运行只加载配置；显式 --connect 才进入正式控制循环。另有 --probe-mqtt 单次诊断入口，预算 30 秒，验证 TLS、cmd/resp 订阅和匹配的 getConfig 后关闭连接；不发送 versionInfo、普通属性或媒体，不要求安装清单，与 --connect 互斥：

```bash
source scripts/dev-env.sh
make build-go
./build/host/cubee-ipc --config configs/device.example.json
# 配置和实际清单准备齐备后，才使用：
./build/host/cubee-ipc --config configs/local-device.json --connect
```

本轮没有执行最后一条实际连接命令。主机平台测试与板卡联调分别记录；板卡联调须使用 ARM 产物及板卡实际安装清单。正式联调配置应显式设置 mqtt.broker、mqtt.secret_env、installed_inventory_file；系统没有所需信任根时配置 mqtt.ca_cert_file，不提供跳过 TLS 校验的选项。密钥通过配置指向的环境变量提供，不放命令行或样例。

configs/installed-inventory.example.json 故意留空并会被拒绝。实际文件必须由安装/发布记录提供 hardware（model 必填，revision/chipModel 可选）及全部已安装受管模块的 modules；每项含 moduleCode、artifactType、实际 SemVer version，可选真实 buildId 和实际产物 sha256。身份组合不得重复，拒绝未知字段、无效版本和演示空值。该文件是可信安装元数据来源，不是目标配置；不能为了连通测试编造版本或摘要。

当前尚未从实板生成这份清单。没有实现 OTA，也不使用这一路径宣称 OTA 版本确认通过。LiveKit 配置字段保留为后续接口，控制循环不读取旧手动 Token 来启动观看。

## 本轮实际验证

离线测试在 WSL 主机完成，使用虚构身份、自建 loopback TLS 和模拟控制消息；后续使用专用真实身份的主机结果单独列在下节：

| 检查 | 结果 |
| --- | --- |
| go test -race -count=1 -v ./... -timeout 45s | 初版 17 项；加入单次诊断后 19 项通过，race 检查通过 |
| go vet ./... | 通过 |
| go mod verify | 所有模块校验通过 |
| make build-go / make build-go-arm | 均通过 |
| ARM 产物检查 | 静态 ARM ELF32，GOARM=7、CGO_ENABLED=0，依赖版本已嵌入构建信息 |
| 默认 CLI | 配置加载后退出 0，未进入连接入口 |
| --connect 缺少真实安装清单 | 退出 1，未拨号 |
| 超长配置 | 退出 1，拒绝超过 64 KiB 输入 |
| 专用身份在 WSL 主机真实 TLS/getConfig | 后续已通过，详见下节；不计为板卡通过 |
| 板卡 Go 运行、真实 TLS/getConfig、客户端在线/版本 | 未执行 |
| 单路 H.264 / LiveKit | 未实现或验证 |

测试覆盖真实本机 TLS 握手/主机名校验、MQTT CONNECT 身份/保活、SUBACK 成功与拒绝、PUBACK、认证拒绝、收件溢出断连、分配前长度拦截、四条在途上限、发布取消关闭 socket、秒级时间兼容、getConfig 关联、重试字节稳定、拒绝回执去重、缓存与随机预算、安装清单校验。可靠报告过期也已验证：不会继续发送或覆盖旧记录。控制调度使用模拟 transport；不把主机 loopback 验证写成真实 Cubee 或板卡通过。

首次构建发现把自有 Message.Payload 字段误写成方法调用，已修正。初次构建和首次 race 测试日志保留；最终通过日志单独命名，未删除失败记录。

## 依赖与证据

Paho v1.5.1 要求 Go 1.24，因此 go.mod 最低版本调整为 1.24.0，使用已固定的 Go 1.27.4 验证。依赖固定版本和许可证见 [第三方组件](../THIRD_PARTY.md)；Go 依赖缓存与产物继续独立放在忽略目录。

原始记录在 build/mqtt-verification-20261116/：_before/、source-before.json、dependency-install.log、first-build.log、first-tests.log、results.json、race-tests-retention-final.log、vet-retention-final.log、modules-verify.log、build-retention-final.log、CLI 与 ARM 构建信息日志。没有原始平台鉴权报文、真实设备密钥、JWT 或音视频素材。

用户已提供 COM8 和 license 工作簿，本机身份配置已生成，COM8 已释放并实际接入；详见 [串口接续记录](board-session-20261116.md)。实板网络、时钟与公开 CA 准备已推进；先明确 ARM Go 内存预算，再验证实板 TLS/getConfig、实际安装清单 versionInfo 和客户端状态。随后接入真实 cameraEnabled 执行器及按次观看流程。新动作前先补持久幂等与资源回收，视频继续使用容量 1 的完整 H.264 access unit 路径。

## 后续：单次诊断与真实主机 getConfig

- 新增 internal/device/connection.go，共用正式连接参数和 getConfig 关联/重试代码；--probe-mqtt 不启动控制循环，不生成安装版本或硬件状态。新增两项测试验证无遥测及取消退出；19 项 race 测试、go vet、主机和 ARMv7 构建均通过，互斥参数退出 2，--connect 缺少安装清单仍在拨号前退出 1。
- 初次新增诊断后的 `go test ./...` 扫描了 build 下的局部 Go 源码备份而失败。将原备份目录原样改为 `_before` / `_before-probe` 后，Go 通配不再将备份当包，最终检查通过；失败日志 probe-race-tests.log 与通过日志 probe-race-tests-fixed.log 分开保留，没有删除原始证据。
- WSL 主机对 mqtt.cubee.chat:8883 实际 TLS 检查通过，校验证书链和主机名，协商 TLS 1.3；仅用从已验证链取得的 TrustAsia TLS RSA Root CA 再验证也通过。该根证书为后续板卡候选，不是从未验证连接盲目信任服务端证书。
- 确认本机未运行桌面 demo 后，使用 license 中专用身份在 WSL x86_64 主机运行 --probe-mqtt，真实 getConfig 成功，产品 RNHLKVOHWCHQ、telemetryIntervalSec=60，退出 0、约 0.495 秒。连接已关闭，未发布版本/硬件状态、未领取媒体 Token、未启动摄像；没有原始鉴权报文或设备密钥日志。
- 诊断配置 configs/local-probe.json、.env 均忽略且权限 0600。密钥从本机环境传入，不在命令行；没有将此主机验证写成板卡在线/版本通过。
- x86_64 主机单次诊断报告峰值 RSS 12828 KiB；这是主机数据，不能作为 ARM 的准确开销。ARM 产物 6750368 字节、SHA-256 dda3c077eba7b8663db5cf7430a55867b180d65c542c1a8d13162855a507cb84，尚未上板。

证据：build/mqtt-verification-20261116/probe-build-results.json、probe-race-tests-fixed.log、probe-vet.log、probe-host-arm-build.log、real-host-getconfig.json、probe-arm-artifact.json；主机 TLS 证据在 build/verification-20261116/mqtt-host-tls-preflight.json 和 mqtt-root-only-host-preflight.json。上述正式平台结果仅来自主机；实板 TCP 成功与 TLS/getConfig 验收继续分开记录。

## 后续：持续观察入口与板卡装载评估

--probe-hold 可在成功取得 getConfig 后保持同一个已认证连接，最多 10 分钟；只处理必要的拒绝回执和传输保活，不生成安装清单、普通遥测、媒体或凭据请求。取消、连接故障和观察到期均收口退出。新增三项主机测试后共 22 项 race 测试通过，vet 与主机/ARM 构建通过。Go 1.26.11 独立兼容构建亦完成 22 项 race、vet 与主机/ARM 构建。

Go 程序已传入板卡并通过摘要核对，但 Go 1.27.4 首次离线装载即 SIGSEGV，未进入 TLS 或身份认证；Go 1.26.11 ELF 仍包含同样的大 BSS，未重复上板。不能将原主机真实 getConfig 写作实板通过。内存监测、大小 BSS 对照、未改变的内核策略及待授权测试方案见 [Go 内存验证](go-memory-verification-20261116.md)。

## 最新后续阶段

用户已明确授权有限的临时内核提交策略测试，已完成板端 TLS/getConfig 与五分钟观察，每轮恢复 0；真实 SC4336P 完整 H.264 也已取得。今日最终验收为手机 App 观看真实板卡直播，完整链路尚未通过，阶段结果与后续工作见 [真实直播联调](live-bringup-20261116.md)。前文“等待授权/未上板”的条目为当时阶段状态。


最终更新：真实手机直播及固定 64/64 重启回归均已通过，overcommit=0，按用户要求保留板端进程挂测；实际结果、历史失败及边界见 [最终联调记录](live-bringup-20261116.md)。
