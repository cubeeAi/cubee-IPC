// 观看命令只能来自已认证的设备下行。解码结果不代表硬件许可。
// 上层仍负责摄像头总开关、操作幂等、观看槽和会话生命周期。
#ifndef CUBEE_ADMISSION_H
#define CUBEE_ADMISSION_H

#include "cubee_room.h"
#include "cubee_playback.h"
#include "cubee_message.h"

// 一次 startLive 请求持有自己的凭据副本，可以脱离 MQTT 接收区。
// 这些字段只允许留在内存中，不能写入状态日志或诊断输出。
// 包含内部字符串引用，创建完成后禁止按值复制。
struct cubee_watch {
    struct cubee_admission auth;
    char request[257], session[129], room[263], identity[136];
    char url[2049], token[8193];
    uint8_t kind;
    // 回放与直播共享同一个观看槽，授权用途不可互换。
    bool playback;
    struct cubee_playback_scope scope;
};

// cubee_watch_decode 只接受所属设备的直播授权。ca 是设备本地路径。
// 调用者应在读取下一条 MQTT 消息之前完成解码。
// 返回零后，使用者需要在入房结束或操作取消时销毁凭据。
int cubee_watch_decode(struct cubee_watch **out, const struct cubee_message *msg,
                       const char *device, const char *ca);

// stopLive 只允许携带会话编号，不允许传入新的凭据或档位。
// 成功时写入调用者拥有的缓冲，调用者负责与当前观看身份比较。
int cubee_stop_decode(char session[129], const struct cubee_message *msg);

// cubee_watch_release 擦除本次授权并清空调用方引用。
void cubee_watch_release(struct cubee_watch **watch);

#endif
