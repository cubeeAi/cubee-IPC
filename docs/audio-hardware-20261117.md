# 麦克风与扬声器本地验证：2026-11-17

用户确认配件已安装：三段 3.5 mm 麦克风接绿色 MIC，扬声器接两针 SPK，标称 8Ω 2W。本轮仅验证本地音频硬件；[AiBot #65](https://github.com/cubeeAi/AiBot/issues/65) 已创建，要求后端先定稿手机听音和对讲的跨端合同，再接平台音频。

## 资料与当前边界

- 厂家快速测试手册 v1.1 第 11～13 页列出 MIC/SPK 接口、sample_audio 0 环回、1 AAC 录音、2 回放；后续已提取并阅读独立 sample_audio 源码，确认其 main 使用 audio init/exit，不调用全局 SYS/VB exit；已按此用例执行原厂环回。
- 已读取 V1.1/V1.2 底板原理图第 8 页，MIC 为伪差分输入；SDK 为已配套的 MPP V1.0.2.0 B051，使用其 ss_mpi_audio.h、ot_common_aio.h、ot_acodec.h 和 sample_comm_audio.c / uvc_app/sample_audio.c。
- 不接 MQTT/LiveKit 音频、不新增物模型服务、不上报未实现属性；MAIN / FIRMWARE 0.1.1、Go/C 生产程序保持原安装。

## 已执行

- 串口只读预检：bootId b9c46349-2822-4c07-846d-a62cd9e64b36，MAIN PID 1342、监控 PID 1378；AI/AO 驱动已加载且没有活动通道，媒体程序未在采集，OOM=0。
- 新增独立 tools/board-audio-probe C11 诊断程序及 CMake 入口，严格告警构建成功，产物为 ARM EABI5 / musl，103180 字节；中文注释达到 30%。没有在 x86 执行 ARM 硬件路径，也没有把交叉编译记作主机硬件验证。
- 工具只复制到板端 /run/cubee-audio-20261117/，按实际 SHA-256 核验；没有替换生产二进制、重启主控或重启板卡。非法模式和 0 秒参数实板返回 2。
- 首次配置在 Codec 阶段 EPERM，尚未启用 AI/AO。加入分阶段诊断和官方 soft reset 后明确为采样率设置被拒绝；对照厂家顺序，改为 AIO 时钟启用之后再配置 Codec，提示音成功。
- 提示音：16 kHz / 16 bit / 单声道，20 ms 帧，440 Hz、1/8 满幅与 AO -12 dB；100 帧，2.052 秒，退出 0。此处仅是送帧成功，实际听感另记。
- 提示音后 AI/AO 已无活动通道；MAIN/监控 PID 与 bootId 保持；RSS 22312 KiB、HWM 24264 KiB，OOM=0。
- MMZ 从 392 KiB 到 652 KiB，差额为 SYS 初始化产生的共享 IVE 内核块。工具不执行全局 SYS/VB exit；这不是 AI/AO 通道未释放，后续重复测试应以 652 KiB 作为此状态基线继续观察，不能写成已回到 392 KiB。

提示音最终工具摘要：3f4fe9ed8d5c4c22924d5829d46a31b6f589749a63cf5bb000ab7d2a0e5e68a6。实际原始记录在忽略目录 build/audio-bringup-20261117/：board-preflight.json、verified-build.log、artifact.json、tone-first.json、tone-v2.json、tone-v3.json、after-tone.json。

## 人声与厂家环回实际结果

用户确认重复的两秒提示音能听到，扬声器基础播放通过；该轮 100 帧、2.054 秒、退出 0。

| 测试 | 实际结果 |
| --- | --- |
| 第一次 8 秒录音 | 400 帧、256000 字节、8.018 秒；peak=2393、RMS=11.38、DC=1.53、clipped=0；原文件回放退出 0，但用户反馈无人声或很小 |
| 第二次提示音同步的 8 秒录音 | 400 帧、8.006 秒；peak=872、RMS=11.19、DC=1.44、clipped=0；回放命令退出 0，仍未证明有效人声 |
| 6 秒输入配置诊断 | 300 帧、6.016 秒；RMS=23.60。驱动实际为 in0_diff / in1_diff、增益 30 dB、非静音、16 kHz mono；取帧与归还计数相等 |
| 原厂 sample_audio 0 环回 | 用媒体锁隔离，12 秒后输入两次换行正常退出；48 kHz、16 bit、stereo、1024 点、5 帧，AI/AO 实际启动且帧流转；用户反馈完全没有人声 |

用户随后提供 D:/Download/11_【北京迅为】itop-Hi3516CV610开发板SC4336P摄像头模组例程测试手册v1.0.pdf，18 页，SHA-256 f152d655f76e7cae7272cd019c2b7bf07821eb9413fab43324a5a998933e7424。已逐页渲染检查，该文档涵盖图像/视频例程；音频环回实际依据此前快速测试手册 1.7 节的 sample_audio 0。未执行图像手册中的 GPIO 或视频样例。

原厂环回结束后 pidof sample_audio 为空，AI/AO 无活动通道，MMZ 回到本轮 SYS 初始化后的 652 KiB；MAIN PID 1342、监控 PID 1378 和 bootId 保持，OOM=0。没有重启或替换主控。01:25:39 UTC 读回已保存。

## 当前结论与接续

扬声器能播放提示音；麦克风采集数据电平过低，原厂环回也无可辨人声，输入链路尚未通过，不能据此直接判定麦克风损坏。用户说明为普通三段麦克风、不需单独供电，并已确认在其他设备可录音。照片能确认插头为两道绝缘环的 TRS，不能仅凭外观判断内部接线或偏置兼容性。用户要求本次停止，留待下次排查；当前已停止音频测试，继续原主控挂测。

补充证据：tone-repeat.json、record-01.json、play-01.json、input-active.json、record-02.json、play-02.json、vendor-usage.json、vendor-loop-active.json、vendor-loop-exited.json、vendor-sample-extract.json、vendor-manual-index.json。真实音频只在板端私有 /run 目录，未写入这些普通记录、未上传 GitHub 或提交仓库。手机收音/对讲仍等待后端协议，AEC 未执行。

## 实物确认后的三模式对照

用户重新插紧后，以相同 16 kHz / 16 bit / mono、30 dB 增益分别录制 diff / IN0 / IN1，每轮提示音后 6 秒；均为 300 帧、192000 字节、退出 0。工具仍只部署至 /run，不替换生产程序。

| 输入 | 全段 RMS | 逐秒 RMS | 结论 |
| --- | --- | --- | --- |
| diff | 11.28 | 11.90、10.35、13.96、10.11、9.20、11.52 | 未见有效人声依据 |
| IN0 | 217.50 | 532.68、4.05、3.77、5.08、3.16、4.00 | 高电平集中首秒，不能当作持续人声；用户在重复回放后明确完全无声 |
| IN1 | 37.38 | 91.26、3.23、3.23、3.49、3.35、3.57 | 同样以首秒瞬态为主，未证明人声通路 |

三种模式均 clipped=0；初步比较曾发现 IN0 全段电平较高，进一步逐秒检查否定了把该升高当成输入已修好的判断。数据不足以把原因定为麦克风故障、某一插头接线或供电问题。

现有镜像没有 awk，最初逐秒统计命令未执行成功；随后新增 inspect 离线模式直接读取既有 PCM，仅输出每秒峰值/RMS/DC/触顶数，不输出原始样本。当前工具 ARM 产物 101892 字节，SHA-256 7695f89037f6d90d489dcb6b6aebc5b43021f1f8b012ff5c394ce3018922f120；严格告警构建通过，中文注释 120/387 行。新增输入参数只接受 SDK 公开枚举。自 probe-v4 起按原厂独立样例移除了 SYS init，全局 SYS/VB init/exit 均不再调用；此前的共享 MMZ 260 KiB 差额仍如实保留。

最后播放默认使用 diff，驱动读回 in0_diff / in1_diff；AI/AO 无活动通道，MAIN 1342 / 监控 1378 保持，OOM=0。新增记录：input-mode-comparison.json、play-compare-in0.json、input-mode-inspection.json、play-in0-repeat.json、stat-tools-readback.json。

下次从物理输入链路接续：确认这只麦克风在其他设备的具体接法（直接麦克风口或经声卡/转接）、核对板卡实际版本与插座触点/偏置。只有取得测量条件后再给出具体测试点，不凭照片改线、换接 GPIO 或断言配件不兼容。厂家《音频 调优指南》说明本板内置 Codec 的差分设计约束，单端对照不升级成正式配置。手机收音与对讲继续等待 AiBot #65 协议定稿。本次按用户要求停止，不再继续采集或播放。
## 停止排查后的电脑验证补充

用户补充“麦克风插电脑上测试正常”，并提供 Windows 声音属性截图。截图选中录音设备为“麦克风 / 2- AULA-GS8”，格式 1 通道、16 位、48000 Hz，输入音量 92，麦克风测试显示音量 68%；设备提供程序为 Jieli Technology。

该证据支持这只麦克风在用户当前电脑音频链路上可采集，不据此断言与开发板模拟输入的触点、偏置完全一致。AULA-GS8 对应的实际硬件及是否经过声卡/转接仍未确认，下次核对完整连接链路后再定位。此次只补充记录，未重新启动板端录音、回放或环回，也未改变主控、驱动或 GPIO。
