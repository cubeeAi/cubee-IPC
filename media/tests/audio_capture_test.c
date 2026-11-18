// 主机使用固定格式的合成 PCM 驱动生产拼块器，既检查时钟也检查样本归属。
#include "audio_capture.h"
#include <assert.h>
#include <errno.h>

// cubee_capture_result 逐点复核输出，不保存十分钟 PCM 或引入真实媒体。
struct cubee_capture_result {
    // anchor 取首个硬件时间，期望值独立于被测状态中的 next_us。
    uint64_t anchor;
    // blocks 仅在完整回调结束后递增，可检查未满一包时的行为。
    unsigned blocks;
    // generation 由测试调用者持有，编码回调必须原样收到本次录音标识。
    uint32_t generation;
};

// cubee_check_block 复核完整 AAC 输入。跨越 320 点边界时仍应保持样本顺序；
// 波形按样本位置循环，防止错误拼块只因采样点总数相同就通过。
static int cubee_check_block(void *user, int16_t *pcm, uint64_t pts, uint32_t generation)
{
    struct cubee_capture_result *result = user;
    assert(generation == result->generation);
    assert(pts == result->anchor + (uint64_t)result->blocks * 64000);
    // 循环长度与两种帧长互质，错位复制不能刚好落在相同波形相位。
    for (unsigned i = 0; i < CUBEE_AAC_POINTS; i++) {
        assert(pcm[i] == (int16_t)((result->blocks * CUBEE_AAC_POINTS + i) % 1009));
    }
    result->blocks++;
    return 0;
}

// cubee_test_jitter 覆盖完整十分钟和所有 320/1024 拼块相位。
// 首帧锚在非整秒的硬件 PTS；SDK 序号在运行中自然回绕。
static void cubee_test_jitter(void)
{
    struct cubee_aac_capture capture = {0};
    struct cubee_capture_result result = {.anchor = 123456789, .generation = 7};
    // 偏移直接加在硬件 PTS 上而非帧时长上，与中断到达相位的实测波动相对应。
    const int jitter[] = {0, 8, -3, 12, 4, -6};
    uint32_t sequence = UINT32_MAX - 9;
    int16_t pcm[CUBEE_AUDIO_POINTS];
    for (unsigned frame = 0; frame < 30000; frame++) {
        for (unsigned i = 0; i < CUBEE_AUDIO_POINTS; i++) {
            pcm[i] = (int16_t)((frame * CUBEE_AUDIO_POINTS + i) % 1009);
        }
        uint64_t raw = result.anchor + frame * 20000ULL + jitter[frame % 6];
        assert(cubee_aac_push(&capture, pcm, sequence++, raw, 7, cubee_check_block, &result) == 0);
    }
    // 十分钟的 960 万采样点可被 1024 整除，块数和末尾余量可独立计算。
    assert(result.blocks == 9375 && capture.count == 0);
}

// cubee_test_breaks 用未编码半包验证真实缺口被拒绝；时钟超界也不能提交任何样本。
// 错误输入不改变已接纳的样本数，新代际从零状态重新使用硬件 PTS。
static void cubee_test_breaks(void)
{
    struct cubee_aac_capture capture = {0};
    int16_t pcm[CUBEE_AUDIO_POINTS] = {0};
    struct cubee_capture_result result = {.anchor = 1000000, .generation = 1};
    assert(cubee_aac_push(&capture, pcm, 10, 1000000, 1, cubee_check_block, &result) == 0);
    // 缺少 SDK 序号 11，但人为保留正常时间间隔，确保序号校验独立生效。
    assert(cubee_aac_push(&capture, pcm, 12, 1020000, 1, cubee_check_block, &result) == -EILSEQ);
    // 重复序号可能携带新时间戳，不能向 AAC 再交付同一帧。
    assert(cubee_aac_push(&capture, pcm, 10, 1020000, 1, cubee_check_block, &result) == -EILSEQ);
    // 反过来，序号正确也不能掩盖硬件时钟倒退。
    assert(cubee_aac_push(&capture, pcm, 11, 999999, 1, cubee_check_block, &result) == -EILSEQ);
    // 正常应为 20 ms；跳过一整帧的时间不属于中断调度抖动。
    assert(cubee_aac_push(&capture, pcm, 11, 1040000, 1, cubee_check_block, &result) == -ERANGE);
    // 失败发生在拼块前，首个有效半包仍是唯一接纳的数据。
    assert(result.blocks == 0 && capture.count == CUBEE_AUDIO_POINTS && capture.next_us == 1020000);

    // 缓慢但持续的硬件偏差能通过局部间隔检查；累计超过一个 AAC 包时应停录。
    capture = (struct cubee_aac_capture){0};
    result = (struct cubee_capture_result){.anchor = 3000000, .generation = 2};
    // 每帧晚 1 ms，前 64 ms 仍在限额内，第 65 次必须检测到累计偏差。
    for (unsigned frame = 0; frame <= 65; frame++) {
        for (unsigned i = 0; i < CUBEE_AUDIO_POINTS; i++) {
            pcm[i] = (int16_t)((frame * CUBEE_AUDIO_POINTS + i) % 1009);
        }
        int rc = cubee_aac_push(&capture, pcm, frame, result.anchor + frame * 21000ULL,
                                2, cubee_check_block, &result);
        assert(rc == (frame == 65 ? -ERANGE : 0));
    }
}

// cubee_test_timestamp_range 验证首个硬件锚点不能使用无效值。
// 没有历史序号时也须检查溢出，否则 AAC 尾部可能跨过 64 位时间上限。
static void cubee_test_timestamp_range(void)
{
    struct cubee_aac_capture capture = {0};
    int16_t pcm[CUBEE_AUDIO_POINTS] = {0};
    // 两个非法首包都不应调用编码器；同一空状态仍可接受合法首帧。
    assert(cubee_aac_push(&capture, pcm, 0, 0, 1, cubee_check_block, NULL) == -ERANGE);
    assert(cubee_aac_push(&capture, pcm, 0, UINT64_MAX, 1, cubee_check_block, NULL) == -ERANGE);
    assert(capture.count == 0 && capture.next_us == 0);
}

// main 只运行合成输入，无需海思用户库、设备或联网。
int main(void)
{
    cubee_test_jitter();
    cubee_test_breaks();
    cubee_test_timestamp_range();
    return 0;
}
