// 控制消息与回复按最多八名参与者、两类业务及一分钟窗口分开保存。
#ifndef CUBEE_VOICE_PRIVATE_H
#define CUBEE_VOICE_PRIVATE_H
#include "cubee_voice.h"
#include "json_fields.h"
#define CUBEE_VOICE_TOPIC "cubee.voice.control.v1"

// 先解码为规范化字段，JSON 的键顺序不会破坏同一命令的重放。
struct cubee_voice_request {
    // sender 取自房间，不取自 payload。
    // value 只有明确的画质名或允许的轨道标识两种含义。
    char sender[257], id[40], kind[32], value[100];
    // 观看者序号与设备的输出序号相互独立。
    // 原始时间值用于检查重放请求是否完全一致。
    uint64_t seq;
    double ts, expires;
    bool enabled;
};

// 缓存最新阶段的完整回复，冲突请求不覆盖成功记录。
struct cubee_voice_reply {
    struct cubee_voice_request request;
    // 缓存最多保留一分钟。
    // wire 保存已经序列化过的最后一阶段回执。
    double created;
    char *wire;
};

// 每一类请求都独立限制并发观看人数。
// 记录水位直到本次会话结束。
struct cubee_controls {
    struct cubee_voice_reply replies[32];
    char viewer[8][257];
    uint64_t seq[8], response;
};

// 所有状态均由同一会话工作者访问，不跨房间继承轨道或请求号。
struct cubee_voice {
    struct cubee_capture *capture;
    struct cubee_room *room;
    // 这两个标识均由观看槽持有。
    // 错误码只引用本模块内部字符串常量。
    const char *device,*session,*error;
    unsigned caps, used_count;
    bool microphone,listen,talk,playing;
    // 设备麦克风发布在拿到首个有效样本前保留 ACCEPTED。
    // 对讲轨道尚未出现在名册时也保留请求引用，由后续服务循环重试。
    struct cubee_voice_reply *listening[8],*talking[8];
    // 待确认请求是对回复表中已登记条目的引用。
    // 关闭或撤销对应方向前必须先结束这些等待者。
    unsigned mic_pending,talk_pending;
    double mic_limit;
    // 同一时刻只允许一个发话身份。
    // 使用过的 SID 退休后不能再次打开。
    char talker[257],sid[100],used[64][100];
    struct cubee_controls audio, quality;
    // 接收区可以反复使用。
    // 请求进入待确认列表前必须复制所有必要字段。
    struct cubee_user_data input;
};

// 空指针表示消息不可回复；空字符串表示合法请求，其他返回值为业务拒绝码。
const char *cubee_voice_decode(struct cubee_voice *,struct cubee_voice_request *);
// 状态广播只发给本房间完成语音请求校验的参与者。
int cubee_voice_state(struct cubee_voice *);
int cubee_voice_ack(struct cubee_voice *,const struct cubee_voice_request *,const char *code,
                    const struct cubee_quality_state *quality,struct cubee_voice_reply *save);
double cubee_voice_now(void);
#endif
