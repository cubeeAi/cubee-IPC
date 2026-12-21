// 语音控制与画质共用官方业务主题，但有独立序号和请求缓存。
#ifndef CUBEE_VOICE_H
#define CUBEE_VOICE_H
#include "cubee_sound.h"
#include "cubee_room.h"

struct cubee_voice;
// 画质事实由直播模块填写。轨道 SID 归房间持有。
// 状态中的 generation 只在切换成功后递增。
// 失败回执保留旧档位的实际参数。
struct cubee_quality_state {
    const char *quality, *sid, *codec;
    unsigned width, height, fps;
    uint64_t generation;
};

// 画质变更请求成功或恢复后返回业务结果。
// 恢复也失败时返回 NULL，由观看线程终止发布。
typedef const char *(*cubee_switch_quality)(void *context,const char *name,struct cubee_quality_state *state);

// 构造时借用的字符串和设备指针必须覆盖整个房间生命周期。
// 语音处理仅从观看工作者串行调用，不持有网络回调中的内存。
int cubee_voice_open(struct cubee_voice **out,struct cubee_capture *,struct cubee_room *,
                     const char *device,const char *session,unsigned caps);
int cubee_voice_service(struct cubee_voice *,struct cubee_quality_state *,cubee_switch_quality,void *context);
// 采集重建前关闭本次监听和对讲，保留会话的请求去重及退役轨道记录。
int cubee_voice_pause(struct cubee_voice *);
// 释放前关闭当前观看的音频方向，不停止本地录音。
int cubee_voice_close(struct cubee_voice **out);
#endif
