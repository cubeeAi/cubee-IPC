// AO 播放与 AI 线程同时运行，停止发话不会暂停本机收音。
// 解码和尾部 PCM 缓冲只由音频服务线程访问，不引入隐式播放任务。
#define _POSIX_C_SOURCE 200809L
#include "audio_internal.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

// cubee_audio_talk_stop 先撤销门禁，再清积压及解码状态，不等待旧语音播完。
// 内核已经接纳的音频不可撤回，不能宣称瞬时声学静音。
// cubee_audio_talk_stop 只改变播放方向。
// 取消资格先于缓冲清理。
// 部分 PCM 尾部不能留给下次发话。
// 旧解码器状态必须丢弃。
// AI 正在运行则保留共享时钟。
// 设备已接纳的声音无法瞬时撤回。
// 返回值反映 AO 清理是否成功。
int cubee_audio_talk_stop(struct cubee_audio_device *s)
{
    s->talk = 0;
    s->partial_count = 0;
    s->played = 0;
    if (s->decoder) {
        cubee_audio_codec_close(s->decoder);
        s->decoder = NULL;
    }
    int result = 0;
    ot_audio_fade fade = {0};
    if (s->ao_chn && cubee_audio_sdk("AO clear", ss_mpi_ao_clr_chn_buf(0, 0))) {
        result = -EIO;
    }
    // AI 仍运行时保留共享时钟，仅将输出静音。
    if (s->ao && cubee_audio_sdk("AO mute", ss_mpi_ao_set_mute(0, TD_TRUE, &fade))) {
        result = -EIO;
    }
    return result;
}

// cubee_audio_talk_start 准备本方向解码和真实输出，返回前没有通用订阅。
// 具体 viewer/SID 的授权由 Go RTC 层完成，C 只接受该路径的代际帧。
// cubee_audio_talk_start 复用本进程音频基座。
// 每次新发话创建独立解码状态。
// 不为初始静音伪造首写事实。
// 输出缓冲清空后才解除静音。
// 返回成功只表示 AO 路径 ready。
// 具体轨道授权仍由 RTC 精确校验。
// 这里不会自动开启设备麦克风。
int cubee_audio_talk_start(struct cubee_audio_device *s, uint32_t generation)
{
    int result = cubee_audio_base_start(s);
    if (result) {
        return result;
    }
    s->decoder = cubee_audio_codec_open(1);
    if (!s->decoder) {
        return -EIO;
    }
    if (cubee_audio_sdk("AO clear", ss_mpi_ao_clr_chn_buf(0, 0))) {
        return -EIO;
    }
    ot_audio_fade fade = {0};
    if (cubee_audio_sdk("AO unmute", ss_mpi_ao_set_mute(0, TD_FALSE, &fade))) {
        return -EIO;
    }
    s->partial_count = 0;
    s->played = 0;
    s->talk_generation = generation;
    s->talk = 1;
    return 0;
}

// cubee_audio_render 只发送完整二十毫秒 PCM，单次排队至多四十毫秒。
// 首个有效帧完整写入成功才生成 playing 事实，不把解码成功当作输出成功。
// cubee_audio_render 只处理完整三百二十点。
// PCM 指针只在同步 SDK 调用内借用。
// AO 时间取实际本机单调时钟。
// 不使用网络到达时间冒充采集时刻。
// 一个写入等待最多四十毫秒。
// 成功接纳后才提供参考回调。
// 标准静默帧同样是有效 PCM。
// 首写成功不等于用户声学听感通过。
// 采集端的 AEC 从驱动取得同一 AO 的时钟同步参考。
static int cubee_audio_render(struct cubee_audio_device *s)
{
    ot_audio_frame frame = {0};
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) {
        return -errno;
    }
    frame.bit_width = OT_AUDIO_BIT_WIDTH_16;
    frame.snd_mode = OT_AUDIO_SOUND_MODE_MONO;
    frame.virt_addr[0] = (td_u8 *)s->partial;
    frame.len = sizeof(s->partial);
    frame.time_stamp = (uint64_t)now.tv_sec * 1000000 + (uint64_t)now.tv_nsec / 1000;
    if (cubee_audio_sdk("AO send", ss_mpi_ao_send_frame(0, 0, &frame, 40))) {
        return -EIO;
    }
    // 可选参考只来自刚成功交付 AO 的同一 PCM，禁止使用网络到达音频冒充。
    // 此回调仅供外部观察，SDK AEC 自行从 AO 取得同步参考。
    if (s->reference) {
        s->reference(s->partial, CUBEE_AUDIO_POINTS, frame.time_stamp, s->reference_user);
    }
    // 首写事实每次发话只产生一次。
    // 静默间隙不把它退回 ready。
    if (!s->played) {
        s->played = 1;
        return 1;
    }
    return 0;
}

// cubee_audio_device_play 拒绝旧代际并支持合法变长 Opus 包。
// 固定解码缓冲最大一百二十毫秒，不把任何 socket 读取块当一帧。
// 不足二十毫秒的 PCM 有限保留，停止或换 SID 清空，不延长旧语音寿命。
// cubee_audio_device_play 先检查播放资格。
// 旧代际不进入解码器。
// 标准库核对包与真实时长一致。
// 最大输出缓冲固定为一百二十毫秒。
// 合法短帧可以跨包凑齐一个 AO 帧。
// 最多保留三百一十九点尾部。
// 输出失败立即停止消费该包。
// 同一解码器不被多个线程并发使用。
// 这里没有无限等待网络的逻辑。
int cubee_audio_device_play(struct cubee_audio_device *s, uint32_t generation,
                            const unsigned char *packet, size_t size, uint32_t duration_us)
{
    if (!s) {
        return -ENOSYS;
    }
    if (!s->talk || generation != s->talk_generation) {
        return 0;
    }
    int16_t decoded[CUBEE_AUDIO_DECODE_POINTS];
    int count = cubee_audio_decode(s->decoder, packet, size, decoded, CUBEE_AUDIO_DECODE_POINTS,
                                   duration_us);
    if (count < 0) {
        return count;
    }
    size_t offset = 0;
    int first = 0;
    while (offset < (size_t)count) {
        size_t needed = CUBEE_AUDIO_POINTS - s->partial_count;
        size_t available = (size_t)count - offset;
        size_t copied = needed < available ? needed : available;
        memcpy(s->partial + s->partial_count, decoded + offset, copied * sizeof(int16_t));
        offset += copied;
        s->partial_count += copied;
        if (s->partial_count == CUBEE_AUDIO_POINTS) {
            int result = cubee_audio_render(s);
            s->partial_count = 0;
            if (result < 0) {
                return result;
            }
            if (result > 0) {
                first = 1;
            }
        }
    }
    return first;
}

// cubee_audio_device_reference 只允许在两个方向均未运行时设置参考消费者。
// 引用数据借用到回调返回，不提供 AEC 效果或播放排空保证。
// cubee_audio_device_reference 不提供算法本身。
// 只允许空闲时安装，避免回调指针竞争。
// 消费者不得保存借用 PCM 指针。
// 参考源只能是实际 AO 写入链路。
// 此处时间为提交时刻，不能直接当作扬声器实际播出时刻。
// 设置回调不能令能力 aec 变成 true。
int cubee_audio_device_reference(struct cubee_audio_device *s,
                                 cubee_audio_reference_callback callback, void *user)
{
    if (!s) {
        return -ENOSYS;
    }
    if (s->microphone || s->talk) {
        return -EBUSY;
    }
    s->reference = callback;
    s->reference_user = user;
    return 0;
}
