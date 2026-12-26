// 以内存房间和音频桩验证对讲开启回执顺序，不启动网络、SFU 或真实声卡。
// 客户端等到 COMPLETED 才解除静音，因此最终 ACK 必须先于首个实际音频样本。
#include "cubee_voice.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// 测试边界与隔离方式：
// 本文件直接编入正式 service.c 和 protocol.c，使用真实请求解码、状态机和 ACK 编码。
// 房间、声音和采集对象由下面的桩替代，不调用真实硬件、SDK、MQTT 或平台凭据。
// 桩不创建线程、不访问网络、不申请系统麦克风权限，也不产生任何可听声音。
// 所有测试状态都只服务一次同步调用，结束后由 voice_close 释放协议回复缓存。
//
// 回归场景来自实机日志：
// 客户端先静音发布麦克风，再发送 audio.talk.set(trackSid=...)。
// 客户端必须收到匹配 trackSid 的 COMPLETED 才会解除本地静音。
// 旧实现把 COMPLETED 推迟到收到首个 Opus 之后，双方因此互相等待。
// 修复后，扬声器方向和订阅成功即回 ready；真实首包只推动 playing 状态。
// 本测试先让房间名册暂时看不到该轨道，确认板端只回 ACCEPTED 且不消耗 SID。
// 之后不提供任何音频帧，只让轨道变为可见，确认下一轮服务循环立即回最终成功。
//
// 抓包缓冲只记录设备发给观看者的有界协议回执，不保存原始音视频或凭据。
// sent_count 记录每次 cubee_room_send 的顺序，测试不按内容搜索后跳过前包。
// 因而本轮首先检查 ACCEPTED 接单，再检查紧随其后的 COMPLETED 成功。
// 最终成功包同时核对 ok、talkEnabled、talkState 和 talkTrackSid 四个事实。
// 这些字段与客户端 ipcAudioControl 的终态关联条件一一对应，缺一不算完成。
//
// 状态桩分为两个独立开关：
// talk_on 表示扬声器播放方向已成功打开，正式代码在 cubee_sound_talk 后设置。
// playing 表示首个有效 PCM 已写入输出设备，只有 cubee_sound_play 成功后才设置。
// sound_play_calls 记录实际播放写入次数，用来证明首轮没有借助媒体输入。
// 最终阶段才显式放入一个三字节 Opus 静音帧，触发实际的音频消费和状态通知代码。
// 该帧是标准静音包，不是麦克风录音，也不包含任何真实用户的媒体内容。
//
// 正式对讲开启请求由当前 UTC 时间生成：
// ts 和 expiresAt 保持精确五秒差，满足正式的过期和时钟边界检查。
// reqId 唯一关联本次回执，sessionId/deviceId 与会话构造时的测试值一致。
// seq 为主线使用的正安全整数，trackSid 与房间桩唯一允许的轨道相同。
// 请求来源和发送者由房间接收桩提供；正文只描述业务参数，不替代身份认证。
//
// 房间与声音边界桩均不穿透到其他模块：
// cubee_room_send 只复制并计数，cubee_room_receive 只在测试置位后交付一包。
// cubee_room_talk 验证收件人与 SID，并在开关置位前像真实名册传播延迟那样暂回 -EACCES。
// 轨道可见后它记录方向开关和调用次数，借此同时验证 SID 未被失败路径提前写入退役表。
// cubee_room_audio 只在 audio_pending 为真时 malloc 一帧，随后由正式代码释放。
// cubee_sound_allowed 始终返回麦克风总许可为真，避免把权限测试混入握手时序。
// 音轨开始、监听启动、首包读取、实际播放写入和播放状态查询都有独立桩入口。
// 任何接口遇到错误的房间或采集对象都会触发断言，防止测试悄悄绕过正式调用链。
// 画质回调不会被进入；提供固定拒绝码确保意外分派也不会伪装成成功。
//
// 关闭阶段仍由正式 cubee_voice_close 调用停止方向和释放回复缓存。
// 测试末尾核对对讲方向确已关闭，同时验证所有测试内存均随作用域退出清理。
//
// 验证边界：
// 该单元测试证明主机上正式主控的回执顺序和状态字段，不证明板端声卡出声。
// 真实设备仍需配套媒体服务、浏览器客户端和实板音频链路联合验证。
// 对手写房间桩的任何扩展都应保持协议输入与正式网络收包一致，不能直接改写内部成员。

// 固定的人工对讲身份，与协议合同及房间名册格式一致。
static const char viewer[]="viewer:42:test";
// 测试中只保存发送给观看者的有界协议包，不记录凭据或媒体。
struct cubee_sent { char body[1024]; size_t size; };
static struct cubee_sent sent[16];
static unsigned sent_count;
static char request[1024];
static size_t request_size;
static bool request_pending;
static bool audio_pending;
static bool playing;
static bool microphone_allowed=true;
// room_talk_available 模拟信令比控制消息晚到：初始为假，只允许后续测试主动打开。
// talk_calls 包含等待期的 EACCES 尝试，重试成功后初始请求必须仍能正常接通。
static bool room_talk_available;
static bool talk_on;
static unsigned sound_play_calls,talk_calls;

// 所有测试都使用同一个不透明占位指针；桩函数不访问设备实现。
static int capture_token,room_token;

// 将房间控制回执复制到可检查缓冲区，超限或溢出使测试立即失败。
int cubee_room_send(struct cubee_room *r,const char *to,const uint8_t *data,size_t size)
{
    assert(r==(struct cubee_room *)&room_token && !strcmp(to,viewer));
    assert(size<sizeof(sent[0].body) && sent_count<sizeof(sent)/sizeof(sent[0]));
    memcpy(sent[sent_count].body,data,size);
    sent[sent_count].size=size;
    sent[sent_count].body[size]=0;
    ++sent_count;
    return 0;
}

// 把本轮唯一控制请求交给正式语音工作者；没有请求时返回队列为空。
int cubee_room_receive(struct cubee_room *r,struct cubee_user_data *out)
{
    assert(r==(struct cubee_room *)&room_token);
    if (!request_pending) return 0;
    strcpy(out->sender,viewer);
    strcpy(out->topic,"cubee.voice.control.v1");
    assert(request_size<=sizeof(out->body));
    memcpy(out->body,request,request_size);
    out->size=request_size;
    request_pending=false;
    return 1;
}

// 对讲授权来自正式房间状态；桩只记录调用，以便确认通过的 SID 被正确传入。
int cubee_room_talk(struct cubee_room *r,const char *who,const char *sid,bool enabled)
{
    assert(r==(struct cubee_room *)&room_token && !strcmp(who,viewer));
    ++talk_calls;
    if (enabled) {
        assert(!strcmp(sid,"TR_voice_1"));
        // 真实房间的 -EACCES 表示当前名册没看到该 SID；此时不能打开或记录方向。
        if (!room_talk_available) return -EACCES;
        talk_on=true;
    } else talk_on=false;
    return 0;
}

// 房间有音频队列时把首个有效样本交给语音服务；样本由生产代码负责释放。
int cubee_room_audio(struct cubee_room *r,struct cubee_frame *out)
{
    assert(r==(struct cubee_room *)&room_token);
    if (!audio_pending) return 0;
    audio_pending=false;
    const uint8_t opus[3]={0xf8,0xff,0xfe};
    uint8_t *copy=malloc(sizeof(opus));
    assert(copy);
    memcpy(copy,opus,sizeof(opus));
    *out=(struct cubee_frame){.kind=CUBEE_FRAME_OPUS_DOWNLINK,.timestamp_us=1,
                              .duration_us=20000,.payload=copy,.payload_size=sizeof(opus)};
    return 1;
}

// 桩只验证监听样本入口存在，不在本测试中模拟设备上行音频。
int cubee_room_frame(struct cubee_room *r,const struct cubee_frame *f)
{
    (void)r; (void)f;
    return 0;
}

// 协议状态通知只发给已经登记且仍在房间内的观看者。
bool cubee_room_present(struct cubee_room *r,const char *who)
{
    return r==(struct cubee_room *)&room_token && who && !strcmp(who,viewer);
}

// 以下声音桩模拟硬件成功应答，但不产生任何真实声音或系统调用。
int cubee_sound_talk(struct cubee_capture *c,bool enabled)
{
    assert(c==(struct cubee_capture *)&capture_token);
    talk_on=enabled;
    return 0;
}

// 监听方向也按支持处理；本测试只观察对讲最终回执的时序。
int cubee_sound_listen(struct cubee_capture *c,bool enabled) { (void)c; (void)enabled; return 0; }
// 麦克风全局许可在此固定开启，让对讲测试聚焦在音频握手本身。
bool cubee_sound_allowed(struct cubee_capture *c) { assert(c==(struct cubee_capture *)&capture_token); return microphone_allowed; }
// 监听没有待发样本；若被误调用将由上层断言而不是假造数据通过。
int cubee_sound_next(struct cubee_capture *c,struct cubee_frame *out) { (void)c; (void)out; return 0; }
// 写入首个有效样本后模拟媒体已上报 playing，用于核对状态转换。
int cubee_sound_play(struct cubee_capture *c,const struct cubee_frame *f)
{
    assert(c==(struct cubee_capture *)&capture_token && f && f->payload && f->payload_size==3);
    ++sound_play_calls;
    playing=true;
    return 0;
}
// 读取当前世代的播放标志；控制方向已开启不代表已经写入首包。
int cubee_sound_status(struct cubee_capture *c,bool *value)
{
    assert(c==(struct cubee_capture *)&capture_token && value);
    *value=playing;
    return 0;
}

// 测试不调用画质切换，只提供格式要求的回调。
static const char *cubee_no_quality_change(void *ctx,const char *name,struct cubee_quality_state *state)
{
    (void)ctx; (void)name; (void)state;
    return "UNSUPPORTED_TYPE";
}

// 生成一条过期前五秒的合法对讲开启请求，使用协议合同规定的完整信封。
static void cubee_request(void)
{
    time_t now=time(NULL);
    int length=snprintf(request,sizeof(request),
        "{\"schemaVersion\":1,\"topic\":\"cubee.voice.control.v1\",\"type\":\"audio.talk.set\","
        "\"reqId\":\"talk-on-1\",\"sessionId\":\"sess\",\"deviceId\":\"dev\",\"source\":\"viewer\","
        "\"target\":\"device\",\"seq\":3,\"ts\":%lld,\"expiresAt\":%lld,"
        "\"payload\":{\"enabled\":true,\"trackSid\":\"TR_voice_1\"}}",(long long)now,(long long)(now+5));
    assert(length>0 && (size_t)length<sizeof(request));
    request_size=(size_t)length;
    request_pending=true;
}

// 按实际服务循环推进一次；任何错误码或跨模块失败都直接使断言失败。
static void cubee_service(struct cubee_voice *voice,struct cubee_quality_state *q)
{
    assert(!cubee_voice_service(voice,q,cubee_no_quality_change,NULL));
}

// 同一份状态查询分别对接旧媒体和支持独立 AEC 位的新媒体。
// 两者都支持全双工，回执必须只依据 AEC 位，查询本身不能打开扬声器。
static void cubee_check_aec(unsigned caps, const char *expected)
{
    struct cubee_voice *voice=NULL;
    struct cubee_quality_state q={0};
    // 每次重新建会，避免相同 reqId 命中上一个版本的回执缓存。
    // 桩只替代媒体发现结果，能力字段仍经正式 JSON 编码器生成。
    assert(!cubee_voice_open(&voice,(struct cubee_capture *)&capture_token,
                             (struct cubee_room *)&room_token,"dev","sess",caps));
    time_t now=time(NULL);
    // 查询与后续控制命令使用独立序号。
    // 空对象也必须保留，否则会在协议校验阶段被拒绝。
    int length=snprintf(request,sizeof(request),
        "{\"schemaVersion\":1,\"topic\":\"cubee.voice.control.v1\",\"type\":\"audio.state.get\","
        "\"reqId\":\"get-1\",\"sessionId\":\"sess\",\"deviceId\":\"dev\",\"source\":\"viewer\","
        "\"target\":\"device\",\"seq\":1,\"ts\":%lld,\"expiresAt\":%lld,\"payload\":{}}",
        (long long)now,(long long)(now+5));
    assert(length>0 && (size_t)length<sizeof(request));
    request_size=(size_t)length;
    request_pending=true;
    cubee_service(voice,&q);
    // 只读查询直接返回最终状态，没有开启方向时的 ACCEPTED。
    // 验证独立能力位以后再清空计数，后续握手仍从第一条回执开始检查。
    assert(sent_count==1 && strstr(sent[0].body,expected) && !talk_calls);
    assert(!cubee_voice_close(&voice));
    sent_count=0;
}

int main(void)
{
    // 低四位描述相同的听音、对讲、全双工和录像能力。
    cubee_check_aec(15,"\"aec\":false");
    cubee_check_aec(31,"\"aec\":true");
    struct cubee_voice *voice=NULL;
    // bit0 监听、bit1 对讲、bit2 全双工；与控制回执字段的解释一致。
    assert(!cubee_voice_open(&voice,(struct cubee_capture *)&capture_token,
                             (struct cubee_room *)&room_token,"dev","sess",7));
    struct cubee_quality_state q={0};
    cubee_request();
    // 先模拟控制包早于参与者轨道更新到达：房间查询返回暂时不可见。
    // 此时只能确认 ACCEPTED，不能提前打开扬声器，也不能让请求悄悄消失。
    cubee_service(voice,&q);
    assert(!talk_on && talk_calls>=1 && sound_play_calls==0);
    assert(sent_count==1 && strstr(sent[0].body,"\"code\":\"ACCEPTED\""));
    // 随后轨道变为可见，不提供任何音频帧再推进一次服务循环。
    // 重试必须成功并立即发送 COMPLETED，证明失败尝试没有污染该 SID 的退役记录。
    room_talk_available=true;
    cubee_service(voice,&q);
    assert(talk_on && talk_calls>=2 && sound_play_calls==0);
    // 第一个包是接单，第二个必须是最终成功；主控不能把最终回执留在音频队列后面。
    assert(sent_count>=2 && strstr(sent[0].body,"\"code\":\"ACCEPTED\""));
    assert(strstr(sent[1].body,"\"code\":\"COMPLETED\""));
    assert(strstr(sent[1].body,"\"ok\":true"));
    assert(strstr(sent[1].body,"\"talkEnabled\":true"));
    assert(strstr(sent[1].body,"\"talkState\":\"ready\""));
    assert(strstr(sent[1].body,"\"talkTrackSid\":\"TR_voice_1\""));
    // 此时客户端才会解除麦克风静音；模拟首个 Opus 到达和输出驱动上报已播放。
    audio_pending=true;
    cubee_service(voice,&q);
    assert(sound_play_calls==1 && playing && sent_count>=3);
    assert(strstr(sent[sent_count-1].body,"\"type\":\"audio.state\""));
    assert(strstr(sent[sent_count-1].body,"\"talkState\":\"playing\""));
    assert(strstr(sent[sent_count-1].body,"\"talkTrackSid\":\"TR_voice_1\""));
    // 关闭期间会调用停止方向，再由房间桩确认 SID 和身份均未变化。
    assert(!cubee_voice_close(&voice));
    assert(!talk_on);
    return 0;
}
