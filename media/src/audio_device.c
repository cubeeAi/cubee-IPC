// AI 采集与 AO 播放属于同一媒体进程，未请求音频前不触碰驱动。
// 不调用 SYS/VB init/exit，不能因音频启停破坏正在运行的视频。
#include "audio_internal.h"
#include "ot_acodec.h"
#include "ot_vqe_register.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

// cubee_audio_sdk 输出阶段与原始错误码，不输出 PCM 或平台身份。
// cubee_audio_sdk 统一将配套库失败转为显式错误。
// 原始码仅用于本地诊断阶段。
// 不会从非零样本推断硬件验收成功。
// 调用者负责按当前所有权逆序收口。
int cubee_audio_sdk(const char *stage, td_s32 result)
{
    if (result == TD_SUCCESS) {
        return 0;
    }
    fprintf(stderr, "audio SDK %s failed: 0x%08x\n", stage, (unsigned)result);
    return -EIO;
}

// 对讲下行优先稳定连续，AO保留驱动余量；输入输出队列均取5帧。
// 实板把AO降到2帧后偶发播空吞字，实时链路需要100 ms缓冲吸收到达抖动。
// 对讲比原先提高 3 dB，保留 3 dB 数字余量，模拟输出仍为 0 dB。
enum { CUBEE_AUDIO_INPUT_FRAMES=5, CUBEE_AUDIO_OUTPUT_FRAMES=5,
       CUBEE_AUDIO_OUTPUT_VOLUME_DB=-3 };

// cubee_audio_attributes 固定本板 PCM 格式，AI 与 AO 使用共享时钟。
// AI 五个二十毫秒缓冲承受采集调度抖动，录音编码不能靠缩小队列换延迟。
// AO 也保留五个二十毫秒驱动帧；两帧在实板曾导致断续吞字，稳定性优先。
// cubee_audio_attributes 返回零初始化的值副本。
// 采样率与标准 Opus 适配器一致。
// 位宽不依赖编译器结构体默认值。
// 通道固定逻辑单声道。
// AI 与 AO 使用内置 Codec。
// 用户队列不能超过本处固定帧数。
// 这些参数需要后续实板双向验收。
static ot_aio_attr cubee_audio_attributes(unsigned frame_num)
{
    ot_aio_attr attr = {0};
    attr.sample_rate = OT_AUDIO_SAMPLE_RATE_16000;
    attr.bit_width = OT_AUDIO_BIT_WIDTH_16;
    attr.work_mode = OT_AIO_MODE_I2S_MASTER;
    attr.snd_mode = OT_AUDIO_SOUND_MODE_MONO;
    // 帧预算是固定内存与延迟边界，一个 PCM 帧对应二十毫秒。
    // 不会根据远端队列长度扩大驱动缓存，逻辑采样率不改变 Opus RTP 时钟。
    // 调用者按方向选择队列深度，采样点数和共享时钟仍完全一致。
    attr.frame_num = frame_num;
    attr.point_num_per_frame = CUBEE_AUDIO_POINTS;
    attr.chn_cnt = 1;
    // AEC 在本板直接关联输入与输出，两个方向必须保持同源时钟。
    // 这里不使用网络包到达间隔来估算扬声器的播放进度。
    attr.clk_share = 1;
    attr.i2s_type = OT_AIO_I2STYPE_INNERCODEC;
    return attr;
}

// cubee_audio_base_start 先启用 AO 时钟，再经公开 ioctl 配置音频 Codec。
// 同时采播时复用此实例，不软复位一个正在工作的 Codec。
// cubee_audio_base_start 不触碰视频 SYS/VB。
// 音频初始化只归本进程实例。
// 已有本实例共享时钟时直接复用。
// 部分初始化不允许当作可用路径。
// 发现既有 AO 占用时不复位 Codec。
// 驱动错误不改写成虚假能力成功。
// 每一步成功才取得相应清理责任。
int cubee_audio_base_start(struct cubee_audio_device *s)
{
    // 听音、录像或对讲任一方向都可能先取得基座。
    // 已绑定的 AO 是输入消回声的参考源，另一方向加入时不能重新配置它。
    if (s->audio) {
        return s->ao && s->ao_chn ? 0 : -EIO;
    }
    if (cubee_audio_sdk("init", ss_mpi_audio_init())) {
        return -EIO;
    }
    // 库初始化成功后才能执行公开查询。
    // 本标志只表示用户库所有权。
    // 它不表示 AI/AO 已经启用。
    // 查询失败的合法未就绪码来自同一 SDK。
    s->audio = 1;
    // 查询成功说明其他输出已占用，不复位或覆盖合法本地播放。
    ot_ao_chn_state occupied = {0};
    td_s32 query = ss_mpi_ao_query_chn_status(0, 0, &occupied);
    if (query == TD_SUCCESS) {
        return -EBUSY;
    }
    if (query != OT_ERR_AO_NOT_ENABLED && query != OT_ERR_AO_NOT_CFG &&
        query != OT_ERR_AO_NOT_READY) {
        return -EIO;
    }
    // 即使只先开启监听，也要准备真实的 AO 通道供后续 AI 绑定。
    // 直到对讲取得授权、清空历史缓冲并创建解码器，输出才会解除静音。
    ot_aio_attr attr = cubee_audio_attributes(CUBEE_AUDIO_OUTPUT_FRAMES);
    ot_audio_fade fade = {0};
    if (cubee_audio_sdk("AO attributes", ss_mpi_ao_set_pub_attr(0, &attr)) ||
        cubee_audio_sdk("AO enable", ss_mpi_ao_enable(0))) {
        return -EIO;
    }
    // 设备与通道的所有权分别记录。
    // 后续通道失败仍须关闭已开的设备。
    // 准备收音时 AO 只负责共享时钟。
    // 输出先静音，避免初始化噪声外放。
    // AO 在解除静音前设定增益，避免首包沿用上次播放音量。
    s->ao = 1;
    if (cubee_audio_sdk("AO volume", ss_mpi_ao_set_volume(0, CUBEE_AUDIO_OUTPUT_VOLUME_DB)) ||
        cubee_audio_sdk("AO mute", ss_mpi_ao_set_mute(0, TD_TRUE, &fade)) ||
        cubee_audio_sdk("AO channel", ss_mpi_ao_enable_chn(0, 0))) {
        return -EIO;
    }
    s->ao_chn = 1;
    // Codec 只通过配套公开 ioctl 配置。
    // 禁止跟随符号链接打开意外设备。
    // 不读取私有寄存器或魔法地址。
    // 描述符不会传给子进程。
    // 失败保留已取得资源等待统一收口。
    s->codec_fd = open("/dev/acodec", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (s->codec_fd < 0) {
        return -errno;
    }
    if (ioctl(s->codec_fd, OT_ACODEC_GET_INPUT_VOLUME, &s->input_volume) ||
        ioctl(s->codec_fd, OT_ACODEC_GET_OUTPUT_VOLUME, &s->output_volume)) {
        return -errno;
    }
    // 两个原音量都已读取才取得恢复责任。
    // 后续任一配置失败仍能恢复原值。
    // 输入选择遵守本板差分接线。
    // 增益是本地实现参数，不是平台属性。
    // 这里不会修改 bootargs 或 MMZ。
    s->volumes_saved = 1;
    ot_acodec_fs rate = OT_ACODEC_FS_16000;
    ot_acodec_mixer mixer = OT_ACODEC_MIXER_IN_D;
    int input = 30, output = 0;
    if (ioctl(s->codec_fd, OT_ACODEC_SOFT_RESET_CTRL) ||
        ioctl(s->codec_fd, OT_ACODEC_SET_I2S1_FS, &rate) ||
        ioctl(s->codec_fd, OT_ACODEC_SET_MIXER_MIC, &mixer) ||
        ioctl(s->codec_fd, OT_ACODEC_SET_INPUT_VOLUME, &input) ||
        ioctl(s->codec_fd, OT_ACODEC_SET_OUTPUT_VOLUME, &output)) {
        perror("audio codec configure");
        return -EIO;
    }
    return 0;
}

// cubee_audio_base_stop 只在两个方向都已停止后释放共享音频资源。
// 关闭失败不清所有权标志，后续清理仍可重试，不伪报资源已释放。
// cubee_audio_base_stop 只释放本实例成功取得的资源。
// 任一方向仍在运行或参考通道未解绑时保留共享时钟。
// 采集线程未 join 时不能销毁音频库。
// 恢复旧音量先于关闭 Codec 描述符。
// 失败保留所有权标志供后续重试。
// 本函数不负责等待音频自然排空。
// 不调用 SYS exit 影响视频。
int cubee_audio_base_stop(struct cubee_audio_device *s)
{
    if (s->microphone || s->talk || s->threaded || s->vqe) {
        return 0;
    }
    int result = 0;
    ot_audio_fade fade = {0};
    if (s->ao && cubee_audio_sdk("AO mute", ss_mpi_ao_set_mute(0, TD_TRUE, &fade))) {
        result = -EIO;
    }
    // 只恢复实际保存过的配置。
    // 失败时不能把恢复责任清零。
    // 即使关闭部分通道失败仍继续其他清理。
    // 错误会向上层返回而非静默忽略。
    if (s->volumes_saved) {
        if (ioctl(s->codec_fd, OT_ACODEC_SET_INPUT_VOLUME, &s->input_volume) ||
            ioctl(s->codec_fd, OT_ACODEC_SET_OUTPUT_VOLUME, &s->output_volume)) {
            perror("audio codec restore");
            result = -EIO;
        } else {
            s->volumes_saved = 0;
        }
    }
    // 只有本实例启用过的通道才关闭。
    // 不能借清理路径抢占其他输出。
    // 失败时标志继续保留。
    // 上层不能在未知状态上接入新客户端。
    // 共享音频库最后才允许退出。
    if (s->ao_chn) {
        if (cubee_audio_sdk("AO channel stop", ss_mpi_ao_disable_chn(0, 0))) {
            result = -EIO;
        } else {
            s->ao_chn = 0;
        }
    }
    if (s->ao && !s->ao_chn) {
        if (cubee_audio_sdk("AO stop", ss_mpi_ao_disable(0))) {
            result = -EIO;
        } else {
            s->ao = 0;
        }
    }
    if (s->audio && !s->ao && !s->ai && !s->ai_chn) {
        if (cubee_audio_sdk("exit", ss_mpi_audio_exit())) {
            result = -EIO;
        } else {
            s->audio = 0;
        }
    }
    // 描述符关闭晚于配置恢复。
    // 保存值未恢复时保留恢复责任。
    // 进程退出的最后清理仍可再次尝试。
    // 不会用静默成功掩盖 ioctl 错误。
    // 该过程不修改 Linux/MMZ 划分。
    if (s->codec_fd >= 0 && !s->volumes_saved) {
        if (close(s->codec_fd)) {
            result = -EIO;
        }
        s->codec_fd = -1;
    }
    return result;
}

// cubee_audio_emit_aac 同步编码一整块真实 PCM；缓冲只借给编码器和本轮回调。
// 标准 ADTS 前的四字节代际供本地分发，编码器或 socket 失败不能宣告就绪。
static int cubee_audio_emit_aac(void *user, int16_t *pcm, uint64_t pts, uint32_t generation)
{
    struct cubee_audio_device *s = user;
    unsigned char aac[8196];
    td_s32 length = 0;
    if (ss_aacenc_frame(s->aac_encoder, pcm, aac + 4, &length) != 0 ||
        length < 7 || length > 8192) {
        return -EIO;
    }
    for (unsigned i = 0; i < 4; i++) {
        aac[i] = (unsigned char)(generation >> (i * 8));
    }
    struct cubee_frame output = {.kind = CUBEE_AUDIO_AAC, .timestamp_us = pts,
                                 .duration_us = CUBEE_AAC_DURATION_US, .payload = aac,
                                 .payload_size = (size_t)length + 4};
    if (s->callback(&output, s->user)) {
        return -EPIPE;
    }
    atomic_store(&s->record_ready, 1);
    return 0;
}

// cubee_audio_capture 取到一帧即复制并 release，之后才编码和传给 socket。
// 所有借用都局限于本轮，停止后 join 完成才释放 encoder。
// cubee_audio_capture 是唯一 AI 取帧者。
// 每轮 get 的等待最多五百毫秒。
// 线程退出由 running 原子标记控制。
// 编码器在整个线程寿命内保持稳定。
// SDK 帧指针不会跨越本轮回调。
// 发送失败通过原子 fault 通知服务线程。
// 线程本身不并发关闭 AI。
// 没有磁盘录音或自动上传路径。
static void *cubee_audio_capture(void *opaque)
{
    struct cubee_audio_device *s = opaque;
    uint32_t previous_record_generation = 0;
    int record_error = 0;
    while (atomic_load(&s->running)) {
        ot_audio_frame frame = {0};
        // TalkVQE 在 SDK 内部消费播放参考，交付给应用的是处理后的采集帧。
        // 此处的参考描述符只用于配对 get/release，不能将它另行发送或写入录像。
        ot_aec_frame reference = {0};
        int16_t pcm[CUBEE_AUDIO_POINTS];
        unsigned char packet[1280];
        int failed = cubee_audio_sdk("AI get", ss_mpi_ai_get_frame(0, 0, &frame, &reference, 500));
        if (failed) {
            if (atomic_load(&s->running)) {
                atomic_store(&s->fault, failed);
            }
            break;
        }
        // 对实际 SDK 帧逐项核对格式。
        // 长度必须恰好是一个完整 PCM 帧。
        // 没有时间戳不能伪造采集时间。
        // 复制到自有栈缓冲后才释放 SDK 引用。
        // 格式错误也不能跳过 release。
        int valid = frame.len == sizeof(pcm) && frame.virt_addr[0] &&
                    frame.bit_width == OT_AUDIO_BIT_WIDTH_16 &&
                    frame.snd_mode == OT_AUDIO_SOUND_MODE_MONO && frame.time_stamp > 0;
        if (valid) {
            memcpy(pcm, frame.virt_addr[0], sizeof(pcm));
        }
        // 序号和 PTS 都在 release 前复制；两个方向共用同一次成功取帧。
        // 声学处理可能改变取帧返回时刻，仍使用 SDK 给出的采样时刻。
        // 以回调时刻打戳会把算法耗时和调度抖动带入音视频同步。
        uint32_t sequence = frame.seq;
        uint64_t timestamp = frame.time_stamp;
        // 编码不借用驱动仍拥有的内存。
        // 释放失败终止采集并交给统一清理。
        // 不能继续沿用可能已失效的帧指针。
        // 错误帧不会被计为 ready。
        failed = cubee_audio_sdk("AI release", ss_mpi_ai_release_frame(0, 0, &frame, &reference));
        if (!valid || failed) {
            atomic_store(&s->fault, -EIO);
            break;
        }
        // 标准 Opus 编码位于 C 媒体层。
        // 输出不包含厂商私有音频头。
        // 本地代际标签只用于 IPC。
        // 送入 RTC 前必须剥除标签。
        // 编码失败不发送空包。
        // 带内纠错信息由编码器保存在后续标准包中，本机 IPC 仍然一帧一包。
        // 不能为了补偿链路丢包再次编码同一帧，否则会改变音频时间线。
        int bytes = cubee_audio_encode(s->encoder, pcm, packet + 4, sizeof(packet) - 4);
        if (bytes < 0) {
            atomic_store(&s->fault, bytes);
            break;
        }
        // 代际先于标准包，接收者必须拆除后才可送 RTP。
        // 听音代际从原子状态读取；共享 AI 保留期间方向仍可独立切换。
        for (unsigned i = 0; i < 4; i++) {
            packet[i] = (unsigned char)(s->mic_generation >> (i * 8));
        }
        struct cubee_frame output = {.kind = CUBEE_AUDIO_UP,
                                     .timestamp_us = timestamp,
                                     .duration_us = 20000,
                                     .payload = packet,
                                     .payload_size = (size_t)bytes + 4};
        if (!atomic_load(&s->running)) {
            break;
        }
        if (s->mic_requested && s->callback(&output, s->user)) {
            atomic_store(&s->fault, -EPIPE);
            break;
        }
        // 录像独占拼块状态，直播 Opus 保留自己的原始 AI 时间戳。
        // AAC 和 Opus 共用刚复制的 PCM。录像只取采样，不解析 Opus 冗余数据。
        // 即使直播方向关闭，录像也可能仍需消除正在外放的对讲声音。
        if (s->record_requested) {
            uint32_t generation = atomic_load(&s->record_generation);
            if (generation != previous_record_generation) {
                s->aac_capture = (struct cubee_aac_capture){0};
                previous_record_generation = generation;
                record_error = 0;
            }
            if (!record_error) {
                record_error = cubee_aac_push(&s->aac_capture, pcm, sequence, timestamp,
                                              generation, cubee_audio_emit_aac, s);
                if (record_error == -EILSEQ || record_error == -ERANGE) {
                    // 只报一次元数据；不提交断点两侧的半包，等新录音代际重新对齐。
                    fprintf(stderr, "recording AI clock discontinuity: seq=%u prev_seq=%u "
                            "pts_us=%llu prev_us=%llu expected_us=%llu error=%d\n",
                            (unsigned)sequence, (unsigned)s->aac_capture.last_sequence,
                            (unsigned long long)timestamp, (unsigned long long)s->aac_capture.last_hardware_us,
                            (unsigned long long)s->aac_capture.next_us, record_error);
                    atomic_store(&s->record_fault_generation, generation);
                } else if (record_error) {
                    atomic_store(&s->fault, record_error);
                    break;
                }
            }
        } else {
            // 即使同一连接保留直播，也不能跨录音关闭窗口继续使用旧锚点。
            previous_record_generation = 0;
        }
        // 首次编码且完整发送成功才设置 ready。
        // 此事实只证明采集路径已实际出包。
        // 平台最终发布还需 Go 完成轨道写入。
        // 不把非零音量当作人声可懂度验收。
        atomic_store(&s->ready, 1);
    }
    return NULL;
}

// cubee_audio_mic_stop 先禁止新帧，再等待本轮线程并关闭 AI。
// AO 若仍在播放则保留，停止收音不暂停手机下行。
// cubee_audio_mic_stop 不等待网络恢复。
// 先撤销生产，再 join 本轮线程。
// 编码器必须在线程退出后销毁。
// AI 通道先于 AI 设备关闭。
// AO 正在播放时不能停其时钟。
// 关闭失败保留通道所有权。
// 后续清理可以再次尝试。
int cubee_audio_mic_stop(struct cubee_audio_device *s)
{
    atomic_store(&s->running, 0);
    int result = 0;
    if (s->threaded) {
        int rc = pthread_join(s->capture, NULL);
        if (rc) {
            return -rc;
        }
        s->threaded = 0;
    }
    s->microphone = 0;
    if (s->aac_encoder) { ss_aacenc_close(s->aac_encoder); s->aac_encoder=NULL; }
    if (s->encoder) {
        cubee_audio_codec_close(s->encoder);
        s->encoder = NULL;
    }
    // 采集线程已归还最后一帧，先解绑共享时钟的 AO 参考再释放 AI 通道。
    // 禁用失败时保留所有权，上层清理可以重试。
    // 此处不能通过关闭 AO 来清理参考，发话者可能仍在使用扬声器。
    // 线程创建前失败的路径也会到达这里，清理依据是启用标志而非线程状态。
    if (s->vqe) {
        if (cubee_audio_sdk("AEC stop", ss_mpi_ai_disable_vqe(0, 0))) {
            return -EIO;
        }
        s->vqe = 0;
    }
    if (s->ai_chn) {
        if (cubee_audio_sdk("AI channel stop", ss_mpi_ai_disable_chn(0, 0))) {
            result = -EIO;
        } else {
            s->ai_chn = 0;
        }
    }
    if (s->ai && !s->ai_chn) {
        if (cubee_audio_sdk("AI stop", ss_mpi_ai_disable(0))) {
            result = -EIO;
        } else {
            s->ai = 0;
        }
    }
    return result;
}

// cubee_audio_mic_start 启动独立 AI 线程并等待首个真实编码帧。
// 初始化和首帧等待都有上界，不能只凭 pthread_create 回成功。
// cubee_audio_mic_start 复用共享音频基座。
// 只取得当前方向的 AI 资源。
// 用户取帧深度限制为二。
// 编码上下文只由采集线程使用。
// 线程创建失败不遗留 running 标志。
// 未收到真实首帧不能返回成功。
// 首帧等待受固定上限限制。
// 失败由 device_set 逆序回收。
static int cubee_audio_mic_start(struct cubee_audio_device *s, uint32_t generation)
{
    int result = cubee_audio_base_start(s);
    if (result) {
        return result;
    }
    ot_aio_attr attr = cubee_audio_attributes(CUBEE_AUDIO_INPUT_FRAMES);
    ot_ai_chn_param depth = {.usr_frame_depth = 2};
    if (cubee_audio_sdk("AI attributes", ss_mpi_ai_set_pub_attr(0, &attr)) ||
        cubee_audio_sdk("AI enable", ss_mpi_ai_enable(0))) {
        return -EIO;
    }
    s->ai = 1;
    if (cubee_audio_sdk("AI channel", ss_mpi_ai_enable_chn(0, 0))) {
        return -EIO;
    }
    s->ai_chn = 1;
    if (cubee_audio_sdk("AI depth", ss_mpi_ai_set_chn_param(0, 0, &depth))) {
        return -EIO;
    }
    // TalkVQE 直接从 AO 0/0 取得与 AI 同时钟的播放参考，SDK 负责延时对齐。
    // 采音期间保留参考绑定，对讲开关只改变输出，避免重启 AI 打断听音和录像。
    // 处理块与实际硬件帧等长，自动模式由配套算法判别双讲，禁止用静音替代。
    // 只打开 AEC 掩码，保留当前输入电平，避免把自动增益变化计入抑制效果。
    // 采样格式取自同一份硬件定义，不能使用网络 Opus 的 48 kHz RTP 时钟。
    ot_ai_talk_vqe_cfg cfg = {
        .open_mask = OT_AI_TALKVQE_MASK_AEC,
        .work_sample_rate = OT_AUDIO_SAMPLE_RATE_16000,
        .frame_sample = CUBEE_AUDIO_POINTS,
        .work_state = OT_VQE_WORK_STATE_COMMON,
        .aec_cfg = {.usr_mode = TD_FALSE}
    };
    // 前两个零指定本机 AI 设备和通道，后两个零选择实际送帧的 AO 设备和通道。
    // 配置成功不代表算法已运行，必须等 enable 成功后才把解绑责任交给停止路径。
    // 任一步失败均不启动采集线程，已打开的设备由调用者按所有权逆序释放。
    if (cubee_audio_sdk("AEC bind", ss_mpi_ai_set_talk_vqe_attr(0, 0, 0, 0, &cfg)) ||
        cubee_audio_sdk("AEC start", ss_mpi_ai_enable_vqe(0, 0))) {
        return -EIO;
    }
    s->vqe = 1;
    // 直播和回放使用相同的 Opus 适配层，仅此采集实例配置语音纠错。
    // 在启动采集线程之前完成所有控制调用，避免与实时编码并发访问实例。
    s->encoder = cubee_audio_codec_open(0);
    if (!s->encoder || cubee_audio_enable_fec(s->encoder)) {
        return -EIO;
    }
    // 编码器参数和 ABI 来自与当前 MPP 配套的 SDK。
    // 只用 AAC-LC/16kHz/mono/ADTS，不转发任何厂商私有封装。
    {
        ot_aacenc_config config={0};
        if (ss_aacenc_init_default_config(&config)!=0) { return -EIO; }
        // 不使用 HE-AAC 或厂商 RTP 头，MP4 的 AudioSpecificConfig 固定为 LC。
        // 输入采样率与 AI 的十六 kHz 一致；RTC Opus 仍有自己的时钟。
        // 三十二 kbps 只控制本地音轨编码，与实时房间音频码率分别处理。
        // ADTS 帧长和采样参数还会在 Go 端逐包复核。
        config.coder_format=OT_AACLC;
        config.quality=OT_AACENC_QUALITY_MEDIUM;
        config.bits_per_sample=16;
        config.sample_rate=16000;
        config.bit_rate=32000;
        config.num_channels_in=1;
        config.num_channels_out=1;
        config.band_width=0;
        config.trans_type=OT_AACENC_ADTS;
        if (ss_aacenc_open(&s->aac_encoder,&config)!=0) { return -EIO; }
    }
    s->mic_generation = generation;
    atomic_store(&s->ready, 0);
    atomic_store(&s->fault, 0);
    atomic_store(&s->running, 1);
    int rc = pthread_create(&s->capture, NULL, cubee_audio_capture, s);
    if (rc) {
        atomic_store(&s->running, 0);
        return -rc;
    }
    s->threaded = 1;
    s->microphone = 1;
    // 至多等待一百五十个五毫秒窗口，真实取帧自身另有五百毫秒上限。
    for (unsigned i = 0; i < 150; i++) {
        if (atomic_load(&s->ready)) {
            return 0;
        }
        if (atomic_load(&s->fault)) {
            return -EIO;
        }
        struct timespec delay = {.tv_nsec = 5000000};
        if (nanosleep(&delay, NULL) && errno != EINTR) {
            return -errno;
        }
    }
    return -ETIMEDOUT;
}

// SDK 的模块表在 audio_exit 后仍属于整个媒体进程，重复注册会使再次开麦失败。
// 仅保存注册结果，不在进程范围持有 AI、AO 或任何通话状态。
// 音频连接可被关闭后重新创建，注册状态不能放进单个客户端的 device。
// pthread_once 同步首次初始化结果，调用者无需在采集线程中另行加锁。
static pthread_once_t cubee_vqe_once = PTHREAD_ONCE_INIT;
static int cubee_vqe_error = -EIO;

// cubee_register_aec 在首次能力查询时注册配套算法，不打开声卡或改变音量。
// 仅注册回声消除，保留现有收音增益。失败时不向主控声明可用的执行器。
static void cubee_register_aec(void)
{
    // 句柄由同版本的静态库提供，生命周期覆盖进程，不属于某次会话。
    // 通道号和处理参数则属于每次 AI 启动，不能缓存进此注册表。
    ot_audio_vqe_register modules = {0};
    modules.aec_mod_cfg.handle = ot_vqe_aec_get_handle();
    if (modules.aec_mod_cfg.handle) {
        cubee_vqe_error = cubee_audio_sdk("AEC register", ss_mpi_audio_register_vqe_mod(&modules));
    }
}

// cubee_audio_device_create 注册算法并分配上下文，不打开 AI/AO 或开始录音。
// cubee_audio_device_create 不初始化硬件。
// 默认两方向都关闭。
// 编码器与解码器按需取得。
// 原子标志在启动任何线程前完成初始化。
// NULL 回调不能创建假成功服务。
struct cubee_audio_device *cubee_audio_device_create(cubee_frame_callback callback, void *user)
{
    // 模块不可用时向 socket 层返回空设备，能力查询按现有占位后端语义返回零。
    // 注册成功也不替代开麦时对实际声卡、通道和首帧的检查。
    if (!callback || pthread_once(&cubee_vqe_once, cubee_register_aec) || cubee_vqe_error) {
        return NULL;
    }
    struct cubee_audio_device *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->callback = callback;
    s->user = user;
    s->codec_fd = -1;
    atomic_init(&s->mic_requested,0);
    atomic_init(&s->record_requested,0);
    atomic_init(&s->record_ready,0);
    atomic_init(&s->mic_generation,0);
    atomic_init(&s->talk_generation,0);
    atomic_init(&s->record_generation,0);
    atomic_init(&s->record_fault_generation, 0);
    atomic_init(&s->running, 0);
    atomic_init(&s->ready, 0);
    atomic_init(&s->fault, 0);
    return s;
}

// cubee_audio_device_set 串行处理代际，旧命令不得关闭或开启新方向。
// 启用失败逆序回收受影响资源，另一方向仍保留。
// cubee_audio_device_set 是唯一资源目标变更入口。
// 采集方向分为 mic 和 record，播放方向为 talk。
// 旧代际返回显式过期错误。
// 开启代际不能为零。
// 同代际已运行开启是幂等操作。
// 新代际先停止旧路径再重新准备。
// 一个方向失败不回收另一方向。
// 最终返回真实 SDK 清理结果。
int cubee_audio_device_set(struct cubee_audio_device *s, unsigned direction, int enabled,
                           uint32_t generation)
{
    if (!s || direction<CUBEE_AUDIO_MIC || direction>CUBEE_AUDIO_RECORD || enabled<0 || enabled>1) { return -EINVAL; }
    if (direction==CUBEE_AUDIO_MIC || direction==CUBEE_AUDIO_RECORD) {
        _Atomic uint32_t *current=direction==CUBEE_AUDIO_MIC ? &s->mic_generation : &s->record_generation;
        if (generation<atomic_load(current) || (enabled && !generation)) { return -ESTALE; }
        atomic_int *intent=direction==CUBEE_AUDIO_MIC ? &s->mic_requested : &s->record_requested;
        atomic_int *ready=direction==CUBEE_AUDIO_MIC ? &s->ready : &s->record_ready;
        // 修改意图不重启仍被另一消费者持有的 AI，避免听音开关打断录像。
        // 编码器在 AI 线程寿命内稳定，代际变化只清除本角色的未编码尾部。
        atomic_store(ready,0);
        atomic_store(current,generation);
        atomic_store(intent,enabled);
        int result=0;
        // 两个消费者共享一套 AI 和参考绑定，最后一个引用释放时才拆除。
        // 同一连接内重新开麦必须重新绑定通道，但不能重复注册算法模块。
        if (!s->mic_requested && !s->record_requested) { result=cubee_audio_mic_stop(s); }
        else if (!s->threaded) { result=cubee_audio_mic_start(s,s->mic_generation); }
        if (!result && enabled) {
            for (unsigned i=0;i<150 && !atomic_load(ready);i++) {
                if (atomic_load(&s->fault)) { result=-EIO;break; }
                if (direction == CUBEE_AUDIO_RECORD && atomic_load(&s->record_fault_generation) == generation) {
                    result = -EILSEQ;
                    break;
                }
                struct timespec delay={.tv_nsec=5000000};
                if (nanosleep(&delay,NULL) && errno!=EINTR) { result=-errno;break; }
            }
            if (!result && !atomic_load(ready)) { result=-ETIMEDOUT; }
        }
        if (result) { atomic_store(intent,0); if (!s->mic_requested && !s->record_requested) { (void)cubee_audio_mic_stop(s); } }
        int stopped=cubee_audio_base_stop(s);
        return result ? result : stopped;
    }
    _Atomic uint32_t *current = direction == CUBEE_AUDIO_MIC ? &s->mic_generation : &s->talk_generation;
    if (generation < *current || (enabled && generation == 0)) {
        return -ESTALE;
    }
    int active = direction == CUBEE_AUDIO_MIC ? s->microphone : s->talk;
    if (enabled && active && *current == generation) {
        return 0;
    }
    int result = direction == CUBEE_AUDIO_MIC ? cubee_audio_mic_stop(s) : cubee_audio_talk_stop(s);
    if (result) {
        return result;
    }
    *current = generation;
    if (enabled) {
        result = direction == CUBEE_AUDIO_MIC ? cubee_audio_mic_start(s, generation)
                                              : cubee_audio_talk_start(s, generation);
    }
    if (result) {
        if (direction == CUBEE_AUDIO_MIC) {
            (void)cubee_audio_mic_stop(s);
        } else {
            (void)cubee_audio_talk_stop(s);
        }
    }
    int stopped = cubee_audio_base_stop(s);
    return result ? result : stopped;
}

// cubee_audio_device_fault 仅由服务线程调用；返回零时不产生事件。
// 录音时钟故障通过 direction 和 generation 定向报告，直播仍可持有 AI。
// 共享采集线程本身退出时，服务层按实际活动方向通知全部采集引用。
// 原代际传给 Go 做关联判断。
// 没有故障时不执行硬件操作。
// 正常 RTP 暂停与该故障入口无关。
int cubee_audio_device_fault(struct cubee_audio_device *s, unsigned *direction, uint32_t *generation)
{
    if (!s) {
        return 0;
    }
    int error = atomic_exchange(&s->fault, 0);
    if (!error) {
        // 故障代际与当前许可匹配才停止录音；另一方向可能继续持有 AI。
        uint32_t failed = atomic_exchange(&s->record_fault_generation, 0);
        if (!failed || failed != s->record_generation || !s->record_requested) {
            return 0;
        }
        *direction = CUBEE_AUDIO_RECORD;
        *generation = failed;
        int rc = cubee_audio_device_set(s, CUBEE_AUDIO_RECORD, 0, failed);
        return rc ? rc : -EILSEQ;
    }
    *direction = CUBEE_AUDIO_MIC;
    *generation = s->mic_generation;
    if (cubee_audio_mic_stop(s) || cubee_audio_base_stop(s)) {
        fprintf(stderr, "audio failed capture cleanup incomplete\n");
    }
    return error;
}

// cubee_audio_device_destroy 在所有回调停止后释放对象，不关闭视频系统。
// cubee_audio_device_destroy 兼容任一部分初始化阶段。
// 先停止生产与播放，再释放共享基座。
// 所有 SDK 缓冲由所属通道停止收口。
// 仍持有资源时保留对象，不允许下一连接接管。
// 仅完成真实清理后释放上下文内存。
// 失败不会被描述成恢复完成。
// 最终视频清理由外层统一负责。
int cubee_audio_device_destroy(struct cubee_audio_device *s)
{
    if (!s) {
        return 0;
    }
    // 先等待采集者退出再清空播放缓冲，避免关闭时仍有参考被消费。
    // 若解绑失败，基座保留 AO 所有权，交由上层执行后续清理。
    int mic = cubee_audio_mic_stop(s), talk = cubee_audio_talk_stop(s),
        base = cubee_audio_base_stop(s);
    if (mic || talk || base) {
        fprintf(stderr, "audio device cleanup incomplete\n");
    }
    // 清理失败保留所有权，禁止下个客户端在未知硬件状态上继续接管。
    if (mic || talk || base || s->threaded || s->audio || s->ai || s->ao || s->volumes_saved) {
        return -EIO;
    }
    free(s);
    return 0;
}
