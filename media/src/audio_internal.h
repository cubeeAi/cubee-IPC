// 本私有状态仅用于配套 Hi3516 音频实现，不能作为线结构体发送。
#ifndef CUBEE_AUDIO_INTERNAL_H
#define CUBEE_AUDIO_INTERNAL_H
#include "cubee_audio.h"
#include "cubee_audio_codec.h"
#include "ss_mpi_audio.h"
#include "ss_aacenc.h"
#include <pthread.h>
#include <stdatomic.h>

// cubee_audio_device 的设备/通道标志表示真实取得的所有权。
// 主服务线程串行改变资源，采集线程只使用稳定 encoder 与回调。
struct cubee_audio_device {
    // callback 只在本轮同步借用编码数据。
    // user 的寿命覆盖设备和采集线程。
    // 不会把驱动帧指针交给异步任务。
    cubee_frame_callback callback;
    void *user;
    // Codec 描述符、旧音量及各初始化标志供失败路径逆序恢复。
    int codec_fd, input_volume, output_volume, volumes_saved;
    int audio, ao, ao_chn, ai, ai_chn;
    int microphone, talk, threaded;
    // 两种采音意图共享唯一 AI；意图和代际用原子字段在运行中发布。
    atomic_int mic_requested, record_requested, record_ready;
    _Atomic uint32_t record_generation;
    // AAC 使用标准 1024 点块，PCM 尾部有界保留到下轮。
    // aac_encoder 与 AI 线程同寿命，运行中只切换原子录音意图。
    // 服务线程必须等采集 join 后才能 close 编码器，禁止并发释放。
    ot_aac_encoder *aac_encoder;
    // aac_pcm 只归采集线程写；每轮 AI 的 320 点逐步填满一个 AAC 块。
    // 不足一块的尾部不能独立编码，也不能以静音补成真实采集。
    int16_t aac_pcm[1024];
    // aac_count 是已复制样本数，不是字节数；任何时刻不超过 1024。
    // record_generation 变化时清零，避免跨两次许可拼接一帧。
    size_t aac_count;
    // aac_timestamp 指向当前块首个真实采样的微秒 PTS。
    // AAC 编码完成较晚，不改变其采集时刻或视频归属。
    uint64_t aac_timestamp;
    _Atomic uint32_t mic_generation, talk_generation;
    // running 控制线程结束，ready 证明已取得并编码过真实 AI 帧。
    atomic_int running, ready, fault;
    pthread_t capture;
    // 编码器只归采集线程使用。
    // 解码器只归服务线程使用。
    // 线程退出后才允许销毁对象。
    struct cubee_audio_codec *encoder, *decoder;
    // 不足二十毫秒的解码尾部保留到下包，停止时立即清除。
    int16_t partial[CUBEE_AUDIO_POINTS];
    size_t partial_count;
    int played;
    // reference 默认 NULL，不代表 AEC 已实现。
    // 设置只允许两个方向都空闲。
    // PCM 借用寿命到回调返回。
    cubee_audio_reference_callback reference;
    void *reference_user;
};
int cubee_audio_sdk(const char *stage, td_s32 result);
int cubee_audio_base_start(struct cubee_audio_device *device);
int cubee_audio_base_stop(struct cubee_audio_device *device);
int cubee_audio_mic_stop(struct cubee_audio_device *device);
int cubee_audio_talk_stop(struct cubee_audio_device *device);
int cubee_audio_talk_start(struct cubee_audio_device *device, uint32_t generation);
#endif
