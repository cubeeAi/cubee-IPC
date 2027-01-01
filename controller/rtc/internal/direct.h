// 单观看会话的可选视频直连。调用均来自房间工作者，不在 SDK 回调切换媒体。
#ifndef CUBEE_DIRECT_H
#define CUBEE_DIRECT_H
#include "cubee_room.h"
#include "publisher.h"

// 使用独立版本的可靠主题，语音和清晰度合同不解析这些报文。
#define CUBEE_DIRECT_TOPIC "cubee.ipc.direct.v1"
struct cubee_direct;
struct cubee_signal;
// 临时信令借用当前空闲的房间缓冲。预览从第一个新鲜关键帧起发送。
void cubee_direct_poll(struct cubee_direct *,struct cubee_signal **,uint8_t *,int64_t);
bool cubee_direct_preview(struct cubee_direct *,const char *,const char *,int64_t);
// 返回等待、双发、已提交或负错误，独立控制永远不依赖房间名册。
int cubee_direct_lease(struct cubee_direct *,struct cubee_signal **,uint8_t *,int64_t);
struct cubee_direct *cubee_direct_adopt(struct cubee_direct **,struct cubee_room *);
bool cubee_direct_deliver(struct cubee_direct *,const struct cubee_frame *);
void cubee_direct_video(struct cubee_direct *,const struct cubee_frame *);

// 复制协商需要的格式和授权，硬件帧及其负载仅在调用期间借用。
struct cubee_direct *cubee_direct_new(struct cubee_room *, const struct cubee_admission *,
                                      const struct cubee_frame *, const char *profile);
// 调用方传入名册中唯一可订阅并可发数据的观看者，换 SID 必须重新走 SFU。
void cubee_direct_tick(struct cubee_direct *, const char *viewer, const char *sid, int64_t now);
// 数据已经过房间来源校验，仍要校验指定观看者、尝试号与实际轨道。
void cubee_direct_receive(struct cubee_direct *, struct cubee_user_data *, int64_t now);
// 返回值只描述原有发布路径，直连故障不能向上传播成整场观看失败。
int cubee_direct_frame(struct cubee_direct *, struct cubee_publisher *, const struct cubee_frame *);
// 与原始发布端共用同一个关键帧请求出口。
bool cubee_direct_idr(struct cubee_direct *);
// 只有收到直连提交后才停止 SFU 视频。
bool cubee_direct_committed(const struct cubee_direct *);
// 停用后同一观看不再探测，失败的 SDK 回收保留句柄供房间关闭重试。
void cubee_direct_stop(struct cubee_direct *);
int cubee_direct_close(struct cubee_direct **);
#endif
