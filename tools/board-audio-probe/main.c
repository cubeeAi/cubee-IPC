// 当前板卡的本地 PCM 诊断入口，不连接 MQTT 或 LiveKit。
// 仅支持 16 kHz、16 bit、单声道和 20 ms 音频帧。
// 不启用 VQE、编码器或实时环回，避免把基础有声等同于 AEC。
// 媒体锁与视频后端共用，测试期间拒绝并发占用共享系统。
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "ss_mpi_audio.h"
#include "ot_acodec.h"

// 样本数与字节数分开，SDK len 的单位为每声道字节。
// 以下仅为本地硬件测试格式，不提前定义服务端音频协议。
// 原始文件采用本板小端 signed PCM，不包含 WAV 或压缩头。
#define CUBEE_SAMPLES 320U
#define CUBEE_BYTES (CUBEE_SAMPLES * 2U)
#define CUBEE_RATE 16000U
#define CUBEE_MAX_SECONDS 15U

// 信号只设置终止标志，不在信号处理器调用 SDK 或文件接口。
static volatile sig_atomic_t cubee_interrupted;

// cubee_audio 保存本进程真正取得的资源，供部分初始化失败时逆序回收。
// 帧借用只限于取帧循环，结构体不持有尚未释放的 SDK 帧。
struct cubee_audio {
    // 描述符用 -1 区分未打开状态，不能误关标准输入。
    int lock_fd, codec_fd, file_fd;
    // 只有对应 enable 成功后才置位，禁止关闭其他进程的通道。
    // AO 的存在不表示正在发声，录音阶段它只提供共享时钟。
    int audio, ao, ao_chn, ai, ai_chn;
    // Codec 音量可读回，退出时恢复测试前的两个音量值。
    int input_volume, output_volume, volumes_saved;
    // 只允许 SDK 公布的三种输入；缺省保持板卡原理图对应的差分模式。
    ot_acodec_mixer input_mode;
};

// cubee_stats 仅汇总信号，不输出或记录原始音频内容。
// 整数累加在 15 秒上限内不溢出，RMS 最后统一换算。
struct cubee_stats {
    // 平方和按每个 16 位样本累计，最大录音长度限制整数上界。
    // 非零计数不能区分语音与噪声，需与回放听感共同判断。
    uint64_t samples, squares, clipped, nonzero;
    // 有符号和用于直流偏置，避免用无符号值解释负样本。
    int64_t sum;
    int peak;
};

// cubee_signal 由 SIGINT/SIGTERM 调用，正常循环随后负责完整清理。
static void cubee_signal(int signal_number)
{
    (void)signal_number;
    // 循环会在下一帧边界或有界 SDK 调用返回后观察到该标记。
    cubee_interrupted = 1;
}

// cubee_sdk 检查每次 SDK 调用，保留阶段和原始错误码用于定位。
// 返回 -1 与本程序内部约定一致，不把厂商高位错误码当成功。
static int cubee_sdk(const char *stage, td_s32 result)
{
    // 失败只记录阶段和数值，不输出缓冲内容、设备凭据或 Token。
    if (result == TD_SUCCESS) { return 0; }
    fprintf(stderr, "audio SDK stage=%s error=0x%08x\n", stage, (unsigned)result);
    return -1;
}

// cubee_now 使用单调时间约束执行期限，不受 NTP 更新影响。
static double cubee_now(void)
{
    struct timespec value;
    // 读取时钟失败也中止测试，不能失去总时限后继续运行。
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) { return -1.0; }
    return value.tv_sec + value.tv_nsec / 1000000000.0;
}

// cubee_mute 显式提供淡入淡出配置，避免不同 mute 参数的空指针约束。
// 本地短测立即生效，不启动额外音量线程或修改硬件功放 GPIO。
static td_s32 cubee_mute(td_bool muted)
{
    ot_audio_fade fade = {.fade = TD_FALSE};
    return ss_mpi_ao_set_mute(0, muted, &fade);
}

// cubee_close 只关闭本实例的 AI/AO，不调用全局 SYS/VB exit。
// 收尾继续处理后续资源，并把任何失败传回最终退出状态。
// AO 先静音再关闭，避免异常路径留下持续播放。
static int cubee_close(struct cubee_audio *state)
{
    int failed = 0;
    // 先关闭采集端，确保后续静音及停时钟时不再取新样本。
    if (state->ai_chn) { failed |= cubee_sdk("AI disable channel", ss_mpi_ai_disable_chn(0, 0)); }
    if (state->ai) { failed |= cubee_sdk("AI disable", ss_mpi_ai_disable(0)); }
    if (state->ao) { failed |= cubee_sdk("AO mute", cubee_mute(TD_TRUE)); }
    if (state->ao_chn) { failed |= cubee_sdk("AO disable channel", ss_mpi_ao_disable_chn(0, 0)); }
    if (state->ao) { failed |= cubee_sdk("AO disable", ss_mpi_ao_disable(0)); }
    // init/exit 配对仅用于音频库；不触碰 VI/VPSS/VENC 的生命周期。
    if (state->audio) { failed |= cubee_sdk("audio exit", ss_mpi_audio_exit()); }
    // 仅在两个旧值均读到后才恢复，禁止把未初始化值写入 Codec。
    if (state->volumes_saved) {
        if (ioctl(state->codec_fd, OT_ACODEC_SET_INPUT_VOLUME, &state->input_volume) != 0) { perror("restore input volume"); failed = -1; }
        if (ioctl(state->codec_fd, OT_ACODEC_SET_OUTPUT_VOLUME, &state->output_volume) != 0) { perror("restore output volume"); failed = -1; }
    }
    // 先释放设备资源，最后关闭媒体锁，使下次视频启动看到完整回收状态。
    if (state->codec_fd >= 0 && close(state->codec_fd) != 0) { failed = -1; }
    if (state->file_fd >= 0 && close(state->file_fd) != 0) { failed = -1; }
    if (state->lock_fd >= 0 && close(state->lock_fd) != 0) { failed = -1; }
    return failed ? -1 : 0;
}

// cubee_codec_call 保留具体 ioctl 阶段，区分采样率、输入选择和音量故障。
// reset 使用同一官方命令入口，不读写私有寄存器地址。
static int cubee_codec_call(int fd, unsigned long request, void *argument, const char *stage)
{
    if (ioctl(fd, request, argument) == 0) { return 0; }
    fprintf(stderr, "audio codec stage=%s errno=%d (%s)\n", stage, errno, strerror(errno));
    return -1;
}

// cubee_codec 缺省选择原理图的伪差分输入，诊断时可选官方单端模式。
// 三种模式保持相同的 30 dB 增益，避免把增益变化混为接线差异。
// 输出 Codec 为 0 dB，AO 再作低音量衰减，禁止使用最大增益测试。
// 按厂家顺序软复位音频 Codec，不操作 GPIO 或改持久设备属性。
static int cubee_codec(struct cubee_audio *state)
{
    // 频率枚举来自匹配 SDK，不把 16000 直接写作底层寄存器值。
    ot_acodec_fs rate = OT_ACODEC_FS_16000;
    ot_acodec_mixer mixer = state->input_mode;
    // 输入增益属于本地测试设置，不上报成持久 microphoneEnabled 状态。
    int input = 30, output = 0;
    state->codec_fd = open("/dev/acodec", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (state->codec_fd < 0) { perror("open acodec"); return -1; }
    // 在任何音量写入前读取旧值，失败则停止，不把默认值当旧配置。
    if (ioctl(state->codec_fd, OT_ACODEC_GET_INPUT_VOLUME, &state->input_volume) != 0 ||
        ioctl(state->codec_fd, OT_ACODEC_GET_OUTPUT_VOLUME, &state->output_volume) != 0) { perror("read codec volume"); return -1; }
    // 即使后续配置只成功一半，统一收尾仍会恢复两个旧音量。
    state->volumes_saved = 1;
    // 单端模式只用于定位触点信号，结果不能单凭照片推断。
    // 驱动上电后先走官方 soft reset，再接受频率配置；这不是板卡重启。
    // 媒体锁已取得且 AI/AO 空闲，不能在其他音频用户工作时执行复位。
    if (cubee_codec_call(state->codec_fd, OT_ACODEC_SOFT_RESET_CTRL, NULL, "soft reset") ||
        cubee_codec_call(state->codec_fd, OT_ACODEC_SET_I2S1_FS, &rate, "sample rate") ||
        cubee_codec_call(state->codec_fd, OT_ACODEC_SET_MIXER_MIC, &mixer, "microphone input") ||
        cubee_codec_call(state->codec_fd, OT_ACODEC_SET_INPUT_VOLUME, &input, "input volume") ||
        cubee_codec_call(state->codec_fd, OT_ACODEC_SET_OUTPUT_VOLUME, &output, "output volume")) { return -1; }
    return 0;
}

// cubee_start 仅在拿到媒体锁后启动固定 AI/AO 设备 0、通道 0。
// 内置 Codec 的 AI 使用 AO 时钟，录音时仍启用 AO 但保持静音。
// 五帧硬件队列和两帧用户深度限定缓冲，不通过无限队列隐藏故障。
static int cubee_start(struct cubee_audio *state, int record)
{
    ot_aio_attr attr = {0};
    ot_ai_chn_param depth = {.usr_frame_depth = 2};
    // 锁路径与真实视频后端一致，不创建另一套互不相干的媒体锁。
    // LOCK_NB 在视频已工作时直接失败，不等待用户直播结束。
    state->lock_fd = open("/run/cubee-media.lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (state->lock_fd < 0 || flock(state->lock_fd, LOCK_EX | LOCK_NB) != 0) { perror("media busy/lock"); return -1; }
    // 与独立原厂音频样例一致，只初始化音频库，不初始化或退出全局 SYS/VB。
    if (cubee_sdk("audio init", ss_mpi_audio_init())) { return -1; }
    // 仅在音频库初始化成功后，退出路径才允许调用它的 exit。
    state->audio = 1;
    // 结构体清零覆盖保留字段，避免把栈内容传给内核。
    attr.sample_rate = OT_AUDIO_SAMPLE_RATE_16000;
    attr.bit_width = OT_AUDIO_BIT_WIDTH_16;
    attr.work_mode = OT_AIO_MODE_I2S_MASTER;
    attr.snd_mode = OT_AUDIO_SOUND_MODE_MONO;
    // 五个 20 ms 缓冲限制积压；诊断不追求无限容忍迟滞。
    attr.frame_num = 5;
    attr.point_num_per_frame = CUBEE_SAMPLES;
    attr.chn_cnt = 1;
    // 内置 Codec 的 AI 依赖 AO 时钟，禁止独立启动 AI 后猜测丢帧原因。
    attr.clk_share = 1;
    attr.i2s_type = OT_AIO_I2STYPE_INNERCODEC;
    // 每步成功后再记录所有权，配置失败也可安全逆序撤销。
    if (cubee_sdk("AO attributes", ss_mpi_ao_set_pub_attr(0, &attr)) || cubee_sdk("AO enable", ss_mpi_ao_enable(0))) { return -1; }
    // 设备与通道分别标记，后一步失败时仍能回收前一步。
    state->ao = 1;
    if (cubee_sdk("AO volume", ss_mpi_ao_set_volume(0, -12)) || cubee_sdk("AO mute", cubee_mute(TD_TRUE))) { return -1; }
    if (cubee_sdk("AO channel", ss_mpi_ao_enable_chn(0, 0))) { return -1; }
    state->ao_chn = 1;
    // 播放和提示音在解静音后才进入送帧循环，始终使用固定衰减。
    // 厂家驱动要求 AIO 时钟已启动后，Codec 才接受采样率配置。
    if (!record) { return cubee_codec(state) || cubee_sdk("AO unmute", cubee_mute(TD_FALSE)) ? -1 : 0; }
    // 纯播放不启用 AI，录音也不将麦克风直接送回扬声器。
    if (cubee_sdk("AI attributes", ss_mpi_ai_set_pub_attr(0, &attr)) || cubee_sdk("AI enable", ss_mpi_ai_enable(0))) { return -1; }
    // 录音阶段 AO 仍静音，避免实时反馈引起啸叫。
    state->ai = 1;
    if (cubee_sdk("AI channel", ss_mpi_ai_enable_chn(0, 0))) { return -1; }
    // 用户取帧深度为二，不启用 AENC 或系统绑定。
    state->ai_chn = 1;
    if (cubee_codec(state) != 0) { return -1; }
    return cubee_sdk("AI depth", ss_mpi_ai_set_chn_param(0, 0, &depth));
}

// cubee_measure 在 SDK 缓冲释放前同步读取样本，不保留借用指针。
// 峰值、RMS、直流偏置和触顶样本数只能说明电平，不能替代人声听辨。
static void cubee_measure(struct cubee_stats *stats, const int16_t *pcm)
{
    for (unsigned i = 0; i < CUBEE_SAMPLES; i++) {
        // 先提升到 int，再求绝对值，才能正确处理 -32768。
        int sample = pcm[i], magnitude = sample < 0 ? -sample : sample;
        if (magnitude > stats->peak) { stats->peak = magnitude; }
        // 触顶阈值覆盖两端极值附近样本，不能仅检查正半轴。
        stats->clipped += magnitude >= 32760;
        stats->nonzero += sample != 0;
        stats->sum += sample;
        // 乘法先提升为 64 位，避免在有符号 32 位边界溢出。
        stats->squares += (int64_t)sample * sample;
        stats->samples++;
    }
}

// cubee_transfer 处理短读写和 EINTR，文件大小仍受外层帧数限制。
// 输入不完整时失败，禁止把半帧或旧缓冲内容交给 AO。
static int cubee_transfer(int fd, void *buffer, size_t length, int output)
{
    // 普通文件短写会继续补齐；意外 EOF 按失败处理而不重复旧内容。
    size_t done = 0;
    while (done < length && !cubee_interrupted) {
        ssize_t count = output ? write(fd, (char *)buffer + done, length - done) : read(fd, (char *)buffer + done, length - done);
        // 信号打断后回到循环条件；终止标志会让清理流程接管。
        if (count < 0 && errno == EINTR) { continue; }
        if (count <= 0) { perror("PCM transfer"); return -1; }
        // 只有完整读写一帧后，调用者才允许把帧计为成功。
        done += (size_t)count;
    }
    return done == length ? 0 : -1;
}

// cubee_inspect 只读已有 PCM，逐秒统计以区分启动瞬态与持续人声。
// 不打开设备、媒体锁或音频库，也不把原始样本写到普通日志。
// 文件已由入口核对格式、长度及普通文件类型，最多检查十五秒。
static int cubee_inspect(int fd, unsigned seconds)
{
    int16_t pcm[CUBEE_SAMPLES];
    for (unsigned second = 0; second < seconds; second++) {
        // 每个一秒窗口独立清零，不让上一秒的高峰掩盖安静片段。
        struct cubee_stats stats = {0};
        for (unsigned frame = 0; frame < CUBEE_RATE / CUBEE_SAMPLES; frame++) {
            // 短读和意外 EOF 都是错误，不以零填充伪造安静数据。
            if (cubee_transfer(fd, pcm, CUBEE_BYTES, 0) != 0) { return -1; }
            cubee_measure(&stats, pcm);
        }
        // 这里只输出聚合数值，不能从 RMS 大小直接断定内容是人声。
        printf("PCM second=%u samples=%llu peak=%d rms=%.2f dc=%.2f clipped=%llu\n",
            second + 1, (unsigned long long)stats.samples, stats.peak,
            sqrt((double)stats.squares / stats.samples), (double)stats.sum / stats.samples,
            (unsigned long long)stats.clipped);
    }
    return 0;
}

// cubee_run 对取帧、送帧和总时长分别设限，故障直接退出而非空转重试。
// SDK get 成功后不论文件写入是否成功，都执行一次 release。
// 测试文件为 PCM，完全不涉及 AAC/Opus 的厂商封装转换。
static int cubee_run(struct cubee_audio *state, const char *mode, unsigned seconds)
{
    // 每次运行单独统计，不混合此前录音或播放的数据。
    struct cubee_stats stats = {0};
    int16_t pcm[CUBEE_SAMPLES];
    // 帧数由秒数和固定采样点计算；上层已限制秒数范围。
    unsigned frames = seconds * (CUBEE_RATE / CUBEE_SAMPLES), done = 0;
    int record = strcmp(mode, "record") == 0;
    // 时钟锚点在硬件 ready 之后建立，初始化时间不冒充录音时长。
    double started = cubee_now();
    if (started < 0) { return -1; }
    for (; done < frames && !cubee_interrupted; done++) {
        // 每轮清零厂商帧结构，错误返回时不沿用前一次帧指针。
        ot_audio_frame frame = {0};
        // 外层时限覆盖帧数不足或设备时钟异常，单次 SDK 调用最多等 500 ms。
        double now = cubee_now();
        if (now < 0 || now - started > seconds + 2.0) { fprintf(stderr, "audio deadline\n"); return -1; }
        if (record) {
            // 不启用 AEC；仅按 get/release 约定保存本轮配套引用结构。
            ot_aec_frame reference = {0};
            if (cubee_sdk("AI get", ss_mpi_ai_get_frame(0, 0, &frame, &reference, 500))) { return -1; }
            // 只接受完整单声道 640 字节，不把任意读取块当作 PCM 帧。
            int failed = frame.len != CUBEE_BYTES || frame.virt_addr[0] == NULL ||
                frame.bit_width != OT_AUDIO_BIT_WIDTH_16 || frame.snd_mode != OT_AUDIO_SOUND_MODE_MONO;
            // 固定格式验证后才解引用，防止未知帧长引起越界。
            if (!failed) {
                // 复制后文件写入只借用自有栈缓冲，厂商指针不越过本轮。
                memcpy(pcm, frame.virt_addr[0], CUBEE_BYTES);
                failed = cubee_transfer(state->file_fd, pcm, CUBEE_BYTES, 1);
                if (!failed) { cubee_measure(&stats, pcm); }
            }
            // 即使磁盘已满或格式不符，已取得的帧也必须交回 SDK。
            int released = cubee_sdk("AI release", ss_mpi_ai_release_frame(0, 0, &frame, &reference));
            if (failed || released) { fprintf(stderr, "audio capture/write failed\n"); return -1; }
        } else {
            if (strcmp(mode, "tone") == 0) {
                // 440 Hz 正弦幅度 1/8 满量程，再叠加 AO -12 dB；不产生满幅测试音。
                for (unsigned i = 0; i < CUBEE_SAMPLES; i++) {
                    uint64_t sample = (uint64_t)done * CUBEE_SAMPLES + i;
                    pcm[i] = (int16_t)(4096.0 * sin(6.283185307179586 * 440.0 * sample / CUBEE_RATE));
                }
            } else if (cubee_transfer(state->file_fd, pcm, CUBEE_BYTES, 0) != 0) { return -1; }
            frame.bit_width = OT_AUDIO_BIT_WIDTH_16;
            frame.snd_mode = OT_AUDIO_SOUND_MODE_MONO;
            frame.virt_addr[0] = (td_u8 *)pcm;
            frame.len = CUBEE_BYTES;
            frame.seq = done;
            // 本地播放时间按每帧 20000 微秒递增，与未来 Opus RTP 时钟分开。
            frame.time_stamp = (td_u64)done * 20000U;
            // send 返回后即可复用本地缓冲，队列容量由已设置的 AO 属性限制。
            if (cubee_sdk("AO send", ss_mpi_ao_send_frame(0, 0, &frame, 500))) { return -1; }
        }
    }
    // 留出有限的队列排空时间，避免最后数帧立即被 disable 截断。
    if (!record) { struct timespec delay = {.tv_nsec = 150000000}; if (nanosleep(&delay, NULL) != 0 && errno != EINTR) { return -1; } }
    // 文件同步失败必须使测试失败，不能只凭获取到样本宣布录音完成。
    if (record && fsync(state->file_fd) != 0) { perror("PCM fsync"); return -1; }
    // 播放未运行采集统计，输出零值不能当成麦克风静音结果。
    // 停止标志提前触发时保留已处理帧数，但最终返回失败。
    printf("audio summary mode=%s rate=%u bits=16 channels=1 frames=%u seconds=%.3f peak=%d rms=%.2f dc=%.2f clipped=%llu nonzero=%llu\n",
        mode, CUBEE_RATE, done, cubee_now() - started, stats.peak,
        stats.samples ? sqrt((double)stats.squares / stats.samples) : 0,
        stats.samples ? (double)stats.sum / stats.samples : 0,
        (unsigned long long)stats.clipped, (unsigned long long)stats.nonzero);
    return done == frames && !cubee_interrupted ? 0 : -1;
}

// main 接受模式、路径、1～15 秒和录音专用输入选择；非法输入先于硬件拒绝。
// record 使用 O_EXCL 防止覆盖已有录音，play 要求完整等长的普通 PCM 文件。
// tone 的路径固定为 -，不读写音频文件。
int main(int argc, char **argv)
{
    // 资源初始状态全部为空，非法参数路径不能禁用任何硬件。
    struct cubee_audio state = {.lock_fd = -1, .codec_fd = -1, .file_fd = -1, .input_mode = OT_ACODEC_MIXER_IN_D};
    char *end = NULL;
    unsigned long seconds;
    if ((argc != 4 && argc != 5) || (strcmp(argv[1], "record") && strcmp(argv[1], "play") && strcmp(argv[1], "tone") && strcmp(argv[1], "inspect"))) { fprintf(stderr, "usage: cubee-audio-probe record PATH SECONDS [diff|in0|in1], play PATH SECONDS, inspect PATH SECONDS, or tone - SECONDS (1..15)\n"); return 2; }
    // 清除旧 errno 后解析整数，尾随字符、符号和超范围均拒绝。
    errno = 0;
    seconds = strtoul(argv[3], &end, 10);
    if (errno || end == argv[3] || *end || argv[3][0] < '0' || argv[3][0] > '9' || seconds < 1 || seconds > CUBEE_MAX_SECONDS) { return 2; }
    // 命令行只指定本地操作，不允许网络地址或动态 SDK 设备号。
    int record = strcmp(argv[1], "record") == 0;
    // 扩展参数只允许录音使用；非法模式在文件创建和硬件初始化之前拒绝。
    // 枚举值来自 ot_acodec.h，不接受任意数字或私有寄存器值。
    if (argc == 5) {
        if (!record) { return 2; }
        if (!strcmp(argv[4], "diff")) { state.input_mode = OT_ACODEC_MIXER_IN_D; }
        else if (!strcmp(argv[4], "in0")) { state.input_mode = OT_ACODEC_MIXER_IN0; }
        else if (!strcmp(argv[4], "in1")) { state.input_mode = OT_ACODEC_MIXER_IN1; }
        else { return 2; }
    }
    if (!strcmp(argv[1], "tone")) { if (strcmp(argv[2], "-")) { return 2; } }
    else {
        // 所有媒体文件仅由用户指定本地路径访问，不监听网络，也不生成普通日志副本。
        // 禁止跟随录音路径符号链接，已有同名文件不会被覆盖。
        state.file_fd = open(argv[2], (record ? O_CREAT | O_EXCL | O_WRONLY : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW, 0600);
        // 回放严格核对普通文件和总字节数，不把目录、FIFO 或压缩音频送给 AO。
        struct stat info;
        if (state.file_fd < 0 || fstat(state.file_fd, &info) != 0 || !S_ISREG(info.st_mode) ||
            (!record && info.st_size != (off_t)(seconds * CUBEE_RATE * 2U))) { perror("PCM file/length"); cubee_close(&state); return 2; }
    }
    // 离线检查在任何硬件操作前分流，运行它不会改变 Codec 配置。
    // 仍然走同一个描述符关闭逻辑，读取失败与关闭失败都需返回非零。
    if (!strcmp(argv[1], "inspect")) {
        int result = cubee_inspect(state.file_fd, (unsigned)seconds);
        if (cubee_close(&state) != 0) { result = -1; }
        return result ? 1 : 0;
    }
    // 注册信号后才启动硬件；测试正常结束与中断都走统一的资源释放路径。
    // 不设置自动重启的信号语义，使退出请求能够尽快结束有界等待。
    struct sigaction action = {.sa_handler = cubee_signal};
    if (sigemptyset(&action.sa_mask) != 0) { perror("signal mask"); cubee_close(&state); return 1; }
    if (sigaction(SIGINT, &action, NULL) != 0 || sigaction(SIGTERM, &action, NULL) != 0) { perror("signal"); cubee_close(&state); return 1; }
    // 主控和监控的 PID、日志及配置均不由本工具修改。
    // 任何阶段失败都经过 cubee_close，不用进程强杀代替正常回收。
    int result = cubee_start(&state, record);
    if (!result) { printf("audio ready mode=%s seconds=%lu input_mode=%u input_gain_db=30\n", argv[1], seconds, (unsigned)state.input_mode); fflush(stdout); result = cubee_run(&state, argv[1], (unsigned)seconds); }
    // 清理失败与主循环失败同样返回非零，便于实板验收捕获。
    if (cubee_close(&state) != 0) { result = -1; }
    return result ? 1 : 0;
}
