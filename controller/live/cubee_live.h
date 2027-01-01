// 直播副路的消费者，复用 cubee-media 的私有 Unix 流和现有档位协议。
// 不打开 MPP 通道，主录像和检测仍归媒体服务管理。
#ifndef CUBEE_LIVE_H
#define CUBEE_LIVE_H

#include "cubee_room.h"
#include "cubee_media.h"
#include "cubee_view.h"

struct cubee_live;

// cubee_live_start 在已授权后连接本机副路，校验实际首帧并建立发布房间。
// path 为主媒体 socket 路径，副路固定追加 .live，不能由远程消息选择。
// duration_us 来自当前档位标称帧时长，audio 仅在已取得许可时传 true。
int cubee_live_start(struct cubee_live **out, const struct cubee_admission *auth,
                     const struct cubee_view_options *o,uint8_t kind,const char *session);

// 隐私事务只保留原授权的信令连接，恢复时重新确认轨道和关键帧。
int cubee_live_pause(struct cubee_live *);
int cubee_live_resume(struct cubee_live *);

// 仅在异步入房线程仍借用观看授权时返回真。
bool cubee_live_pending(struct cubee_live *live);

// cubee_live_step 每轮推进信令和至多一帧视频。无帧可用时正常返回。
// published 只在本轮成功提交视频时为真。负值表示本次观看必须结束。
int cubee_live_step(struct cubee_live *live, bool *published);

// cubee_live_room 仅向当前串行工作者借出句柄，供授权音频和控制回执共用。
// 句柄不能独立关闭，也不得被网络回调或另一观看持有。
struct cubee_room *cubee_live_room(struct cubee_live *live);

// cubee_live_stop 先停止读帧，等待后台释放所有缓冲引用，再释放房间。
int cubee_live_stop(struct cubee_live **live);

#endif
