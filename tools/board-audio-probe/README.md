# 本地音频硬件诊断

此工具仅验证 iTOP-Hi3516CV610 的三段 3.5 mm MIC 输入与两针 SPK 输出。当前实物扬声器为 8Ω 2W。它不接平台音频，不修改 MAIN 0.1.1 安装或设备属性，手机听音/对讲合同由 [AiBot #65](https://github.com/cubeeAi/AiBot/issues/65) 定稿后再接入。

固定格式为 16000 Hz、16 bit、小端、单声道 PCM，每帧 320 个样本（20 ms）。提示音 440 Hz，幅度 1/8 满量程；AO 为 -12 dB，Codec 输出 0 dB。缺省输入为原理图对应的伪差分 IN_D、30 dB 增益；录音诊断可额外选择 in0 / in1，与 diff 保持同增益。单端模式仅用于对照，不作为本板正式配置。此参数是本地测试选择，不能代替未来 Opus 媒体合同。

## 构建

在 WSL 仓库根目录的 Bash 中运行：

```sh
source scripts/dev-env.sh
cmake -S tools/board-audio-probe -B build/audio-probe-armv7 \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/hi3516cv610-toolchain.cmake" \
  -DCUBEE_CROSS_COMPILE="$CROSS_COMPILE" \
  -DCUBEE_MPP_ROOT="$PWD/sdk/hi3516cv610-v1.2-20261030/Hi3516CV610_SDK_V1.0.2.0/smp/a7_linux/source"
cmake --build build/audio-probe-armv7
```

仅链接配套 SDK 的静态音频/系统库。voice_engine、upvqe、dnvqe 是 ss_mpi_audio 的链接依赖；本程序没有启用 VQE、AEC、AAC 或 Opus。SDK、工具链与输出不提交仓库，保留既有来源和许可记录。

## 实板操作

先确认 AI/AO 无其他所有者，且没有活动视频；录放期间不要打开手机直播。工具与 C 视频后端共用 /run/cubee-media.lock，冲突立即失败；不会杀死现有进程。主控和监控保持运行。记录和产物放私有 /run 目录，音频不上传平台、不进普通日志。

```sh
umask 077
mkdir /run/cubee-audio-test
# 先把实际 ARM 文件复制至该目录并核对构建时的 SHA-256。
chmod 700 /run/cubee-audio-test/cubee-audio-probe
/run/cubee-audio-test/cubee-audio-probe tone - 2
/run/cubee-audio-test/cubee-audio-probe record /run/cubee-audio-test/voice.pcm 8
/run/cubee-audio-test/cubee-audio-probe inspect /run/cubee-audio-test/voice.pcm 8
/run/cubee-audio-test/cubee-audio-probe play /run/cubee-audio-test/voice.pcm 8
```

inspect 只读现有文件并输出逐秒聚合统计，不打开音频设备。record 的第五参数可为 diff / in0 / in1，缺省 diff；其他模式拒绝此参数。

每次 1～15 秒；录音同名文件已存在时拒绝覆盖，播放要求普通 PCM 文件且长度与指定时长完全一致。播放不循环。SIGINT/SIGTERM 请求正常回收，不以强杀作为常规停止方式。

初始化先启用 AIO 的时钟/通道，再按厂家 SDK 顺序 soft reset 音频 Codec、设置频率与输入。反向顺序在真实板卡返回采样率 EPERM。Codec soft reset 是音频外设初始化，不是整板重启；不操作 GPIO、bootargs 或 MMZ 边界。

录音阶段 AO 只供共享时钟，保持静音，不做实时环回。get frame 成功后，格式错误或文件写入失败也要 release；AI/AO 分别跟踪初始化标记并清理，退出后恢复原 Codec 输入/输出音量。当前版本与独立原厂样例一致，只调用 audio init/exit，不初始化或退出全局 SYS/VB。早期诊断版本曾执行 SYS init，使本轮共享内核 MMZ 比原空闲快照多 260 KiB；这个历史差额保留在测试记录中，不能混同于 AI/AO 通道缓冲。

## 验证口径

检查退出码、帧数/文件字节数、峰值/RMS/DC/触顶数，以及实际回放是否听到清楚的人声。非零 PCM 不等于人声可辨识；播放命令成功不等于扬声器实际出声。tone/play 的采集统计为零，不能据此判断麦克风状态。

退出后检查 /proc/umap/ai、ao 无活动通道，挂测目标 PID/bootId 不变、OOM 计数和 MMZ 变化符合记录。不把本地录放音描述为手机对讲或 AEC 通过。当前实际结果见 [硬件测试记录](../../docs/audio-hardware-20261117.md)。
