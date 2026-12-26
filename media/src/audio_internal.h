// 本私有状态仅用于配套 Hi3516 音频实现，不能作为线结构体发送。
#ifndef CUBEE_AUDIO_INTERNAL_H
#define CUBEE_AUDIO_INTERNAL_H
#include "cubee_audio.h"
#include "audio_capture.h"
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
    // vqe 仅在 AI 成功启用消回声后置位，必须先于 AI 通道释放。
    int microphone, talk, threaded, vqe;
    // 两种采音意图共享唯一 AI；意图和代际用原子字段在运行中发布。
    atomic_int mic_requested, record_requested, record_ready;
    _Atomic uint32_t record_generation;
    // AAC 使用标准 1024 点块，PCM 尾部有界保留到下轮。
    // aac_encoder 与 AI 线程同寿命，运行中只切换原子录音意图。
    // 服务线程必须等采集 join 后才能 close 编码器，禁止并发释放。
    ot_aac_encoder *aac_encoder;
    // 只由采集线程拼块；新代际丢弃旧半包并重新锚定采集 PTS。
    struct cubee_aac_capture aac_capture;
    // 单向通知服务线程结束出错的录音代际，不打断仍在使用 AI 的直播听音。
    _Atomic uint32_t record_fault_generation;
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
    // 外部参考观察接口与 SDK 内部的回声参考通道独立。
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
