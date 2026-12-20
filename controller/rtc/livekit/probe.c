// 校验实际编译进可执行文件的协议和 SDP，不依赖平台房间或摄像头。
// 主机和目标架构运行相同检查，覆盖第三方头文件及回调的 ABI 差异。
#include "room_internal.h"
#include "livekit_rtc.pb.h"
#include "pb_decode.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

// cubee_probe_codec 逐个创建和回收房间发布端。
// 仅检查信令元数据，密钥、指纹和候选始终保留在内存中。
static int cubee_probe_codec(uint8_t kind, uint8_t *buf)
{
    // 首次创建前输出指针必须为空。
    // 错误路径只回收本轮创建的连接。
    struct cubee_publisher *pub = NULL;
    size_t size = 0;
    // 同时创建音频轨道以覆盖复合媒体描述。
    // 这里的许可仅用于生成本地描述。
    int rc = cubee_publisher_new(&pub, kind, 1280, 720, true);
    if (rc) goto done;
    // 先检查两个轨道的媒体来源及标识，确保与 SDP 的 trackId 对齐。
    // 解码使用官方描述表，使写入的实际二进制消息参与检查。
    for (unsigned i = 0; i < 2; ++i) {
        rc = cubee_track_request(pub, i == 1, buf, 32768, &size);
        if (rc) goto done;
        // 每轮清空 oneof 容器，不能重复使用旧的解码指针。
        livekit_pb_signal_request_t msg = {0};
        pb_istream_t in = pb_istream_from_buffer(buf, size);
        // 限定输入为实际写入的长度。
        // 上次使用缓冲区遗留的尾部不可见。
        if (!pb_decode(&in, LIVEKIT_PB_SIGNAL_REQUEST_FIELDS, &msg)) {
            rc = -EBADMSG;
            goto done;
        }
        // 仅在 oneof 标签匹配时访问 add_track。
        const livekit_pb_add_track_request_t *t = &msg.message.add_track;
        if (msg.which_message != LIVEKIT_PB_SIGNAL_REQUEST_ADD_TRACK_TAG ||
            strcmp(t->cid, i ? "a0" : "v0") ||
            t->source != (i ? LIVEKIT_PB_TRACK_SOURCE_MICROPHONE : LIVEKIT_PB_TRACK_SOURCE_CAMERA) ||
            (!i && (t->width != 1280 || t->height != 720))) rc = -EPROTO;
        // 已解码的可变字段由 nanopb 管理。
        // 即使业务检查失败也要释放。
        pb_release(LIVEKIT_PB_SIGNAL_REQUEST_FIELDS, &msg);
        if (rc) goto done;
    }
    // 离线模式只生成本地描述，不启动 ICE 探测。
    rc = cubee_offer(pub, false, buf, 32768, &size);
    if (rc) goto done;
    // offer 中包含临时证书指纹，仅在当前调用中检查。
    livekit_pb_signal_request_t msg = {0};
    pb_istream_t in = pb_istream_from_buffer(buf, size);
    // 消息来自实际生成的描述。
    // 解码错误说明绑定或序列化不一致。
    if (!pb_decode(&in, LIVEKIT_PB_SIGNAL_REQUEST_FIELDS, &msg)) {
        rc = -EBADMSG;
        goto done;
    }
    // 同时要求音频、视频和数据通道，避免裁剪后仅能生成部分媒体描述。
    const char *sdp = msg.which_message == LIVEKIT_PB_SIGNAL_REQUEST_OFFER_TAG ? msg.message.offer.sdp : NULL;
    // 同时检查时钟与 DTLS 指纹。
    // 应用媒体行还须声明 SCTP 端口。
    if (!sdp || strcmp(msg.message.offer.type, "offer") ||
        !strstr(sdp, kind == CUBEE_FRAME_H264 ? "H264/90000" : "H265/90000") ||
        !strstr(sdp, "opus/48000") || !strstr(sdp, "m=application") ||
        !strstr(sdp, "a=sctp-port:") || !strstr(sdp, "a=fingerprint:sha-256")) rc = -ENOTSUP;
    // sdp 的生命周期由解码对象控制，退出前统一释放。
    pb_release(LIVEKIT_PB_SIGNAL_REQUEST_FIELDS, &msg);
done:
    // 优先保留协商错误，单独发生的资源释放失败同样可见。
    if (cubee_publisher_close(&pub) && !rc) rc = -EIO;
    return rc;
}

// cubee_probe_rtc 复用有上限的编码区，顺序运行两个独立连接。
// 全局 WebRTC 资源在会话全部销毁后再释放。
int cubee_probe_rtc(void)
{
    // 两种编码顺序探测。
    // 只为当前使用的 SDP 分配一次输出空间。
    uint8_t *buf = malloc(32768);
    if (!buf) return -ENOMEM;
    int rc = cubee_rtc_init();
    if (!rc) {
        // 优先检查本板正在使用的 HEVC，再单独为 AVC 创建连接。
        rc = cubee_probe_codec(CUBEE_FRAME_H265, buf);
        if (!rc) rc = cubee_probe_codec(CUBEE_FRAME_H264, buf);
        // 连接创建中途失败也需要释放已初始化的全局资源。
        if (cubee_rtc_shutdown() && !rc) rc = -EIO;
    }
    // 调用者不保留任何序列化消息。
    free(buf);
    return rc;
}
