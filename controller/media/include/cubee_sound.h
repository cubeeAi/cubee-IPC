// 音频复用服务只允许同一时刻一个远端对讲者、一个监听输入和一个本地录音。
#ifndef CUBEE_SOUND_H
#define CUBEE_SOUND_H
#include "cubee_capture.h"

// 调用者在已获得观看租约的前提下查询能力。bit0 监听、bit1 对讲、bit2 全双工、bit3 AAC。
int cubee_sound_capabilities(struct cubee_capture *, unsigned *caps);
// 变更方向时递增代号并清理在途数据，硬件确认前不得视为生效。
int cubee_sound_listen(struct cubee_capture *, bool enabled);
int cubee_sound_talk(struct cubee_capture *, bool enabled);
bool cubee_sound_allowed(struct cubee_capture *);

// 监听读取不阻塞，返回 1 时由调用者 free 帧载荷，0 表示当前无帧。
// 对讲发送仅允许标准 Opus，由工作线程调用，禁止在 SDK 回调内写音频设备。
int cubee_sound_next(struct cubee_capture *, struct cubee_frame *out);
int cubee_sound_play(struct cubee_capture *, const struct cubee_frame *);
// playing 必须来自本世代硬件事件。
// 没有有效连接时返回负错误码。
int cubee_sound_status(struct cubee_capture *, bool *playing);
unsigned cubee_sound_duration(const uint8_t *data, size_t size);
#endif
