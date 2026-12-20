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

[主控](../controller/properties/)维护时区、显示模式与时间格式，媒体服务通过[板级 OSD 实现](../media/src/device_osd.c)更新 Region。主控经私有控制套接字发送指令，实际操作结果决定回执。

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
