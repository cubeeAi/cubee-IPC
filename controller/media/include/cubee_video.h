// 主控在视频 Unix 流与 RTC 发布之间的输入边界。
// 调用方拥有接收区，下一次读帧才会覆盖其中的 AU。
#ifndef CUBEE_VIDEO_H
#define CUBEE_VIDEO_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "cubee_frame.h"

// 与媒体服务通用的 2 MiB 上限分开，直播只接受至多 512 KiB。
enum { CUBEE_VIDEO_LIMIT = 512 * 1024 };

// cubee_video_info 保存当前 AU 的恢复参数。AVC 的 profile 从实际 SPS 读取。
// HEVC 和没有 SPS 的普通帧让 profile 为空。
struct cubee_video_info {
    char profile[7];
};

// cubee_inspect_video 验证 Annex B 和恢复标记，不解码图像。
// 返回零或负 errno。可选的 info 仅在成功后更新。
int cubee_inspect_video(const struct cubee_frame *frame, struct cubee_video_info *info);

// cubee_read_video 在绝对单调时钟期限内拼装一帧，仅用于 CIPC 视频端点。
// 消费任何字节后若发生错误，调用者须关闭流，禁止在残缺帧中重新寻找魔数。
// 返回的 payload 指向调用方提供的 buffer，函数不接管 fd。
int cubee_read_video(int fd, const struct timespec *deadline, uint8_t *buffer,
                     size_t capacity, struct cubee_frame *out);

#endif
