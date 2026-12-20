// 本头文件定义进程内帧视图与 采集进程与主控间线协议的公共常量。
// 线格式使用固定偏移和小端整数，不能依赖结构体对齐。
// 与 主控 controller/media/video.c 修改时须同步核对版本和类型。
#ifndef CUBEE_FRAME_H
#define CUBEE_FRAME_H

#include <stddef.h>
#include <stdint.h>

// cubee_frame_kind 区分视频、音频上下行和请求关键帧。
// 枚举存在不代表音频后端已实现；未接通能力须返回错误。
enum cubee_frame_kind {
    CUBEE_FRAME_H264 = 1,
    CUBEE_FRAME_OPUS_UPLINK = 2,
    CUBEE_FRAME_OPUS_DOWNLINK = 3,
    CUBEE_FRAME_REQUEST_KEYFRAME = 4,
    // 在视频端点传 H.265；音频端点同值保留给本地控制。
    CUBEE_FRAME_H265 = 5
};

// 头长、版本、关键帧标志和载荷预算是两端共同的协议边界。
// 控制消息使用同一帧头，关键帧请求不携带载荷。
enum {
    CUBEE_FRAME_HEADER_SIZE = 32,
    CUBEE_FRAME_VERSION = 1,
    CUBEE_FRAME_FLAG_KEYFRAME = 1,
    CUBEE_FRAME_MAX_PAYLOAD = 2 * 1024 * 1024
};

/* Native view only: never memcpy this struct as a wire header. */
/* Payload is borrowed until the callback returns; the receiver copies if needed. */
// cubee_frame 是回调期间借用的数据，不是可直接发送的线头。
// 保存到异步队列前必须复制载荷，不能延长 SDK 缓冲区借用期。
struct cubee_frame {
    // kind 必须是上述协议类型之一。
    uint8_t kind;
    // flags 的关键帧位要求完整 IDR 与对应编码的恢复参数集。
    uint16_t flags;
    // timestamp_us 使用采集端单调时钟，单位为微秒。
    uint64_t timestamp_us;
    // duration_us 是完整 access unit 的时长，不是某个 NAL 的时长。
    uint32_t duration_us;
    uint16_t width;
    uint16_t height;
    // payload 只在回调返回前有效，接收者不得释放它。
    const uint8_t *payload;
    // payload_size 为有效载荷字节数，发送前须校验预算。
    size_t payload_size;
};

// cubee_frame_callback 同步消费一帧，返回零表示接纳成功。
// 非零通知后端当前帧未交付，应进入关键帧恢复流程。
typedef int (*cubee_frame_callback)(const struct cubee_frame *frame, void *user);

#endif
