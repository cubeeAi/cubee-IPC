# OSD 三种模式实现（2026-11-18）

MAIN 0.3.6 已配对部署到板卡，用户已确认直播可见 OSD，真实 TF 已提交分片解码后确认时间与品牌水印。生产配置为 `timeLogo` / `Asia/Shanghai` / `24h`，原录像和检测继续运行。用户已在平台添加 `osdMode`，仓库审查副本同步到 [产品 TSL](../configs/products/RNHLKVOHWCHQ.tsl.json)。完整平台写属性往返、长时间组合资源及掉电恢复仍需独立验收。

## 属性和时间规则

| 属性 | 含义 | 本轮行为 |
| --- | --- | --- |
| `osdMode` | 控制显示内容 | `off` 关闭时间和品牌；`time` 只显示左上角时间；`timeLogo` 显示时间及右下角 Cubee 水印 |
| `timeZone` | 已有 IANA 地区设置 | 复用内置 TZif，按夏令时等规则转换本地显示；不改变 UTC 时钟或录像索引 |
| `timeFormat` | 已有小时制 | `24h` 为 `YYYY-MM-DD HH:mm:ss`；`12h` 为 `YYYY-MM-DD hh:mm:ss AM/PM` |

新安装默认 `timeLogo`、`24h`，地区沿用既有 `Asia/Shanghai` 默认。旧完整属性文件缺少 `osdMode` 时，有非空 `timeFormat` 的迁移为 `time`，否则为 `off`；明确模式保持原值，不升级开启品牌，不改写已选择的地区或小时制。空字符串、数字、布尔、对象和 `null` 均不能作为有效的模式写入。

模式、地区与小时制分别保存。关闭 OSD 时可以修改时间设置，但仍保持两层隐藏；重新显示采用已保存的规则。旧内存兼容状态没有小时制时，明确设置模式会补 `24h`。变化只影响此后的编码帧，不修改历史录像及其 UTC 索引。

普通遥测沿用顶层 `osdMode`、`timeZone`、`timeFormat`。命令仍是 `writeProperty` 的 `identifier/value`，重试沿用原 `reqId`。运行中先执行 SDK 再持久化，完成后回 `DONE` 并补报；失败恢复旧模式，不保存伪成功。空闲时只保存设置，不新开媒体引用，下一次合法启动恢复后再允许直播/录像订阅。

```json
{"identifier":"osdMode","value":"timeLogo"}
```

## 共享视频链路与生命周期

- `internal/device/display.go` 继续按秒生成设备本地时间，时区/小时制不转移到浏览器或 RTC 层。秒级更新、配置事务及启动恢复共用显示锁，快照在持久提交后发布，避免旧任务把已关闭的 OSD 重新显示。
- `internal/media/process.go` 在核验首个可恢复 IDR 后、共享角色订阅前调用有界 `Prepare` 钩子。恢复失败使本轮准备失败；同一进程上的第二个消费者不会重跑初始化。媒体退出后再启动会重新恢复保存的模式。
- `media/src/device_osd.c` 独占时间 Region 0 与品牌 Region 1，均绑定唯一 VENC0。编码后的完整 H.264 AU 经现有有界共享队列供 Viewer 和 Recorder 使用，直播与 TF 录像自然包含同一 OSD，不改变 LiveKit、H.264 封装或历史回放画面。
- 时间每秒更新一张固定画布，品牌首次绑定时上传，随后复用。每个 Region 分别记录创建与绑定责任；清理先解绑再销毁，失败保留标志，退出等待控制线程结束后再释放。仅时间模式清理品牌，关闭模式尝试清理两层，任一失败整项失败。

## SVG 和固定构建素材

用户提供的 [CubeeIPC_OSD_Editable_v2.svg](../assets/osd/CubeeIPC_OSD_Editable_v2.svg) 原样保留，SHA-256 为 `061932246d2a131dd08a72b34f00c006e38d27c763809733e8e3d38791123e10`。参考场景图片未纳入仓库。

视口固定为 1280×720。时间 Region 的 `(20,20)` 原点包含四像素字模保护边界，实际文字起点和基线对应 SVG 的 `(24,48)`；品牌从 `(1108,654)` 裁剪 136×48，保留原品牌组、白字黑描边及 `#45DFE7` / `#3670F7` 方块。时间画布为 448×36，覆盖完整日期、秒和 AM/PM；当前板型编码尺寸没有改变。

[生成器](../scripts/generate-osd-assets.py) 在开发机离线渲染原 SVG，并按其时间文字样式生成受限字符字模，示例日期不会烧进固件。字体使用原 SVG 已列出的 DejaVu Sans，固定字体配置只读取已核验目录。派生头文件在 CMake 构建目录生成，不提交或手改生成文件；设备不安装 Python、SVG 渲染器或字体二进制。

本板配套 B051 Region 明确支持 CLUT4。调色板包含透明索引、白字、黑描边及两种品牌色和边缘级别；每字节偶数像素在低四位，奇数像素在高四位。位序依据配套 SDK `sample_comm_osd_drawline.c` 的 `color << (multiple * point_in_bit)`，测试另用 SVG 已知青蓝相邻像素直接断言原始字节 `0x43`，不只依赖预览解码。

固定构建依赖如下，不自动联网下载：

| 依赖 | 已核对版本 | 来源与许可 |
| --- | --- | --- |
| librsvg | 2.61.3，Ubuntu 包 `2.61.3+dfsg-3ubuntu0.1` | 开发机已安装 `librsvg2-2`，LGPL-2.0-or-later（依已安装 Ubuntu 包声明）；只用于生成，不链接进固件 |
| Cairo | 1.18.4，Ubuntu 包 `1.18.4-3` | 开发机已安装 `libcairo2`，LGPL-2.1 / MPL-1.1 双许可；只用于生成 |
| DejaVu Sans | fonts-dejavu-core `2.37-8build1` | 原版许可见 [字体声明](../licenses/dejavu-fonts-copyright.txt)，固件安装材料保留该声明 |

`DejaVuSans.ttf` SHA-256 为 `b4c632e3cdf9acc7f28758fb5a323c8524d7fc6660d46904d9b6cbe2809c419c`，`DejaVuSans-Bold.ttf` 为 `e1d733afbbfce842a1b43dced0c9885a76a4e67290dc7e690c4e9b76ebfc7d23`。生成器核对库版本及字体摘要，环境漂移明确失败。品牌 SVG 来源为用户本次交付，不替其附加新的第三方授权。

## 本地控制协议

复用私有 Unix `.control` 的 `CCP1` 封装、固定 32 字节请求上限及原响应头。新增操作 `6`：首字节 `0/1/2`，分别代表 `off/time/timeLogo`。关闭总长一字节，显示模式随后带完整 19 字节二十四小时文本或 22 字节十二小时文本；成功响应体必须为空。版本、保留字节、模式、长度、ASCII 分隔符、年月日/闰日、小时及 AM/PM 均校验。

操作 `1` 保留旧接口：非空合法时间只显示时间，空输入清除两层。原抓图、夜视及检测编号保持。占位后端继续显式返回未实现；不把旧 C 无法识别操作六解释为 logo 已支持。新 MAIN 和 C 媒体需成对构建安装，旧 MAIN 的严格属性读取也不能直接读取新增字段后当成无条件回退成功。

## 验证与交付边界

主机覆盖三态、秒位变化、静态品牌复用、两层位置与透明色、SDK 各阶段失败清理、跨模式回滚及不销毁外部 Region；Go 覆盖 IANA 跨日/冬夏令时、午夜/正午 AM/PM、默认/迁移/持久化、关闭期间时间设置、严格 JSON 类型、普通遥测、共享消费者准备顺序及 CCP1 错误传播。人工 AU 和合成预览均不作为真实成像证据。

最终本地结果：

- `go test -race ./...`、`go vet ./...` 通过；Go 主机及 CGO 关闭的 Linux ARMv7 构建通过。
- C 主机 CTest 4/4 通过（osd、device-wire、audio-wire、audio-codec）；真实 Hi3516CV610 MPP V1.0.2.0 B051 / GCC 10.3.0 ARMv7 交叉链接通过。SDK 自有头文件已有兼容告警保留，不修改第三方源码压掉告警。
- SVG 摘要与用户原件一致，主机/ARM 生成头文件字节相同；TSL 三态及既有时间字段一致。涉及自有源码的物理注释行比例均不低于 30%，补丁空白检查通过。
- 最终日志与审计放在忽略目录 `build/osd-20261118/`：`go-race.log`、`go-vet.log`、`go-host.log`、`go-arm.log`、`c-test.log`、`c-arm.log`、`source-audit.json`。`runtime-preview.png` 是从测试实际提交的 CLUT4 位图合成的主机预览。

上述本地验证完成后，用户进一步授权配对部署，实板结果见下节。长时间组合负载、完整十分钟文件逐帧检查、跨地区实际切换及掉电恢复尚未在本轮执行，不将短样本和瞬时资源值描述为长期稳定结论。

## 实板部署与验收（MAIN 0.3.6）

部署版本 `0.3.6`，构建号 `files-89033fb6ed793a46`。两个运行程序与发布清单匹配：

| 组件 | SHA-256 |
| --- | --- |
| cubee-ipc | `301e4c128942fd17bf2eb460974c63ebbf2465cca7992fab666c8c41050df12e` |
| cubee-media | `ca605e1a994bf4011a5935103ad68dabdadfd4ba5754fc33a152bf66ead738ea` |

仅通过原监督器停止/拉起 MAIN，等待 Go 与 C 进程完整退出后才测试或替换，网络、校时、TF 挂载、录像策略和幂等日志保留。旧可执行文件位于 `/mnt/sda1/cubee-osd-036-20261118/original/`，旧清单、配置和属性位于板端 root 私有 `/etc/cubee/osd-036-rollback-20261118/`。回退旧应用必须同时恢复旧属性快照，不能把新 `osdMode` 交给旧版严格读取器；不重置当前命令幂等历史。应用及新字体声明仍安装在原 NAND 路径，USB 仅用于部署、回退和验收，不成为启动依赖。

旧配置没有 OSD/小时制，首次升级先保持关闭；随后用户明确要求启用时间和 logo，已在服务停稳窗口原子保存 `timeLogo` 与缺省 `24h`，保留 `Asia/Shanghai` 和完整 600 秒全时录像策略。主控及媒体退出存在先后次序，启用流程等待二者完全退出后再保存并恢复服务。

实际验证：

- 原 MAIN 停止后的独占窗口，用候选真实 C 后端依次运行 off、time/24h、time/12h、timeLogo、off。每阶段保留 20 个真实完整 AU，共 100 帧；Viewer/Recorder 在相同 PTS 的载荷逐字节相同，全部通过。12h 解码画面包含 `PM`，关闭模式没有时间和品牌。
- 生产服务启用 timeLogo 后，用户确认客户端直播已经可见 OSD。另从真实 TF 活动索引读取其声明的初始化与首个完整分片，只复制提交边界内字节；本地固定 FFmpeg 库成功解码，首帧时间为 `2026-11-18 18:03:25`，右下角为提供的 Cubee 字样与青蓝图形。该证据是实际录像帧，不是主机合成预览。
- 上海时间 18:09:58，安装检查通过，MAIN PID 22114 / 媒体 PID 22186；bootId 仍为 `b9c46349-2822-4c07-846d-a62cd9e64b36`，未重启板卡。检测累计 1178 样本，failures/late/backpressure 均为 0；当前日志未发现 OSD 更新失败，`oom_kill=0`。
- 同一时刻快照：Linux MemAvailable 27044 KiB，MAIN RSS/HWM 13396/23384 KiB，媒体 RSS/HWM 1712/1900 KiB；MMZ 使用 52364 KiB、剩余 13172 KiB。这里只记录实际观察及进程 HWM，不推断未来峰值或 24 小时稳定性。

部署摘要及运行状态保存在忽略目录 `build/osd-20261118/deployment-result.json` 和 `board-final-status.txt`；模式和录像证据在同目录私有 `board-evidence/`。取回仅使用局域网登记对端和限时只读服务，监听器已关闭，临时传输调试日志已清理。真实媒体不纳入 Git、产品样例或公开部署包。
