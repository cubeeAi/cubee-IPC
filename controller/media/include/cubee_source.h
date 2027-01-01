// 只消费已有媒体服务的 .live 端点，不调用硬件或平台接口。
// 单消费者拥有连接的整个生命周期，内部线程负责持续取走编码帧。
#ifndef CUBEE_SOURCE_H
#define CUBEE_SOURCE_H

#include "cubee_frame.h"
#include "cubee_media.h"
#include <stdbool.h>

struct cubee_source;

// 打开私有 Unix 流并返回首个恢复帧，调用者必须事先完成授权。
// initial 仅借给本线程，激活或关闭之后不能再使用。
int cubee_source_open(struct cubee_source **out, const struct cubee_frame **initial,
                      const char *path, enum cubee_live_quality quality,
                      uint8_t kind, uint32_t duration_us);

// 发布准备结束后激活队列。仅接受新的解码恢复点，丢弃预热增量帧。
int cubee_source_activate(struct cubee_source *source);
// 仅在实际视频路径变化时通知副路，和下一次 IDR 合并发送。
void cubee_source_tcp_relay(struct cubee_source *source, bool relay);
// frame 为空表示暂时无帧。非空时在下一次读取前必须调用 release。
// idr 为真时合并一次关键帧请求，不阻塞当前读取者。
int cubee_source_next(struct cubee_source *source, bool idr, const struct cubee_frame **frame);
// 归还时不能留存载荷指针，生产线程可能立即覆盖对应内存。
void cubee_source_release(struct cubee_source *source);

// 中止读帧并等待线程退出。关闭完成后清空调用者句柄。
int cubee_source_close(struct cubee_source **source);

#endif
