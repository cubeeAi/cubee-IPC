// 负责一次 LiveKit 观看授权和发布连接。房间由单一工作者串行操作。
// 上层负责主动取消和硬件许可，SDK 回调不操作平台或设备。
#ifndef CUBEE_ROOM_H
#define CUBEE_ROOM_H

#include "cubee_rtc.h"
#include <time.h>

// 平台授权传入的借用值。expires 是解析后的 UTC 秒。
// ca 指向本地受信任根，不能从远程控制消息读取。
struct cubee_admission {
    const char *url, *token, *room, *identity, *session, *ca;
    time_t expires;
    // 观看授权到期后必须停止投递。零表示未提供独立的观看时限。
    time_t active_until;
    // 仅直播的受信策略。空观看者沿用原来的单路 SFU 发布。
    // 数组随本次授权复制，不借用 MQTT 报文的生命周期。
    char direct_viewer[257], direct_stun[32];
};

struct cubee_room;

// 直播已通过授权后，可与首个编码帧并行建立信令。授权在 finish 返回前保持有效。
// 返回空指针表示没有可用的并行资源，finish 仍可沿用串行建连。
struct cubee_dial;
struct cubee_race;
// 直播分离两路协商，SFU 工作线程只借用授权至 pending 结束，永远不访问采集队列。
struct cubee_race *cubee_race_start(struct cubee_dial *,const struct cubee_frame *,bool);
bool cubee_race_pending(struct cubee_race *);
int cubee_race_step(struct cubee_race *,struct cubee_room **);
bool cubee_race_idr(struct cubee_race *);
int cubee_race_frame(struct cubee_race *,struct cubee_room *,const struct cubee_frame *,bool *);
int cubee_race_lost(struct cubee_race *,struct cubee_room **,int);
int cubee_race_close(struct cubee_race **);

// 可选副路预览仅在观看工作者内借用新帧。回调退出前必须归还采集槽。
typedef int (*cubee_preview_fn)(void *,struct cubee_room *,bool);
void cubee_dial_preview(struct cubee_dial *,void *,cubee_preview_fn);
void cubee_room_preview_frame(struct cubee_room *,const struct cubee_frame *);
struct cubee_dial *cubee_room_dial(const struct cubee_admission *auth);

// 每次 dial 必须配对一次 finish，包含取流失败的路径。错误时释放未接管的信令。
// 只有真实关键帧、身份和发布许可全部就绪后，直播才能发轨。
int cubee_room_finish(struct cubee_room **out, const struct cubee_admission *auth,
                      const struct cubee_frame *first, bool audio, struct cubee_dial *dial, int source_rc);

// cubee_room_open 核对实际房间与身份，使用恢复帧的真实规格发起发布。
// 仅在轨道回执和握手均成功后交付句柄。不得在网络回调内调用。
// first 为空时仅建立可靠数据连接。
// 后续回放收到真实恢复帧后再申请媒体轨道。
int cubee_room_open(struct cubee_room **out, const struct cubee_admission *auth,
                    const struct cubee_frame *first, bool audio);

// cubee_room_service 处理一次有界的信令接收以及到期的心跳。
// 失败表示本次授权已不可继续使用，调用方应立即停止发帧并关闭。
int cubee_room_service(struct cubee_room *room, int timeout_ms);

// cubee_room_service_live 额外检查直播观看者，空房超时返回 -ENOTCONN。
// 直播暂停期间仍要调用。回放、导出和其他数据房间使用各自的授权期限。
int cubee_room_service_live(struct cubee_room *room, int timeout_ms);

// cubee_room_frame 同步借用完整帧，返回发布端实际结果。
int cubee_room_frame(struct cubee_room *room, const struct cubee_frame *frame);

// 以下接口只向当前观看工作者暴露已确认的轨道和刷新信号。
// 轨道 SID 归房间持有，不能保留到关闭之后。
const char *cubee_room_video_sid(const struct cubee_room *room);
const char *cubee_room_audio_sid(const struct cubee_room *room);
bool cubee_room_idr(struct cubee_room *room);
// SFU 实际承担视频且选中了 TCP 中继时，副路使用受限码率。
bool cubee_room_tcp_video(const struct cubee_room *room,const struct cubee_race *race);

// cubee_room_send 仅投递给经过当前参与者列表复核的单个观看者。
int cubee_room_send(struct cubee_room *room, const char *viewer, const uint8_t *data, size_t size);

// 接收者只读取通过参与者身份验证的数据，每次复制一包。
// 返回 1 表示有数据，0 表示队列为空，负数表示失败。
struct cubee_user_data {
    char sender[257], topic[129];
    uint8_t body[16384];
    size_t size;
};
int cubee_room_receive(struct cubee_room *, struct cubee_user_data *out);
// 首次下发回放状态时，优先等待 SFU 确认观看端传输已活跃。
bool cubee_room_active(struct cubee_room *r,const char *viewer);
bool cubee_room_present(struct cubee_room *, const char *viewer);
// 限制回放订阅者。只能在首条轨道发布之前执行。
int cubee_room_restrict(struct cubee_room *room,const char *viewer);
// data 封装定向 UserPacket，packet 接收已序列化的 LiveKit DataPacket。
int cubee_room_data(struct cubee_room *, const char *viewer, const char *topic,
                    const uint8_t *data, size_t size);
// 获取下一条可靠消息的序号。读取和提交都必须由同一工作线程完成。
int cubee_room_sequence(struct cubee_room *,uint32_t *next);
int cubee_room_packet(struct cubee_room *, const uint8_t *protobuf, size_t size);

// 同编码切换档位由恢复帧更新尺寸；回放可以在数据连接建立后再增加真实轨道。
// 暂停和切换录像时撤销上一代轨道，保留已建立的数据通道。
int cubee_room_pause(struct cubee_room *);
int cubee_room_tracks(struct cubee_room *,const struct cubee_frame *first,bool audio);
// 隐私切换后重新发布实时轨道，保留实时来源名称与原房间授权。
int cubee_room_live_tracks(struct cubee_room *,const struct cubee_frame *first,bool audio);
// 切档须完成新轨确认并交付首个 IDR 后才可返回成功。
int cubee_room_switch(struct cubee_room *,const struct cubee_frame *first);
int cubee_room_resize(struct cubee_room *,const struct cubee_frame *first);
// 只订阅已授权观看者的指定音轨，取消后停止交付尚未消费的数据。
int cubee_room_talk(struct cubee_room *,const char *viewer,const char *sid,bool enabled);
int cubee_room_audio(struct cubee_room *,struct cubee_frame *out);

// cubee_room_close 关闭信令并释放传输资源，幂等且不复用短期授权。
int cubee_room_close(struct cubee_room **room);

#endif
