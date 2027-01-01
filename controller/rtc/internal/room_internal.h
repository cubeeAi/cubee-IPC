// 信令与传输的内部约定。只有通过房间身份核对后才能配置平台 ICE。
#ifndef CUBEE_ROOM_INTERNAL_H
#define CUBEE_ROOM_INTERNAL_H

#include "publisher.h"
// 接口仅供内部的房间和网络工作者使用。
// 避免在业务头文件公开 SDK 特有的内存布局。
#include "livekit_rtc.pb.h"

struct cubee_ice_config;
// 只在入房校验以后展开 ICE 配置。各字段借用当前响应或本次直播授权。
// 发布与语音连接都完成初始化后，调用者才能释放响应。
int cubee_room_ice(struct cubee_ice_config *ice, const livekit_pb_join_response_t *join,
                   const char *stun);

// 交付服务器增量候选并查询已经协商的连接状态，调用者持有发布端。
int cubee_trickle(struct cubee_publisher *p, livekit_pb_trickle_request_t *t);
// SDP 字符串归解码后的应答所有，仅借用到本次调用结束。
int cubee_answer(struct cubee_publisher *p, const livekit_pb_session_description_t *answer);

// 核对 SFU 订阅通知与当前发布 SID，不改变发布或订阅授权。
int cubee_video_subscribed(const uint8_t *buf,size_t size,const char *sid);

// 只解析官方生成绑定中被裁剪的 track_published 消息。
// 其他响应返回 -ENOMSG，畸形或轨道不匹配时禁止进入已发布状态。
int cubee_publication(const uint8_t *buf, size_t size, bool *audio, char sid[64]);

// cubee_track_request 编码官方 SignalRequest.add_track，cid 与 SDP trackId 相同。
// 返回零时 written 为使用字节数，调用方负责将数据交给信令传输。
int cubee_track_named(struct cubee_publisher *,bool audio,bool playback,uint8_t *,size_t,size_t *);
int cubee_track_request(struct cubee_publisher *pub, bool audio, uint8_t *buf,
                        size_t capacity, size_t *written);

// 按连接角色编码待发候选，未就绪与收集完成分别返回 -EAGAIN、-ENODATA。
int cubee_local_trickle(struct cubee_publisher *pub, bool subscriber, uint8_t *buf, size_t capacity, size_t *written);

// cubee_offer 生成发布端的 SignalRequest.offer。gather=false 仅作离线诊断。
// 真实协商使用有界 ICE 收集，不添加隐式 STUN 或 TURN。
int cubee_offer(struct cubee_publisher *pub, bool gather, uint8_t *buf,
                size_t capacity, size_t *written);

// cubee_send_control 向已复核仍在当前会话的观看者发送可靠的定向回执。
// session 和 viewer 均来自信令层，禁止以业务 JSON 声明替代授权结果。
// 本接口再次核对目标格式与会话后缀，禁止空目的地退化为广播。
int cubee_send_control(struct cubee_publisher *pub, const char *session, const char *viewer,
                       const uint8_t *payload, size_t size);

// 仅供已经核验观看者的调用者使用，buf 只在同步封包期间借用。
int cubee_send_user(struct cubee_publisher *p,const char *viewer,const char *topic,
                    const uint8_t *data,size_t size,uint8_t *buf,size_t capacity);

bool cubee_mic_source(const uint8_t *buf,size_t size,bool joining,const char *sid);
#endif
