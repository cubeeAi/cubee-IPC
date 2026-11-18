// 音频服务与视频同进程，独占 AI/AO；此接口不管理 SYS/VB 或平台会话。
// 控制和帧均在独立本地 Unix socket 上，防止音频堵住视频帧边界。
#ifndef CUBEE_AUDIO_H
#define CUBEE_AUDIO_H
#include "cubee_frame.h"
#include <stddef.h>
#include <stdint.h>

// CIPC 可选扩展类型只在 .audio socket 使用，旧视频 socket 不改变。
// 标签位于载荷前四字节，后续才是原始标准 Opus 包。
// 可选扩展只出现在后缀音频端点。
// 原视频端点的版本和语义保持兼容。
// 控制与状态采用显式小端固定布局。
// 代际不是平台请求序号。
// 所有 Opus 载荷都须先剥除本地标签。
enum {
    CUBEE_AUDIO_CONTROL = 5,
    CUBEE_AUDIO_STATUS = 6,
    CUBEE_AUDIO_UP = 7,
    CUBEE_AUDIO_DOWN = 8,
    // AAC 上行是标准 ADTS，前四字节仍为本地代际。
    CUBEE_AUDIO_AAC = 9,
    CUBEE_AUDIO_CAPS = 0,
    CUBEE_AUDIO_MIC = 1,
    CUBEE_AUDIO_TALK = 2,
    CUBEE_AUDIO_RECORD = 3,
    CUBEE_AUDIO_EVENT_REPLY = 0,
    CUBEE_AUDIO_EVENT_PLAYING = 1,
    CUBEE_AUDIO_EVENT_ERROR = 2,
    CUBEE_AUDIO_PACKET_MAX = 65536,
    CUBEE_AUDIO_CONTROL_BYTES = 12,
    CUBEE_AUDIO_STATUS_BYTES = 16
};

// cubee_audio_service 的监听、客户端和硬件寿命从 open 到 close。
// close 先等待音频线程退出，再允许视频后端销毁共享系统资源。
struct cubee_audio_service;
int cubee_audio_service_open(const char *video_path, struct cubee_audio_service **service);
void cubee_audio_service_close(struct cubee_audio_service *service);

// cubee_audio_device 由主服务线程改变目标，采集线程只借用回调。
// 同一次 get_frame 总会 release，回调返回后不持有 SDK 内存。
// 参考回调借用成功写入 AO 的单声道 PCM，必须快速返回。
typedef void (*cubee_audio_reference_callback)(const int16_t *pcm, size_t points,
                                               uint64_t monotonic_us, void *user);
// 设备不保存房间身份或 Token。
// 同一实例只由服务线程改变目标。
// 采集线程借用稳定编码器。
// 失败由明确错误码向上传递。
// 销毁失败时仍保留资源所有权。
struct cubee_audio_device;
struct cubee_audio_device *cubee_audio_device_create(cubee_frame_callback callback, void *user);
int cubee_audio_device_set(struct cubee_audio_device *device, unsigned direction, int enabled,
                           uint32_t generation);
int cubee_audio_device_play(struct cubee_audio_device *device, uint32_t generation,
                            const unsigned char *packet, size_t size, uint32_t duration_us);
// 仅在返回故障时回填方向与代际；调用者据此区分共享 AI 和独立录音时钟故障。
int cubee_audio_device_fault(struct cubee_audio_device *device, unsigned *direction, uint32_t *generation);
int cubee_audio_device_reference(struct cubee_audio_device *device,
                                 cubee_audio_reference_callback callback, void *user);
int cubee_audio_device_destroy(struct cubee_audio_device *device);

#endif
