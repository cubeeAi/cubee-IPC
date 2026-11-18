// AI 采集间隔有微秒级抖动，AAC 时长始终由接纳的样本数决定。
#include "audio_capture.h"
#include <errno.h>
#include <string.h>

// cubee_aac_push 首次用硬件 PTS 对齐视频；之后每收满 320 点推进 20 毫秒。
// 当前板型两个帧长均可精确换算成整数微秒，长时间推进不会累积取整误差。
// 音频与视频的对齐只取决于硬件锚点，与 Opus RTP 时钟、系统校时和写盘无关。
// 保留原始 PTS 和 SDK 序号独立检查，不能用连续的编码时间掩盖真实断流。
int cubee_aac_push(struct cubee_aac_capture *capture, const int16_t pcm[CUBEE_AUDIO_POINTS],
                   uint32_t sequence, uint64_t hardware_us, uint32_t generation,
                   cubee_aac_emit emit, void *user)
{
    // 已从 SDK 归还的输入由调用方借给本次调用，成功后不再引用它。
    uint64_t pcm_us = capture->next_us ? capture->next_us : hardware_us;
    // 为包内偏移和接收方计算 AAC 结束时间预留空间。
    if (!hardware_us || pcm_us > UINT64_MAX - CUBEE_AAC_DURATION_US) {
        return -ERANGE;
    }
    if (capture->next_us) {
        // SDK 序号允许正常的 32 位回绕；漏帧、重复或时间倒退必须另起一代。
        // 时间戳单调但序号不连续时也必须在复制前退出，保留丢失边界。
        if (sequence != (uint32_t)(capture->last_sequence + 1U) ||
            hardware_us <= capture->last_hardware_us) {
            return -EILSEQ;
        }
        // 单调性已经核对，两种方向的差值都用无符号安全的减法。
        uint64_t interval = hardware_us - capture->last_hardware_us;
        uint64_t drift = hardware_us > pcm_us ? hardware_us - pcm_us : pcm_us - hardware_us;
        // 局部允许半个 AI 帧的抖动。累计偏离锚点超过一个 AAC 包时也须终止，
        // 以免一连串微小偏差使声音在长录像中无限偏离画面。
        if (interval < CUBEE_PCM_DURATION_US / 2 || interval > 3 * CUBEE_PCM_DURATION_US / 2 ||
            drift > CUBEE_AAC_DURATION_US) {
            return -ERANGE;
        }
    }

    // 使用接纳帧的首样本位置计算新 AAC 块的起点；320 与 1024 不整除，
    // 新块可以始于本次 PCM 中间，旧块的时间不会被下一次中断覆盖。
    size_t used = 0;
    while (used < CUBEE_AUDIO_POINTS) {
        if (!capture->count) {
            // 320、1024 的公共步长为 64 点，每个实际起块位置都可精确换算为微秒。
            capture->block_us = pcm_us + used * 1000000ULL / CUBEE_AUDIO_RATE;
        }
        // 拷贝长度同时受源帧剩余量和目标余量限制；一个 AI 帧最多产出一个 AAC 块。
        size_t count = CUBEE_AAC_POINTS - capture->count;
        if (count > CUBEE_AUDIO_POINTS - used) {
            count = CUBEE_AUDIO_POINTS - used;
        }
        memcpy(capture->partial + capture->count, pcm + used, count * sizeof(*pcm));
        capture->count += count;
        used += count;
        if (capture->count == CUBEE_AAC_POINTS) {
            // 回调借用到返回；编码或发送失败即退出，余下输入不能再进入本代。
            int result = emit(user, capture->partial, capture->block_us, generation);
            if (result) {
                return result;
            }
            // 回调已归还缓冲区，同一轮中剩余的真实 PCM 成为下一块的前缀。
            capture->count = 0;
        }
    }
    // 只有本帧全部处理成功，才提交下一次采集的预期起点和校验基准。
    // 不用当前硬件 PTS 回写 next_us：该值可能早到或晚到几微秒。
    // 这样即使本帧只补了前一个 AAC 块的尾巴，后续块仍沿用同一个采样锚点。
    capture->last_sequence = sequence;
    capture->last_hardware_us = hardware_us;
    capture->next_us = pcm_us + CUBEE_PCM_DURATION_US;
    return 0;
}
