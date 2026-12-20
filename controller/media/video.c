// 只从独立视频端点读取完整 AU，不能把音频控制的同编号类型当成 HEVC。
// 每个连接只由一个读取者消费，帧头与载荷共用同一个截止时间。
#define _POSIX_C_SOURCE 200809L
#include "cubee_video.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

// cubee_le32 按字节还原小端字段，兼容 ARMv7 的非对齐限制。
static uint32_t cubee_le32(const uint8_t *p)
{
    // 在移位前扩展为无符号整数。
    // 即使最高位为一也不会移入有符号位。
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// cubee_recv_all 处理半包、信号中断及对端提前关闭。
// poll 后仍用非阻塞读取，避免就绪状态改变后突破剩余预算。
static int cubee_recv_all(int fd, uint8_t *p, size_t n, const struct timespec *end)
{
    // 对端可能逐字节写入。
    // 不能为每个字节重新开始等待。
    while (n) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -errno;
        // 仅接受本地短期限，先限制秒差再换算纳秒，避免超长等待和算术溢出。
        if (end->tv_sec < now.tv_sec) return -ETIMEDOUT;
        if (end->tv_sec - now.tv_sec > INT_MAX / 1000 - 1) return -EINVAL;
        // 有符号差值允许跨秒借位。
        // 剩余不足一毫秒时向上取整。
        int64_t ns = (end->tv_sec - now.tv_sec) * 1000000000LL + end->tv_nsec - now.tv_nsec;
        if (ns <= 0) return -ETIMEDOUT;
        struct pollfd wait = {.fd = fd, .events = POLLIN};
        int rc = poll(&wait, 1, (int)((ns + 999999) / 1000000));
        // 被信号打断后重新计算剩余预算。
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) return -errno;
        if (!rc) return -ETIMEDOUT;
        // HUP 可能和最后一段有效数据同时到达，交给 recv 判断 EOF。
        ssize_t got = recv(fd, p, n, MSG_DONTWAIT);
        if (got < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        // 只有就绪竞争允许重试，其他错误由会话工作者处理。
        if (got < 0) return -errno;
        if (!got) return -EPIPE;
        // 短读只推进已交付的前缀。
        // 下一次接收从未填充的区域开始。
        p += got;
        n -= (size_t)got;
    }
    return 0;
}

// cubee_read_video 先验证头部再接收载荷，不根据线上的长度分配内存。
// 调用方只在成功时看见完整帧。NAL 校验也适用于本地回放提供的帧。
int cubee_read_video(int fd, const struct timespec *deadline, uint8_t *buffer,
                     size_t capacity, struct cubee_frame *out)
{
    if (fd < 0 || !deadline || deadline->tv_nsec < 0 || deadline->tv_nsec >= 1000000000L ||
        !buffer || !capacity || !out) return -EINVAL;
    // 固定帧头保存在栈上。
    // 不会按未经验证的线上长度申请空间。
    uint8_t h[CUBEE_FRAME_HEADER_SIZE];
    int rc = cubee_recv_all(fd, h, sizeof(h), deadline);
    if (rc) return rc;
    // 线协议按固定偏移解包，禁止直接映射到有填充的 C 结构。
    // CIPC v1 的保留字段必须为零。
    // 当前版本只使用最低位标记关键帧。
    if (memcmp(h, "CIPC", 4) || h[4] != CUBEE_FRAME_VERSION || cubee_le32(h + 28) ||
        (h[5] != CUBEE_FRAME_H264 && h[5] != CUBEE_FRAME_H265) || h[7] || h[6] > 1) return -EPROTO;
    uint32_t size = cubee_le32(h + 20);
    // 超限意味着连接不能继续复用，禁止跳过任意长的载荷。
    if (!size || size > CUBEE_VIDEO_LIMIT || size > capacity) return -EMSGSIZE;
    // 构造临时帧视图，失败时调用者仍持有上次成功的描述。
    struct cubee_frame frame = {
        .kind = h[5], .flags = h[6],
        // 高位必须先扩展到六十四位再移位。
        // ARM 上普通整数不足以保存采集时间。
        .timestamp_us = cubee_le32(h + 8) | (uint64_t)cubee_le32(h + 12) << 32,
        .duration_us = cubee_le32(h + 16),
        // 宽高是相邻的小端十六位字段，不依赖本机指针对齐。
        .width = (uint16_t)(h[24] | h[25] << 8), .height = (uint16_t)(h[26] | h[27] << 8),
        .payload = buffer, .payload_size = size
    };
    // 零时间无法作为轨道起点。
    // 零尺寸和零时长同样不构成有效视频。
    if (!frame.timestamp_us || !frame.duration_us || !frame.width || !frame.height) return -EPROTO;
    rc = cubee_recv_all(fd, buffer, size, deadline);
    // 读满后才允许外部访问本次载荷。
    if (rc == 0) *out = frame;
    return rc;
}

// cubee_prefix 仅识别 Annex B 三、四字节起始码，不接受 RTP 或长度前缀封装。
static size_t cubee_prefix(const uint8_t *p, size_t n)
{
    // 剩余字节不足时不再向后探测，避免从尾部读越界。
    if (n < 3 || p[0] || p[1]) return 0;
    if (p[2] == 1) return 3;
    return n >= 4 && !p[2] && p[3] == 1 ? 4 : 0;
}

// cubee_inspect_video 逐个借用 NAL，整帧只做一次线性扫描。
// 只检查媒体协议允许的 NAL 结构。
// 实际熵编码合法性仍需由解码器判定。
// 参数集仅在当前 AU 内有效，不能借用上个 GOP 的恢复信息。
int cubee_inspect_video(const struct cubee_frame *frame, struct cubee_video_info *info)
{
    if (!frame || !frame->payload || !frame->payload_size || frame->payload_size > CUBEE_VIDEO_LIMIT)
        return -EINVAL;
    const int hevc = frame->kind == CUBEE_FRAME_H265;
    if (!hevc && frame->kind != CUBEE_FRAME_H264) return -EPROTO;
    // AVC 的 profile 只在存在 SPS 时有效。
    // 不能跨帧沿用旧值。
    struct cubee_video_info parsed = {0};
    // VPS 是 HEVC 独有条件，因此 AVC 从一开始就满足该项。
    int vps = !hevc, sps = 0, pps = 0, vcl = 0, idr = 0;
    const uint8_t *p = frame->payload;
    size_t n = frame->payload_size;
    while (n) {
        // 起始码后必须有 NAL 数据。
        // 连续或孤立的起始码不能代表完整的片。
        size_t prefix = cubee_prefix(p, n);
        if (!prefix || prefix == n) return -EPROTO;
        p += prefix;
        n -= prefix;
        // 找到整个 NAL 的边界后才可以检查可选字段。
        size_t len = 0;
        while (len < n && !cubee_prefix(p + len, n - len)) ++len;
        // 两种编码的 forbidden_zero_bit 均应为零。
        if (!len || (p[0] & 0x80)) return -EPROTO;
        if (hevc) {
            // 只接受单层码流，temporal_id_plus1 不能为零。
            if (len < 2 || (p[0] & 1) || (p[1] & 0xf8) || !(p[1] & 7)) return -EPROTO;
            // 层号已验证，右移后即可获得完整六位 HEVC 类型。
            unsigned type = p[0] >> 1;
            if (type <= 9 || type == 19 || type == 20) {
                // 第一片必须设置首片标志，后续切片必须属于同一张图像。
                int key = type == 19 || type == 20;
                // 首片之前 vcl 为零。
                // 后续片不能再声明为图像的起始片。
                if (len < 3 || !!(p[2] & 0x80) == vcl || (vcl && idr != key)) return -EPROTO;
                vcl = 1;
                idr = key;
            } else if (type >= 32 && type <= 34) {
                // 参数集必须在切片前出现。
                // 单个参数集的长度另受四千零九十六字节限制。
                if (len < 3 || len > 4096 || vcl) return -EPROTO;
                vps |= type == 32;
                sps |= type == 33;
                pps |= type == 34;
            } else if (type < 35 || type > 40) return -EPROTO;
        } else {
            // AVC 关键帧须同时包含 SPS 和 PPS，拒绝聚合或分片 RTP 类型。
            unsigned type = p[0] & 31;
            // RTP 聚合或分片标记不属于本地 Annex B 输入。
            if (!type || type >= 24) return -EPROTO;
            if (type == 1 || type == 5) {
                // 后续切片必须与第一片同属关键帧或普通帧。
                if (len < 2 || (vcl && idr != (type == 5))) return -EPROTO;
                vcl = 1;
                idr = type == 5;
            } else if (type == 7) {
                // AVC SPS 至少应有类型字节和三个编码参数字节。
                if (len < 4 || len > 4096 || vcl) return -EPROTO;
                sps = 1;
                // 保留实际 profile-level-id，供轨道协商使用。
                if (snprintf(parsed.profile, sizeof(parsed.profile), "%02x%02x%02x",
                             p[1], p[2], p[3]) != 6) return -EIO;
            } else if (type == 8) {
                // PPS 只有一个头字节时没有参数正文，无法作为恢复依据。
                if (len < 2 || len > 4096 || vcl) return -EPROTO;
                pps = 1;
            }
        }
        // 后续 NAL 也要逐个检查，不能在遇到首个切片时提前成功。
        p += len;
        n -= len;
    }
    // 任何返回成功的关键帧都应能单独重建解码参考链。
    if (!vcl || (idr && !(vps && sps && pps)) ||
        frame->flags != (idr ? CUBEE_FRAME_FLAG_KEYFRAME : 0)) return -EPROTO;
    // 只提交整帧检查后的协商参数。
    if (info) *info = parsed;
    return 0;
}
