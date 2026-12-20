// 录像回放只依赖已核验的本地存储和本次授权的房间，不获取相机。
#ifndef CUBEE_PLAYBACK_H
#define CUBEE_PLAYBACK_H
#include "cubee_room.h"
#include <stdatomic.h>
struct cubee_storage_options;

// 会话参数在工作线程启动之前复制，不借用 MQTT 输入缓冲。
struct cubee_playback_scope {
    char viewer[257],id[257];
    // at_us 仅在带初始录像时使用。
    // until_us 每次请求都要复核，不依赖令牌剩余时间。
    int64_t at_us,until_us;
    // 该权限只覆盖历史录音。
    // 它不允许读取当前现场麦克风。
    bool audio;
};

// 时间使用精确到毫秒的 UTC 字符串，返回零表示边界非法。
int64_t cubee_playback_utc(const char *s);
bool cubee_playback_id(const char *id);

// 在观看工作线程运行。prepared 表示已入房且数据通道可用，不能视作首帧已发送。
// 返回前始终先回收读取者、音频进程及房间。
int cubee_playback_run(const struct cubee_admission *,const struct cubee_playback_scope *,
                       const struct cubee_storage_options *,const char *device,const char *executable,
                       atomic_bool *prepared,const atomic_bool *cancel);
#endif
