// AAC 拼块由唯一 AI 采集线程持有；主机回归可独立输入配套格式的 PCM。
#ifndef CUBEE_AUDIO_CAPTURE_H
#define CUBEE_AUDIO_CAPTURE_H

#include "cubee_audio_codec.h"

enum {
    CUBEE_AAC_POINTS = 1024,
    CUBEE_AAC_DURATION_US = CUBEE_AAC_POINTS * 1000000 / CUBEE_AUDIO_RATE,
    CUBEE_PCM_DURATION_US = CUBEE_AUDIO_POINTS * 1000000 / CUBEE_AUDIO_RATE
};

// 新的录音代际须零初始化。next_us 按真实接纳的样本数推进，原始 PTS 用于校验。
// partial 只包含尚未交给编码器的样本；block_us 指向其中的首样本。
struct cubee_aac_capture {
    // next_us 的单位是微秒，零只在尚未收到首帧时出现。
    uint64_t next_us;
    // 采集时钟与样本时钟保留两份值，让真实硬件时间回退可见。
    uint64_t last_hardware_us;
    // 首样本时刻在整个跨 AI 帧拼块过程中稳定。
    uint64_t block_us;
    uint32_t last_sequence;
    // count 以单声道样本计数；partial 的有效前缀只归当前录音代际。
    size_t count;
    int16_t partial[CUBEE_AAC_POINTS];
};

// cubee_aac_emit 同步借用完整的 1024 点，回调返回前必须完成编码或复制。
typedef int (*cubee_aac_emit)(void *user, int16_t *pcm, uint64_t pts, uint32_t generation);

// cubee_aac_push 只接收已校验长度的 AI 帧。序号中断或时钟异常时拒绝整帧；
// 输入 PCM 固定为 16 kHz、16 位单声道，工作区由调用者持有，本模块不分配内存。
// generation 随每个输出包交给回调，避免硬件仍被直播使用时泄出旧录音尾部。
// 返回非零后调用方须终止本代录音，保证异常前后的半包不会拼在一起。
int cubee_aac_push(struct cubee_aac_capture *capture, const int16_t pcm[CUBEE_AUDIO_POINTS],
                   uint32_t sequence, uint64_t hardware_us, uint32_t generation,
                   cubee_aac_emit emit, void *user);
#endif
