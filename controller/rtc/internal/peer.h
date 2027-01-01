// RTC 内部的 WebRTC 适配边界。房间层只传普通 C 数据，双方都不暴露 SDK 结构体。
// 连接由创建它的工作者串行驱动。调用过程中借入的字符串只在本次调用中有效。
#ifndef CUBEE_PEER_H
#define CUBEE_PEER_H

#include "cubee_frame.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct cubee_publisher;

// 对应当前固定 WebRTC 核心的服务器容量，在适配层静态核对。
// 单个 STUN 地址不需要用户名和凭据，强制中继则必须有 TURN。
enum { CUBEE_ICE_LIMIT = 21 };
struct cubee_ice_server {
    // 地址来自入房响应或本次直播授权。TURN 凭据只来自入房响应。
    // SDK 只复制它实际使用的字段。
    const char *url, *username, *credential;
};

// 上层已将嵌套列表展开，一次入房只借用一份描述。
struct cubee_ice_config {
    bool relay;
    // 直连仅有一条视频轨，消息仍走房间的可靠通道。
    bool video_only;
    // 数量按地址而非 TURN 服务分组计算。调用者不能截断超限列表。
    unsigned count;
    struct cubee_ice_server servers[CUBEE_ICE_LIMIT];
};

// 仅管理 WebRTC 的全局资源。上层负责先初始化各自的网络库。
int cubee_peer_init(void);
int cubee_peer_shutdown(void);

// 建立与实际输入编码一致的发布端。ice 为空时不添加额外服务器。
// profile 只在 AVC 模式下使用，由媒体检查得到。
int cubee_peer_open(struct cubee_publisher **out, uint8_t kind, uint16_t width, uint16_t height,
                    bool audio, const struct cubee_ice_config *ice, const char *profile);

// 读取真实轨道参数。未创建音频轨道时无法取得音频发布声明。
int cubee_peer_track(const struct cubee_publisher *p, bool audio, uint16_t *width, uint16_t *height);

// SDP 由 WebRTC 临时持有，写入者在同步调用中直接完成目标格式的编码。
// 不额外拷贝一整份 SDP，也不允许在编码失败时进入等待应答状态。
typedef int (*cubee_sdp_writer)(char *sdp, uint8_t *buf, size_t capacity, size_t *written);
int cubee_peer_offer(struct cubee_publisher *p, bool gather, cubee_sdp_writer writer,
                     uint8_t *buf, size_t capacity, size_t *written);
// 初次发布没有选路时更新 ICE，返回 1 才需在原信令链路发出新 Offer。
int cubee_peer_restart_pending(struct cubee_publisher *p);
// 只读当前选中的本地候选，不能从配置中出现 TURN 推断实际走了中继。
bool cubee_peer_tcp_relay(struct cubee_publisher *p);
// 仅本轮协商可应用应答。媒体开始后不能重放旧的 SDP。
int cubee_peer_answer(struct cubee_publisher *p, const char *sdp);
// 候选字符串交给核心同步解析，调用者继续持有它的存储。
int cubee_peer_candidate(struct cubee_publisher *p, char *candidate);

// 取出一条 SDK 生成的候选 JSON，成功后调用方负责 free。
// -EAGAIN 表示仍在收集，-ENODATA 表示队列已排空且收集结束。
int cubee_peer_local(struct cubee_publisher *p, char **out);

// 序号只在可靠数据通道实际接收消息之后递增。
// 两个调用由同一发布工作者执行，中间不允许插入第二次发送。
int cubee_peer_sequence(struct cubee_publisher *p, uint32_t *next);
int cubee_peer_data(struct cubee_publisher *p, uint8_t *bytes, size_t size);

// 接收队列只传输二进制，LiveKit 身份和协议由信令层验证。
int cubee_peer_receive(struct cubee_publisher *, uint8_t *buf,size_t cap,size_t *n);
// 成功时移交音频载荷所有权。
// 调用者负责释放接收到的完整 Opus 数据。
int cubee_peer_audio(struct cubee_publisher *, struct cubee_frame *frame);
// 切换订阅时清除所有已缓存的 RTP 包，不等待乱序窗口中的缺包。
void cubee_peer_audio_reset(struct cubee_publisher *);
int cubee_peer_subscribe(struct cubee_publisher *, const char *offer, cubee_sdp_writer writer,
                         uint8_t *buf,size_t cap,size_t *written);
int cubee_peer_resize(struct cubee_publisher *,const struct cubee_frame *frame);
// 回放停止时保留数据通道，恢复前必须重新协商媒体方向。
int cubee_peer_pause(struct cubee_publisher *);
const char *cubee_peer_audio_cid(const struct cubee_publisher *);
int cubee_peer_add_tracks(struct cubee_publisher *,const struct cubee_frame *frame,bool audio);
// 画质切换在两个发送端点之间交替，未使用端点保持 inactive。
int cubee_peer_swap(struct cubee_publisher *,const struct cubee_frame *);
const char *cubee_peer_video_cid(const struct cubee_publisher *);
#endif
