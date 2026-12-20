// 仅 RTC 内部使用的发布接口，业务层只能操作已经复核授权的房间。
#ifndef CUBEE_PUBLISHER_H
#define CUBEE_PUBLISHER_H

#include "cubee_rtc.h"

// 连接与音视频轨道的所有权完全留在 WebRTC 实现内。
struct cubee_publisher;

// cubee_publisher_new 创建一个发布端。kind 为 CIPC 的 H.264 或 H.265。
// 配置仅来自已选档位；audio 必须先获得设备麦克风许可。
int cubee_publisher_new(struct cubee_publisher **out, uint8_t kind, uint16_t width,
                        uint16_t height, bool audio);

// cubee_publisher_close 关闭连接并等待依赖释放关联的轨道、定时器和数据通道。
int cubee_publisher_close(struct cubee_publisher **pub);

// 远端描述已应用且连接已建立时才能提交实际媒体。
bool cubee_publisher_ready(struct cubee_publisher *p);

// cubee_publish_frame 同步借用完整视频 AU 或标准 Opus 帧。通道未就绪时返回 -EAGAIN。
// 溢出和编码错误会要求下一帧重新携带参数集。
int cubee_publish_frame(struct cubee_publisher *pub, const struct cubee_frame *frame);
bool cubee_take_idr(struct cubee_publisher *pub);

#endif
