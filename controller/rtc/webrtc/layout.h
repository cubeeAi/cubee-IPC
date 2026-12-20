// 仅供 RTC 适配层在官方 SDK 与 SFU 之间保持媒体段身份。
// 该模块不接触设备授权、用户身份、UDP 套接字或媒体数据。
#ifndef CUBEE_SDP_LAYOUT_H
#define CUBEE_SDP_LAYOUT_H
#include <stddef.h>
#include <stdbool.h>

// 一个发布 Peer 包含两个备用视频位置、一个音频和数据通道。
// 同一条连接内只分配新位置，不重新使用其他媒体占用的 MID。
struct cubee_layout {
    unsigned mids[4],mid_mask,mid_count;
};

// 发布描述的输入来自 KVS。原地重排并保持初次协商的媒体编号。
int cubee_offer_order(struct cubee_layout *layout,char *sdp);
void cubee_disable_sources(char *sdp);

// 订阅端仅处理来自当前 SFU 的 Offer。超限时抽掉已经无接收价值的旧槽。
// 原始文本在构建 Answer 前必须保持不变。
int cubee_remote_offer(const char *offer,char *compact,size_t capacity,bool *trimmed);
// 按原有媒体段顺序恢复已拒绝的槽。使用端口零显式关闭这些旧订阅。
int cubee_remote_answer(const char *offer,char *answer,size_t capacity);
#endif
