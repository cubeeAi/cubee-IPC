// 发布端只依赖 WebRTC 核心、媒体帧和 RTC 内部的 C 接口。
// 既有媒体服务保留采集与编码所有权，主控不分配 MPP 通道。
#define _POSIX_C_SOURCE 200809L
#include "cubee_rtc.h"
#include "cubee_video.h"
#include "publisher.h"
#include "peer.h"
#include "layout.h"
#include <stdio.h>
#include <pthread.h>

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <com/amazonaws/kinesis/video/webrtcclient/Include.h>

// 网络回调只入队定长描述符及有限载荷，解码留给会话线程。
// 数据包和音频包均由回调临时借用。
// 跨线程交付时必须持有独立内存。
struct cubee_incoming {
    uint8_t *payload;
    size_t size;
};

// 重排以 RTP 序号为准，时长来自已校验的 Opus 包，等待预算来自本机单调时钟。
enum { CUBEE_VOICE_WINDOW = 8, CUBEE_VOICE_GAP_NS = 60000000 };
// 每个有效槽独占一份 Opus 载荷，空指针表示槽位可复用。
// arrived_ns 只用于限制重排等待，不参与媒体时间戳推导。
struct cubee_voice_packet {
    struct cubee_frame frame;
    uint64_t arrived_ns;
};

// 一条发布连接独占音视频轨道。连接释放后才能回收回调上下文。
// 采集时间按轨道独立单调推进，禁止用网络提交时间替代 PTS。
struct cubee_publisher {
    pthread_mutex_t lock;
    // 可靠控制不能静默挤掉旧请求。
    // 对讲过载则按实时音频策略保留最近样本。
    struct cubee_incoming input[32];
    unsigned head,count;
    // SSRC 为零代表尚无本代时间线。窗口按 next_voice 的低位索引，载荷由槽位持有。
    struct cubee_voice_packet voice[CUBEE_VOICE_WINDOW];
    uint32_t voice_ssrc;
    uint16_t next_voice;
    int failure;
    // 订阅连接只响应远端 Offer。
    // 纯数据发布连接仍由设备主动发起协商。
    bool receiver;
    // 只有 LiveKit 发布需要数据通道和多媒体段重排。
    bool video_only;
    // 建连成功后切档和回放换轨复用同一传输。初次直播无选路时允许重收集一次。
    // 本地候选总数沿用 KVS_ICE_MAX_LOCAL_CANDIDATE_COUNT。
    // 只有有效候选才分配字符串，回调和取出操作共用 lock。
    // ice_started 仅由房间工作者更新，发布和订阅连接各自持有一份。
    bool ice_started;
    // local_read 之前的槽位所有权已转移，不能解引用或再次释放。
    // 队尾不回绕，限制的是整轮候选总数，包含已发往服务端的条目。
    char *local[100];
    unsigned local_read, local_count;
    // 第一条错误保留至连接销毁，即使后续收集结束也不能报告正常排空。
    int local_error;
    // 连接由本对象持有。
    // 完成资源释放后才允许回收回调的上下文。
    PRtcPeerConnection pc;
    // 轨道是连接内部对象的借用引用。
    // 没有麦克风授权时 audio 保持为空。
    PRtcRtpTransceiver video, audio, spare;
    bool alternate;
    // 本地 CID 的分配序号不等同于业务层的回放代号。
    // 一次有声播放可以同时分配两个 CID。
    unsigned generation;
    char current[3], prior[3], audio_cid[3];
    // 直播切档时备用端复用相同编码，回放的备用端则保存另一种录像编码。
    // 只有回放会在两次发布之间进入停止发帧的状态。
    uint8_t spare_kind;
    bool paused;
    // 按本地收发器标识记住首次协商位置，后续新增的 m-line 永远追加。
    // 低三位分别表示两个视频、音频，第四位为数据通道。
    struct cubee_layout layout;
    // 两种通道遵循 LiveKit 标签约定。
    // 回执只允许写 reliable。
    PRtcDataChannel reliable, lossy;
    // 各个回调可能在不同的网络线程上触发。
    // 这里只交换状态，不保存 SDK 借出的事件指针。
    atomic_bool gathered, connected, request_idr;
    // 只在 SCTP 通知可写之后发包；可靠包序号从 1 开始。
    atomic_bool writable;
    uint32_t sequence;
    // 音视频的源时钟独立推进。
    // 零表示轨道还没有成功提交过帧。
    uint64_t video_pts, audio_pts;
    // 协商后宽高与编码固定。
    // 更换档位需要同时更换协商描述。
    uint16_t width, height;
    uint8_t kind;
    // waiting 表示还没有可用的图像参考链。
    // offered 和 answered 限制协商顺序。
    bool waiting, offered, answered;
};

// cubee_peer_init 禁止第三方调试输出携带原始信令、候选和授权数据。
// 线程池及其默认厂商 STUN 预解析不参与本项目的构建。
int cubee_peer_init(void)
{
    SET_LOGGER_LOG_LEVEL(LOG_LEVEL_SILENT);
    return initKvsWebRtc() == STATUS_SUCCESS ? 0 : -EIO;
}

// cubee_peer_shutdown 不销毁调用者使用的 HTTP 客户端。
// 关闭前必须先回收全部连接及回调。
int cubee_peer_shutdown(void)
{
    return deinitKvsWebRtc() == STATUS_SUCCESS ? 0 : -EIO;
}

// cubee_open_control 与创建连接的线程通过原子标志交换 SCTP 状态。
// 此回调不会访问房间参与者表，也不会在网络线程内发送回执。
static void cubee_open_control(UINT64 arg, PRtcDataChannel channel)
{
    struct cubee_publisher *p = (void *)(uintptr_t)arg;
    // 数据通道由连接持有，直播媒体先就绪时也必须等此确认才能发送控制包。
    // 对端确认的是具体流，不能用任一流的 ACK 放行首条回放状态。
    // 即使可靠流就绪，发送时仍要单独核对传输连接是否断开。
    // 回调参数只在当前连接生命周期内有效。
    if (channel == p->reliable) atomic_store(&p->writable, true);
}

// cubee_peer_sequence 核对 DTLS 与可靠 SCTP 的状态。
// 没有写入权限时无需为消息编码分配临时内存。
int cubee_peer_sequence(struct cubee_publisher *p, uint32_t *next)
{
    // 可靠包不能在上一轮 Answer 失效后继续按旧通道状态发送。
    // 只在当前房间内递增序号，拒绝溢出后伪装成新的第一包。
    // 由对端的 DCEP ACK 触发 writable，避免状态先于通道到达。
    if (!p || !next) return -EINVAL;
    if (!p->answered || !atomic_load(&p->connected) || !atomic_load(&p->writable)) return -EAGAIN;
    if (p->sequence == UINT32_MAX) return -EOVERFLOW;
    *next = p->sequence+1;
    return 0;
}

// cubee_peer_data 同步发送已编码的二进制控制消息。
// 网络线程可能在编码期间撤回连接状态，因此提交时还需复核。
int cubee_peer_data(struct cubee_publisher *p, uint8_t *bytes, size_t size)
{
    if (!bytes || !size || size > UINT32_MAX) return -EINVAL;
    // 序号由房间线程独占。回调线程只推进可写标志，不参与序号分配。
    // 同一连接内的语音回执与回放状态共用这条可靠通道的序号空间。
    uint32_t next;
    int rc = cubee_peer_sequence(p,&next);
    if (rc) return rc;
    if (dataChannelSend(p->reliable,TRUE,bytes,(UINT32)size) != STATUS_SUCCESS) return -EIO;
    // 只有传输层接受后才推进序号，不改变业务层回执状态。
    p->sequence = next;
    return 0;
}

// 两条连接各自排队，由房间工作者按发布或订阅角色交付 LiveKit Trickle。
// SDK 持有内部锁并临时借出 JSON，回调不能等待网络或反调 PeerConnection。
static void cubee_ice_done(UINT64 arg, PCHAR candidate)
{
    struct cubee_publisher *p = (void *)(uintptr_t)arg;
    // 核心在同一条收集回调链中先报告有效候选，最后用空指针通知结束。
    // 结束标志不替代排空候选队列，最后一批候选仍须发送。
    if (!candidate) {
        atomic_store(&p->gathered, true);
        return;
    }
    // 与远端候选使用同一长度上限。队列耗尽或复制失败时终止本次协商，
    // 避免在需要中继的网络中因静默丢失 TURN 候选而一直等到超时。
    pthread_mutex_lock(&p->lock);
    if (!p->local_error) {
        if (p->local_count == sizeof(p->local)/sizeof(p->local[0])) p->local_error = -ENOSPC;
        else if (strnlen(candidate, 2049) > 2048) p->local_error = -EMSGSIZE;
        else {
            char *copy = strdup(candidate);
            if (copy) p->local[p->local_count++] = copy;
            else p->local_error = -ENOMEM;
        }
    }
    pthread_mutex_unlock(&p->lock);
}

// 只有信令工作者可以取候选，锁外编码并释放取走的字符串。
// 先检查积压条目，再识别 SDK 的结束通知，不能丢掉最后一批候选。
int cubee_peer_local(struct cubee_publisher *p, char **out)
{
    if (!p || !out || *out) return -EINVAL;
    pthread_mutex_lock(&p->lock);
    int rc = p->local_error;
    if (!rc) {
        if (p->local_read < p->local_count) *out = p->local[p->local_read++];
        else rc = atomic_load(&p->gathered) ? -ENODATA : -EAGAIN;
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}

// cubee_state 仅让已完成握手的连接接纳帧，失去连接后需要新的恢复点。
static void cubee_state(UINT64 arg, RTC_PEER_CONNECTION_STATE state)
{
    struct cubee_publisher *p = (void *)(uintptr_t)arg;
    // 断开通知优先撤销发送权限。
    // 上层随后收口当前观看。
    atomic_store(&p->connected, state == RTC_PEER_CONNECTION_STATE_CONNECTED);
    if (state != RTC_PEER_CONNECTION_STATE_CONNECTED) atomic_store(&p->request_idr, true);
}

// cubee_picture_loss 合并连续的接收端刷新请求，回调线程不访问摄像头。
static void cubee_picture_loss(UINT64 arg)
{
    struct cubee_publisher *p = (void *)(uintptr_t)arg;
    // 同一轮的多次 PLI 可以共享一次硬件刷新。
    // 回调不能等待 IDR 到达。
    atomic_store(&p->request_idr, true);
}

// cubee_take_idr 将请求交给持有当前视频源的工作者。
bool cubee_take_idr(struct cubee_publisher *p)
{
    // 交换操作同时取得并清除旧请求。
    // 交换之后到达的新请求会留到下一轮。
    return p && atomic_exchange(&p->request_idr, false);
}

// cubee_publisher_close 轨道和数据通道均归 PeerConnection 管理。
// 只有成功释放 PC 后才释放回调借用的结构，重复调用不二次释放。
int cubee_publisher_close(struct cubee_publisher **pub)
{
    if (!pub || !*pub) return 0;
    struct cubee_publisher *p = *pub;
    int rc = 0;
    // 允许清理尚未添加完轨道的连接。
    // 关闭失败和释放失败的所有权不同。
    if (p->pc) {
        if (closePeerConnection(p->pc) != STATUS_SUCCESS) rc = -EIO;
        // 核心仍持有回调地址时不能释放 p。
        // 保留引用允许工作者继续回收。
        if (freePeerConnection(&p->pc) != STATUS_SUCCESS) return -EIO;
    }
    // SDK 已退出网络线程，残余帧不再可能被新回调引用。
    // 因此无需再持有队列锁。提前关闭时也必须处理从未出队的本地候选。
    // 已交付的槽位会清空指针。
    // 关闭时只有未交付的数据仍然占用内存。
    for (unsigned i=0;i<32;++i) free(p->input[i].payload);
    for (unsigned i=0;i<CUBEE_VOICE_WINDOW;++i) free((void *)p->voice[i].frame.payload);
    // 会话可能在候选收集过程中取消。已取走的字符串归信令线程释放。
    for (unsigned i=p->local_read; i<p->local_count; ++i) free(p->local[i]);
    pthread_mutex_destroy(&p->lock);
    free(p);
    *pub = NULL;
    return rc;
}

// cubee_add_sender 只建立发送方向；房间订阅与发话许可不能从发布能力推导。
// 重传缓存取一秒，视频覆盖当前档位的最高目标码率，音频取核心支持的低档预算。
static int cubee_add_sender(struct cubee_publisher *p, bool audio)
{
    // 轨道和初始化参数只用于本次 addTransceiver。
    // 长期状态位于 SDK 分配的传输对象中。
    RtcMediaStreamTrack track = {0};
    RtcRtpTransceiverInit opt = {.direction = RTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY};
    // 两个轨道共用一个 PeerConnection。
    // 流标识相同，轨道标识按媒体种类区分。
    PRtcRtpTransceiver *out = audio ? &p->audio : &p->video;
    track.kind = audio ? MEDIA_STREAM_TRACK_KIND_AUDIO : MEDIA_STREAM_TRACK_KIND_VIDEO;
    // WebRTC 接收硬件编码结果。
    // AVC 真实档位在创建发送端之后通过 fmtp 指定。
    track.codec = audio ? RTC_CODEC_OPUS : p->kind == CUBEE_FRAME_H265 ? RTC_CODEC_H265 :
                  RTC_CODEC_H264_PROFILE_42E01F_LEVEL_ASYMMETRY_ALLOWED_PACKETIZATION_MODE;
    // 对应后续 add_track 的本地 cid。
    // 设备不能把该值当作平台分配的轨道 SID。
    memcpy(track.streamId, "cubee", 6);
    memcpy(track.trackId, audio ? "a0" : p->alternate ? "v1" : "v0", 3);
    // 必须先注册能力再建立传输器。
    // 部分成功时由整个连接的清理路径回收。
    // 初始 Offer 已把可用编解码器加入 KVS 的负载类型表。
    // 回放延迟加轨不能重复注册同一键，否则 SDK 会拒绝已存在的条目。
    if ((!p->answered && addSupportedCodec(p->pc, track.codec) != STATUS_SUCCESS) ||
        addTransceiver(p->pc, &track, &opt, out) != STATUS_SUCCESS ||
        configureTransceiverRollingBuffer(*out, &track, 1.0, audio ? 128000 : 4000000) != STATUS_SUCCESS)
        return -EIO;
    // 画面恢复只作用于视频。
    // 音频不会触发编码器重建参考帧。
    if (!audio && transceiverOnPictureLoss(*out, (uintptr_t)p, cubee_picture_loss) != STATUS_SUCCESS)
        return -EIO;
    return 0;
}

// 接口预算以当前固定 SDK 的配置为准，更新依赖后必须重新核实。
_Static_assert(CUBEE_ICE_LIMIT == MAX_ICE_SERVERS_COUNT, "ICE capacity mismatch");

// cubee_ice_config 核对传入的地址与底层数组长度，不填充默认外部服务。
// 未提供配置时只收集本地候选。
static int cubee_ice_config(RtcConfiguration *cfg, const struct cubee_ice_config *ice)
{
    if (!ice) return 0;
    if (ice->count > CUBEE_ICE_LIMIT) return -EPROTO;
    bool have_turn = false;
    for (unsigned i = 0; i < ice->count; ++i) {
        const struct cubee_ice_server *server = &ice->servers[i];
        const char *url = server->url;
        if (!url) return -EPROTO;
        bool turn = !strncmp(url, "turn:", 5) || !strncmp(url, "turns:", 6);
        if (!turn && strncmp(url, "stun:", 5)) return -ENOTSUP;
        // 未识别的方案已经被拒绝。
        // 复制前对照实际 SDK 字段宽度检查。
        RtcIceServer *target = &cfg->iceServers[i];
        if (strlen(url) >= sizeof(target->urls)) return -EMSGSIZE;
        memcpy(target->urls, url, strlen(url) + 1);
        // STUN 不复用相邻 TURN 条目的密钥。
        // 配置对象在分配时已清零。
        if (!turn) continue;
        // TURN 凭据与本次短期会话绑定，不存入日志和设备持久配置。
        if (!server->username || !server->credential ||
            strlen(server->username) >= sizeof(target->username) ||
            strlen(server->credential) >= sizeof(target->credential)) return -EPROTO;
        // 用户名和凭据均需要终止符。
        // 任一项超限就拒绝整个配置。
        memcpy(target->username, server->username, strlen(server->username) + 1);
        memcpy(target->credential, server->credential, strlen(server->credential) + 1);
        have_turn = true;
    }
    // 缺少有效中继时不得把仅中继策略放宽成直连。
    if (ice->relay && !have_turn) return -EACCES;
    if (ice->relay) cfg->iceTransportPolicy = ICE_TRANSPORT_POLICY_RELAY;
    return 0;
}

// cubee_publisher_new 为没有平台配置的本地协商创建发布端。
int cubee_publisher_new(struct cubee_publisher **out, uint8_t kind, uint16_t width,
                        uint16_t height, bool audio)
{
    // 此接口只提供离线和本机对接所需的默认参数。
    // 外部房间走带显式配置的创建路径。
    return cubee_peer_open(out, kind, width, height, audio, NULL, NULL);
}

// 回调不持有房间或 JSON 对象。队列溢出会使可靠控制会话失败，禁止静默漏操作。
static void cubee_data_in(UINT64 arg,PRtcDataChannel channel,BOOL binary,PBYTE data,UINT32 size)
{
    struct cubee_publisher *p=(void *)(uintptr_t)arg;
    // 只接收约定的可靠二进制通道。
    // 这里保留外层 protobuf 开销，业务载荷会再次限制。
    if (channel!=p->reliable || !binary || !data || !size || size>17408) return;
    pthread_mutex_lock(&p->lock);
    // 队列超出预算时设置不可恢复错误。
    // 业务线程下一次取消息时终结连接。
    if (p->count==32) p->failure=-ENOBUFS;
    if (!p->failure) {
        struct cubee_incoming *m=&p->input[(p->head+p->count)%32];
        // 按当前包的真实长度分配。
        // 避免为每个空闲房间预留所有最大控制块。
        m->payload=malloc(size);
        if (!m->payload) p->failure=-ENOMEM;
        else {
            memcpy(m->payload,data,size);
            m->size=size;
            p->count++;
        }
    }
    pthread_mutex_unlock(&p->lock);
}

// 取出队首后立即释放临时载荷，调用者拥有自己的解码区。
// 调用者只取得一份有效期独立的副本。
// 返回值区分暂时空队列和真实接收失败。
int cubee_peer_receive(struct cubee_publisher *p,uint8_t *buf,size_t cap,size_t *n)
{
    if (!p || !buf || !n) return -EINVAL;
    pthread_mutex_lock(&p->lock);
    int rc=p->failure;
    if (!rc && p->count) {
        struct cubee_incoming *m=&p->input[p->head];
        if (m->size<=cap) {
            memcpy(buf,m->payload,m->size);
            *n=m->size;
            rc=1;
        } else rc=-EMSGSIZE;
        free(m->payload);
        // 成功取出的载荷归调用方持有。
        // 队列不再保留可以重复释放的副本。
        m->payload=NULL;
        p->head=(p->head+1)%32;
        p->count--;
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}

// cubee_opus_duration 由收发两侧共用，入队前就拒绝时长无效的包。
static uint32_t cubee_opus_duration(const uint8_t *data, size_t size);

// cubee_voice_now 记录包在本机的排队时间，独立于 RTP 回绕和系统校时。
static uint64_t cubee_voice_now(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return 0;
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

// cubee_voice_clear 在持锁期间销毁未消费的载荷。下一包可从任意序号起步。
static void cubee_voice_clear(struct cubee_publisher *p)
{
    for (unsigned i=0; i<CUBEE_VOICE_WINDOW; ++i) {
        free((void *)p->voice[i].frame.payload);
        p->voice[i]=(struct cubee_voice_packet){0};
    }
    p->voice_ssrc=0;
}

// cubee_audio_in 接受 SDK 已验证来源的完整 Opus 包。回调只复制数据并入队。
// SDP 更换 SSRC 或发生较大的序号跳跃时重新锚定，以免播放积压的旧语音。
static void cubee_audio_in(UINT64 arg,PFrame frame)
{
    struct cubee_publisher *p=(void *)(uintptr_t)arg;
    if (!frame || !frame->size || frame->size>1275 || !frame->frameData || !frame->trackId) return;
    // 包的持续时间由 Opus TOC 决定，不能用相邻 RTP 时间戳相减。
    // 静默期间发送端可以停止发包，最后一个有效包也必须独立交付。
    uint32_t duration=cubee_opus_duration(frame->frameData,frame->size);
    if (!duration) return;
    uint64_t now=cubee_voice_now();
    // 配套接收补丁将原始序号和 SSRC 放在帧元数据中。
    // 两者在锁内共同决定窗口位置，切换源时序号不可直接比较。
    uint16_t seq=(uint16_t)frame->index;
    uint32_t ssrc=(uint32_t)frame->trackId;
    pthread_mutex_lock(&p->lock);
    // 16 位无符号差值正确跨越回绕。半圈及以上指向已消费或迟到的序号。
    uint16_t ahead=(uint16_t)(seq-p->next_voice);
    if (ssrc!=p->voice_ssrc || (ahead>=CUBEE_VOICE_WINDOW && ahead<0x8000)) {
        cubee_voice_clear(p);
        p->voice_ssrc=ssrc;
        p->next_voice=seq;
        ahead=0;
    }
    // 窗口中每个有效序号对应唯一槽位。重传到达时保留首包的等待起点。
    // 检查序号范围后才允许写空槽，迟到的旧包不能挤掉新一圈的数据。
    struct cubee_voice_packet *slot=&p->voice[seq%CUBEE_VOICE_WINDOW];
    if (ahead<CUBEE_VOICE_WINDOW && !slot->frame.payload) {
        // 回调返回时 SDK 即可回收网络缓冲；每条连接最多持有 8 份 1275 字节的载荷。
        uint8_t *payload=malloc(frame->size);
        if (payload) {
            memcpy(payload,frame->frameData,frame->size);
            // 固定版 KVS 回调携带 RTP tick 乘以每毫秒的百纳秒数。Opus 的 RTP 时钟为 48 kHz。
            uint64_t tick=frame->presentationTs/HUNDREDS_OF_NANOS_IN_A_MILLISECOND;
            *slot=(struct cubee_voice_packet){.arrived_ns=now,.frame={
                .kind=CUBEE_FRAME_OPUS_DOWNLINK,.payload=payload,.payload_size=frame->size,
                .timestamp_us=tick*1000000/48000,.duration_us=duration}};
        } else p->failure=-ENOMEM;
    }
    pthread_mutex_unlock(&p->lock);
}

#ifdef CUBEE_TEST_RECEIVER
// cubee_test_voice_input 模拟 SDK 已验证的 Opus 包，只在隔离接收端回归中使用。
// 样本是标准 20 ms 静音包，RTP 时钟与序号由调用者指定。
void cubee_test_voice_input(struct cubee_publisher *p,uint32_t ssrc,uint16_t seq,uint32_t tick)
{
    BYTE silence[]={0xf8,0xff,0xfe};
    Frame frame={.size=sizeof(silence),.frameData=silence,.index=seq,.trackId=ssrc,
        .presentationTs=(uint64_t)tick*HUNDREDS_OF_NANOS_IN_A_MILLISECOND};
    cubee_audio_in((uintptr_t)p,&frame);
}

// 只有隔离测试目标模拟观看端设备，不启用真实解码器或播放链路。
// 回调仅在抖动缓冲已经重组出完整访问单元后递增接收计数。
// 每段合成视频有独立计数。迟到的上一代 RTP 只能增加原槽，不能算作新轨首帧。
static atomic_uint cubee_test_frames[12];

unsigned cubee_test_video_count(unsigned segment)
{
    return segment>0 && segment<12 ? atomic_load(&cubee_test_frames[segment]) : 0;
}

static void cubee_test_video_input(UINT64 arg,PFrame frame)
{
    (void)arg;
    if (!frame || !frame->frameData || frame->size<3) return;
    const uint8_t *tail=frame->frameData+frame->size-3;
    if (tail[0]==0xac && tail[1]==0xb7 && tail[2]>0 && tail[2]<12)
        atomic_fetch_add(&cubee_test_frames[tail[2]],1);
}

// 与原有订阅端口共用订阅 Peer，发起测试后由 SFU 决定何时协商。
static int cubee_test_receiver(struct cubee_publisher *p)
{
    RtcMediaStreamTrack track={.kind=MEDIA_STREAM_TRACK_KIND_VIDEO,
        .codec=RTC_CODEC_H264_PROFILE_42E01F_LEVEL_ASYMMETRY_ALLOWED_PACKETIZATION_MODE};
    RtcRtpTransceiverInit opt={.direction=RTC_RTP_TRANSCEIVER_DIRECTION_RECVONLY};
    // 隔离测试按轮次选择视频编码，不改变产品使用的终端协商结果。
    if (getenv("CUBEE_TEST_HEVC")) track.codec=RTC_CODEC_H265;
    strcpy(track.streamId,"test");
    strcpy(track.trackId,"observer");
    if (addSupportedCodec(p->pc,track.codec)!=STATUS_SUCCESS ||
        addTransceiver(p->pc,&track,&opt,&p->video)!=STATUS_SUCCESS ||
        transceiverOnFrame(p->video,0,cubee_test_video_input)!=STATUS_SUCCESS) return -EIO;
    return 0;
}
#endif

// 订阅 PC 只有一条接收方向的音频轨道，实际来源由服务端订阅范围限定。
static int cubee_add_receiver(struct cubee_publisher *p)
{
    // 播放侧只声明 Opus。
    // 拒绝将任意其他媒体类型交给音频服务。
    RtcMediaStreamTrack track={.kind=MEDIA_STREAM_TRACK_KIND_AUDIO,.codec=RTC_CODEC_OPUS};
    RtcRtpTransceiverInit opt={.direction=RTC_RTP_TRANSCEIVER_DIRECTION_RECVONLY};
    strcpy(track.streamId,"cubee");
    strcpy(track.trackId,"talk");
    if (addSupportedCodec(p->pc,RTC_CODEC_OPUS)!=STATUS_SUCCESS ||
        addTransceiver(p->pc,&track,&opt,&p->audio)!=STATUS_SUCCESS ||
        transceiverOnFrame(p->audio,(uintptr_t)p,cubee_audio_in)!=STATUS_SUCCESS) return -EIO;
    return 0;
}

// cubee_peer_open 保留 LiveKit 的可靠和有损两种通道标签。
// 大型候选配置使用堆内存，避免耗尽 musl 的工作线程栈。
// kind 为零时创建纯数据连接或独立的 Opus 订阅连接。
int cubee_peer_open(struct cubee_publisher **out, uint8_t kind, uint16_t width,
                           uint16_t height, bool audio, const struct cubee_ice_config *ice,
                           const char *profile)
{
    // 调用者须提供一个空输出位置。
    // 避免用新实例覆盖仍有活动回调的旧引用。
    if (!out || *out || (kind && (!width || !height ||
        (kind!=CUBEE_FRAME_H264 && kind!=CUBEE_FRAME_H265))))
        return -EINVAL;
    struct cubee_publisher *p = calloc(1, sizeof(*p));
    if (!p) return -ENOMEM;
    // 在注册回调之前完成全部原子对象初始化。
    // 尚未收集候选时不能生成带网络地址的最终描述。
    atomic_init(&p->writable, false);
    atomic_init(&p->gathered, false);
    atomic_init(&p->connected, false);
    atomic_init(&p->request_idr, false);
    // 将短期的协商参数复制到本轮对象。
    // 提交媒体时无需访问原始凭据。
    strcpy(p->current,"v0");
    strcpy(p->audio_cid,"a0");
    p->kind = kind;
    p->width = width;
    p->height = height;
    // 新轨道从无参考图像状态开始。
    // 必须通过带参数集的关键帧才能放行。
    p->waiting = true;
    // 配置内含多个固定宽度 ICE 条目。
    // 按需分配而不占用嵌入式线程栈。
    RtcConfiguration *cfg = calloc(1, sizeof(*cfg));
    if (!cfg) {
        free(p);
        return -ENOMEM;
    }
    cfg->iceTransportPolicy = ICE_TRANSPORT_POLICY_ALL;
    // 普通候选仍收集两秒。TURN/TLS 还需 TCP 建连、TLS 与分配往返，
    // 仅给带视频的 SFU 发布端多留一次重传窗口。选路成功后 SDK 会提前结束。
    cfg->kvsRtcConfiguration.iceLocalCandidateGatheringTimeout = 2 * HUNDREDS_OF_NANOS_IN_A_SECOND;
    // RTP 的分片由核心按 MTU 处理。
    // 上层始终提交完整 AU。
    cfg->kvsRtcConfiguration.maximumTransmissionUnit = 1200;
    int rc = cubee_ice_config(cfg, ice);
    if (!rc && ice && kind && !ice->video_only) {
        for (unsigned i=0;i<ice->count;++i) {
            if (!strncmp(ice->servers[i].url,"turns:",6)) {
                cfg->kvsRtcConfiguration.iceLocalCandidateGatheringTimeout =
                    3500 * HUNDREDS_OF_NANOS_IN_A_MILLISECOND;
                // 多轮 TURN、提名、DTLS 串行推进，减少初次检查跨周期等待。
                // 进入 READY 后 SDK 仍使用自己的低频保活间隔。
                cfg->kvsRtcConfiguration.iceConnectionCheckPollingInterval =
                    25 * HUNDREDS_OF_NANOS_IN_A_MILLISECOND;
                break;
            }
        }
    }
    // ICE 尚未创建连接时没有活动回调。
    // 直接释放两个分配的对象即可。
    if (rc) {
        free(cfg);
        free(p);
        return rc;
    }
    // 核心在创建时读取配置。
    // 回调只持有 p，不借用临时配置地址。
    if (pthread_mutex_init(&p->lock,NULL)) {
        free(cfg);
        free(p);
        return -EIO;
    }
    // 首次建连传入有效视频编码表示发布。
    // 无视频无音频时仅为导出或回放控制建立数据通道。
    p->receiver=!kind && audio;
    p->video_only=ice && ice->video_only;
    STATUS status = createPeerConnection(cfg, &p->pc);
    free(cfg);
    // 有损通道不要求顺序，允许直接丢弃过时数据。
    // 重传次数显式为零，不能与生命周期限制同时设置。
    RtcDataChannelInit options = {.ordered = FALSE};
    NULLABLE_SET_EMPTY(options.maxPacketLifeTime);
    NULLABLE_SET_VALUE(options.maxRetransmits, 0);
    // 这些注册都发生在启动实际 ICE 之前。
    // 任一失败都不能返回半初始化的媒体能力。
    if (status != STATUS_SUCCESS ||
        peerConnectionOnIceCandidate(p->pc, (uintptr_t)p, cubee_ice_done) != STATUS_SUCCESS ||
        peerConnectionOnConnectionStateChange(p->pc, (uintptr_t)p, cubee_state) != STATUS_SUCCESS ||
        (p->receiver && cubee_add_receiver(p)) ||
#ifdef CUBEE_TEST_RECEIVER
        (p->receiver && cubee_test_receiver(p)) ||
#endif
        (kind && (cubee_add_sender(p, false) || (audio && cubee_add_sender(p, true)))) ||
        (!p->receiver && !p->video_only && (
        createDataChannel(p->pc, "_reliable", NULL, &p->reliable) != STATUS_SUCCESS ||
        dataChannelOnOpen(p->reliable, (uintptr_t)p, cubee_open_control) != STATUS_SUCCESS ||
        dataChannelOnMessage(p->reliable,(uintptr_t)p,cubee_data_in) != STATUS_SUCCESS ||
        createDataChannel(p->pc, "_lossy", &options, &p->lossy) != STATUS_SUCCESS))) {
        // 即使只成功添加了第一条轨道也要关闭整个连接。
        // 解析主机名失败单独返回便于判断网络故障。
        if (cubee_publisher_close(&p)) *out = p;
        return status == STATUS_RESOLVE_HOSTNAME_FAILED ? -EHOSTUNREACH : -EIO;
    }
    // AVC 房间必须使用首帧 SPS 中的实际级别，避免固定 Baseline 声明。
    if (profile && kind == CUBEE_FRAME_H264) {
        // fmtp 本身不携带 SPS 位流。
        // 三个协商字节以六位十六进制文本表示。
        char fmtp[96];
        int n = snprintf(fmtp, sizeof(fmtp),
                         "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=%s", profile);
        // 不能截断格式参数后继续发送。
        // 否则解码方看到的声明会偏离硬件输出。
        if (n < 0 || (size_t)n >= sizeof(fmtp) ||
            transceiverSetFmtp(p->video, fmtp) != STATUS_SUCCESS) {
            if (cubee_publisher_close(&p)) *out = p;
            return -EPROTO;
        }
    }
    // 创建成功还没有发出本地 Offer。
    // 此时对象只能用于生成信令。
    *out = p;
    return 0;
}

// cubee_publisher_ready 仅供信令工作者复核传输层是否已经握手。
bool cubee_publisher_ready(struct cubee_publisher *p)
{
    // 回调只代表网络状态。
    // 还需要本轮 Answer 被成功应用。
    return p && p->answered && atomic_load(&p->connected);
}

// cubee_peer_candidate 只接受已确定属于本发布端的增量候选。
// 解析时使用底层原生结构，调用完成后不保留外部 JSON。
int cubee_peer_candidate(struct cubee_publisher *p, char *candidate)
{
    if (!p || !candidate) return -EINVAL;
    // 解码前限制外部 JSON 长度。
    // 核心另行检查 candidate 字段是否放得下。
    size_t n = strlen(candidate);
    RtcIceCandidateInit ice = {0};
    if (n > 2048 || deserializeRtcIceCandidateInit(candidate, (UINT32)n, &ice) != STATUS_SUCCESS)
        return -EPROTO;
    // 候选已经脱离 protobuf 的可变字段。
    // 同步加入当前连接后不再保留临时结构。
    return addIceCandidate(p->pc, ice.candidate) == STATUS_SUCCESS ? 0 : -EIO;
}

// cubee_peer_track 返回实际配置的轨道规格，硬件细节留在媒体层。
// 未请求麦克风时不能仅通过信令伪造音轨。
int cubee_peer_track(const struct cubee_publisher *p, bool audio, uint16_t *width, uint16_t *height)
{
    if (!p || !width || !height) return -EINVAL;
    if (audio && !p->audio) return -EACCES;
    *width = p->width;
    *height = p->height;
    return 0;
}

// 只在发布握手完成后查询一次。统计不可用或走 UDP 时保留原编码设置。
// 不向上层暴露候选地址、TURN URL 或短期凭据。
bool cubee_peer_tcp_relay(struct cubee_publisher *p)
{
    RtcStats stats={.requestedTypeOfStats=RTC_STATS_TYPE_LOCAL_CANDIDATE};
    if (!p || rtcPeerConnectionGetMetrics(p->pc,NULL,&stats)!=STATUS_SUCCESS) return false;
    const RtcIceCandidateStats *local=&stats.rtcStatsObject.localIceCandidateStats;
    return !strcmp(local->candidateType,"relay") && !strcmp(local->relayProtocol,"tcp");
}

// cubee_peer_restart_pending 仅在初次直播协商中使用。原 Answer、候选结束及排空
// 均已确认才允许换代。已选路时即使 DTLS 较慢也继续等待，不打断正在进行的握手。
int cubee_peer_restart_pending(struct cubee_publisher *p)
{
    if (!p || !p->video || p->receiver || p->video_only ||
        !atomic_load(&p->gathered) || atomic_load(&p->connected)) return 0;
    if (!p->answered) {
        fprintf(stderr,"live handshake pending_answer\n");
        return 0;
    }
    // 统计不可用时继续原协商。只判断是否选路，候选地址和凭据不出 SDK。
    RtcStats stats={.requestedTypeOfStats=RTC_STATS_TYPE_CANDIDATE_PAIR};
    if (rtcPeerConnectionGetMetrics(p->pc,NULL,&stats)!=STATUS_SUCCESS) {
        fprintf(stderr,"live handshake missing_stats\n");
        return 0;
    }
    const RtcIceCandidatePairStats *pair=&stats.rtcStatsObject.iceCandidatePairStats;
    if (pair->localCandidateId[0] || atomic_load(&p->connected)) {
        // 只记录选路进展，便于将 ICE 检查和后续 DTLS 等待区分开。
        fprintf(stderr,"live handshake selected nominated=%d sent=%llu received=%llu\n",
                !!pair->nominated,(unsigned long long)pair->packetsSent,(unsigned long long)pair->packetsReceived);
        return 0;
    }
    // restartIce 会同步停止旧收集器，不能在持有候选锁时调用。
    if (restartIce(p->pc)!=STATUS_SUCCESS) return -EIO;
    pthread_mutex_lock(&p->lock);
    // local_read 以前的字符串已移交，不能释放第二次。
    bool drained=!p->local_error && p->local_count==p->local_read;
    if (drained) p->local_count=p->local_read=0;
    pthread_mutex_unlock(&p->lock);
    if (!drained) return -EIO;
    atomic_store(&p->gathered,false);
    p->ice_started=p->offered=p->answered=false;
    return 1;
}

// cubee_peer_offer 先生成首轮 Offer，再启动本地收集，避免同一候选同时进入两种消息。
// 离线探测跳过 setLocalDescription，避免主动收集或发送网络候选。
int cubee_peer_offer(struct cubee_publisher *p, bool gather, cubee_sdp_writer writer,
                     uint8_t *buf, size_t capacity, size_t *written)
{
    if (!p || !writer || !buf || !capacity || !written || p->offered) return -EINVAL;
    *written = 0;
    // SDP 内含大块固定数组。
    // 仅在生成本轮信令时临时申请。
    RtcSessionDescriptionInit *desc = calloc(1, sizeof(*desc));
    if (!desc) return -ENOMEM;
    int rc = -EIO;
    // 首轮不等待 STUN 或 TURN，后续重协商由核心沿用已有连接。
    // 只在真实发布且 Offer 成功生成后启动收集，离线探测不占网络资源。
    if (createOffer(p->pc, desc) != STATUS_SUCCESS) goto finish;
    // setLocalDescription 可能使 SDK 立即回调。此时信令线程还未写出 Offer，
    // 只有稍后进入房间事件循环才可以消费这些候选。
    if (gather && !p->ice_started) {
        if (setLocalDescription(p->pc, desc) != STATUS_SUCCESS) goto finish;
        p->ice_started = true;
    }
    rc=p->video_only ? 0 : cubee_offer_order(&p->layout,desc->sdp);
    if (rc) goto finish;
    // 只替换本地音视频轨道的 msid 与 label 两字节字段。
    // SDP 的候选、证书、编解码器与传输参数完全由 SDK 生成。
    // 只有重新发布才需要分配独立标识。
    // 普通的初始 Offer 保持 SDK 原有字节。
    if (p->generation) {
        // 流标签在设备端固定为 cubee。
        // 只识别当前实现生成的两个视频收发器名称。
        // 名称结束后必须紧跟换行，禁止部分匹配。
        const char *markers[]={"msid:cubee v","label:v","msid:cubee a","label:a"};
        for (unsigned i=0;i<4;++i) {
            char *start=desc->sdp;
            while ((start=strstr(start,markers[i]))) {
                char *id=start+strlen(markers[i])-1;
                if ((id[1]=='0' || id[1]=='1') && (id[2]=='\r' || id[2]=='\n'))
                    memcpy(id,i>=2 ? p->audio_cid :
                           (id[1]=='1')==p->alternate ? p->current : p->prior,2);
                start=id+2;
            }
        }
    }
    cubee_disable_sources(desc->sdp);
    rc = writer(desc->sdp,buf,capacity,written);
    // 编码失败不能开放远端描述入口。
    // 离线模式下仍可继续进行本地能力检查。
    if (!rc) p->offered = gather;
finish:
    free(desc);
    return rc;
}

// cubee_peer_answer 仅接受已经发出本地描述且尚未应用应答的发布连接。
// 远程 SDP 的大小还要满足核心固定数组的限制。
int cubee_peer_answer(struct cubee_publisher *p, const char *sdp)
{
    if (!p || !p->offered || p->answered || !sdp) return -EINVAL;
    size_t len = strlen(sdp);
    if (!len || len > MAX_SESSION_DESCRIPTION_INIT_SDP_LEN) return -EPROTO;
    // 固定数组额外保留终止符，结构体只在同步调用期间存在。
    RtcSessionDescriptionInit *desc = calloc(1,sizeof(*desc));
    if (!desc) return -ENOMEM;
    desc->type = SDP_TYPE_ANSWER;
    memcpy(desc->sdp,sdp,len+1);
    STATUS st = setRemoteDescription(p->pc,desc);
    free(desc);
    if (st != STATUS_SUCCESS) return -EIO;
    // 失败的应答不能改变信令阶段。
    p->answered = true;
    return 0;
}

// cubee_opus_duration 从 Opus TOC 确认标准包时长。RTP 时钟由 WebRTC 按 48 kHz 换算。
// 不从音频采集采样率或厂商封装长度推导时间戳。
static uint32_t cubee_opus_duration(const uint8_t *data, size_t size)
{
    // 配置号选择 SILK、混合或 CELT 对应的帧长。
    // 低两位用于区分包内帧数编码。
    unsigned config = data[0] >> 3, mode = data[0] & 3;
    // 模式三在第二个字节携带帧数。
    // 缺少这一字节时不能推测默认数量。
    unsigned count = mode == 3 ? (size > 1 ? data[1] & 63 : 0) : mode ? 2 : 1;
    unsigned us = config >= 16 ? 2500u << (config & 3) : config >= 12 ?
                  10000u << (config & 1) : (config & 3) == 3 ? 60000u : 10000u << (config & 3);
    // 按标准限制单包音频总时长。
    // 不将包长推算为采集样本数。
    return us * count <= 120000 ? us * count : 0;
}

// cubee_peer_audio_reset 撤销或切换订阅时清掉整段旧音频，包括仍在等缺包的槽位。
void cubee_peer_audio_reset(struct cubee_publisher *p)
{
    pthread_mutex_lock(&p->lock);
    cubee_voice_clear(p);
    pthread_mutex_unlock(&p->lock);
}

// cubee_peer_audio 顺序交付完整 Opus 包。正常流不额外等待，也能交付 DTX 前的尾包。
// 遇到缺包时，最早到达的后续包最多等 60 ms，之后跳到最近的可用序号。
// 期限由会话轮询推进，即使发送方此时停止发包也能交付已缓存的尾包。
int cubee_peer_audio(struct cubee_publisher *p,struct cubee_frame *f)
{
    if (!p || !f || !p->receiver) return -EINVAL;
    pthread_mutex_lock(&p->lock);
    int rc=p->failure;
    if (!rc && p->voice_ssrc) {
        unsigned offset=0;
        struct cubee_voice_packet *slot=&p->voice[p->next_voice%CUBEE_VOICE_WINDOW];
        if (!slot->frame.payload) {
            // 只在队首缺包时扫描其余七个槽。offset 选最小前向距离，oldest 选最早到达时间。
            // 两者可能来自不同的包，后到的补包不能延长整段等待期限。
            uint64_t oldest=UINT64_MAX;
            for (unsigned i=1; i<CUBEE_VOICE_WINDOW; ++i) {
                struct cubee_voice_packet *candidate=&p->voice[(p->next_voice+i)%CUBEE_VOICE_WINDOW];
                if (!candidate->frame.payload) continue;
                if (!offset) offset=i;
                if (candidate->arrived_ns<oldest) oldest=candidate->arrived_ns;
            }
            // 没有后续包时保持窗口不动，避免对 DTX 静默段反复执行丢包处理。
            // 等待期间不持锁休眠，交还工作者继续处理信令和上行媒体。
            uint64_t now=offset ? cubee_voice_now() : 0;
            if (offset && now>=oldest && now-oldest>=CUBEE_VOICE_GAP_NS)
                slot=&p->voice[(p->next_voice+offset)%CUBEE_VOICE_WINDOW];
        }
        if (slot->frame.payload) {
            // 先移交载荷，再清除槽位，保证订阅撤销不会释放已交给上层的包。
            // 跳过的槽位都已确认是空洞，不需要回收额外内存。
            *f=slot->frame;
            *slot=(struct cubee_voice_packet){0};
            p->next_voice=(uint16_t)(p->next_voice+offset+1);
            rc=1;
        }
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}

// 只有恢复帧可以改变尺寸，不允许向同一 RTP 轨道混入另一种编码。
int cubee_peer_resize(struct cubee_publisher *p,const struct cubee_frame *f)
{
    if (!p || !f || !f->width || !f->height || !f->flags || p->kind!=f->kind ||
        cubee_inspect_video(f,NULL)) return -EINVAL;
    p->width=f->width;
    p->height=f->height;
    p->waiting=true;
    return 0;
}

// 轨道标识必须与 LiveKit AddTrack 以及本次 SDP 的 msid 一致。
const char *cubee_peer_video_cid(const struct cubee_publisher *p)
{
    return p->current;
}

// 直播的麦克风在切换视频期间保持同一个名称。
// 回放在每次重新申请音轨时会分配新的 CID。
const char *cubee_peer_audio_cid(const struct cubee_publisher *p)
{
    return p->audio_cid;
}

// 视频和音频共用一个房间内的两字节 CID 命名空间。
// 避开 SDK 的初始 v0、v1、a0，达到上限明确失败，不复用历史发布身份。
static int cubee_next_cid(struct cubee_publisher *p,char id[3])
{
    static const char alphabet[]="0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    // 在修改任何发布身份之前检查剩余容量。
    // 两字节通道名必须保留末尾的 NUL 空间。
    if (p->generation>=62*62-1) return -EOVERFLOW;
    unsigned next=++p->generation;
    id[0]=alphabet[next/62];
    id[1]=alphabet[next%62];
    id[2]=0;
    // 首位映射只使用字母表之外的两个字符。
    // 既保留完整编号空间，也不重复 SDK 内部的轨道名。
    if (id[0]=='a') id[0]='_';
    if (id[0]=='v') id[0]='-';
    return 0;
}

// 服务器按接收端轨道身份关联切档。保留两条有限的媒体描述，
// 切换时仅交换发送方向，未改变的音轨和数据通道继续工作。
int cubee_peer_swap(struct cubee_publisher *p,const struct cubee_frame *f)
{
    if (!p || !p->answered || !p->video || !f || !f->flags || f->kind!=p->kind ||
        cubee_inspect_video(f,NULL)) return -EINVAL;
    // 本地收发器可以复用，服务端轨道 CID 在同一房间中必须独立。
    // 两字节与现有协议绑定一致，首位不使用语音保留前缀。
    char cid[3];
    int rc=cubee_next_cid(p,cid);
    if (rc) return rc;
    PRtcRtpTransceiver old=p->video;
    // 只有视频随画质切换。
    // 麦克风的身份、已提交时间和数据通道均不受影响。
    p->alternate=!p->alternate;
    // 首次切换才创建第二个发送器。
    // 随后的切换交替使用，有界地保存重传历史。
    // 不能在每次画质变化时增加轨道数量。
    if (p->spare) p->video=p->spare;
    else if (cubee_add_sender(p,false)) {
        p->alternate=!p->alternate;
        p->video=old;
        return -EIO;
    }
    strcpy(p->prior,p->current);
    strcpy(p->current,cid);
    p->spare=old;
    // 将旧方向设为不活动，新方向设为单向发送。
    // 下一轮 Offer 会通知 SFU 释放旧的远端订阅。
    p->spare->direction=RTC_RTP_TRANSCEIVER_DIRECTION_INACTIVE;
    p->video->direction=RTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY;
    p->answered=p->offered=false;
    // 新媒体时钟从目标档位实际采集时刻开始。
    // 音频时间线仍属于原会话。
    p->video_pts=0;
    return cubee_peer_resize(p,f);
}

// 暂停、结束和换片时将旧轨道明确标记为不活动。
// 调用者随后必须发送新的 Offer 并收到对应 Answer，数据通道始终保留。
int cubee_peer_pause(struct cubee_publisher *p)
{
    if (!p || p->receiver || !p->answered || !p->video) return -EINVAL;
    p->video->direction=RTC_RTP_TRANSCEIVER_DIRECTION_INACTIVE;
    if (p->audio) p->audio->direction=RTC_RTP_TRANSCEIVER_DIRECTION_INACTIVE;
    p->paused=true;
    p->answered=p->offered=false;
    return 0;
}

// 回放初始只协商数据通道，确认恢复帧后才知道实际编码和音轨。
// 每次操作均由服务端分配新 SID，旧的视频收发器只在编码一致时复用。
int cubee_peer_add_tracks(struct cubee_publisher *p,const struct cubee_frame *f,bool audio)
{
    struct cubee_video_info info={0};
    if (!p || (p->video && !p->paused) || !p->answered || p->receiver ||
        !f || !f->flags || cubee_inspect_video(f,&info)) return -EINVAL;
    bool again=p->video!=NULL;
    int rc=0;
    // AVC 与 HEVC 不能写入同一个 SDK 发送器。
    // 另外一种格式仅在首次遇到时申请，后续拖动不会无限增长轨道数。
    if (again && p->kind!=f->kind) {
        // 同一回放房间只会用到 AVC 和 HEVC。
        // 不能在找不到目标编码时把视频直接送入错误的发送器。
        if (p->spare && p->spare_kind!=f->kind) return -ENOTSUP;
        PRtcRtpTransceiver old=p->video;
        p->video=p->spare;
        p->spare=old;
        p->spare_kind=p->kind;
        p->alternate=!p->alternate;
        strcpy(p->prior,p->current);
    }
    p->kind=f->kind;
    if (!p->video) rc=cubee_add_sender(p,false);
    if (!rc && audio && !p->audio) rc=cubee_add_sender(p,true);
    if (rc) return rc;
    // 本轮所有发布 CID 必须重新申请。
    // 播放器不允许将上一代音轨绑定到新的录像位置。
    if (again && (rc=cubee_next_cid(p,p->current))) return rc;
    if (again && audio && (rc=cubee_next_cid(p,p->audio_cid))) return rc;
    // 回放的 AVC 级别由本次恢复帧的参数集决定。
    // 曾经发布过同一编码也需要重新核对实际参数。
    if (p->kind==CUBEE_FRAME_H264) {
        char fmtp[96];
        int n=snprintf(fmtp,sizeof(fmtp),
                       "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=%s",info.profile);
        if (n<0 || (size_t)n>=sizeof(fmtp) ||
            transceiverSetFmtp(p->video,fmtp)!=STATUS_SUCCESS) return -EPROTO;
    }
    // 静音选择仅停用既有音轨，不申请虚假的占位音轨。
    p->video->direction=RTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY;
    if (p->audio) p->audio->direction=audio ? RTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY :
                                              RTC_RTP_TRANSCEIVER_DIRECTION_INACTIVE;
    // 恢复播放先清除上一轮应答，避免在收到新 Answer 之前发送录像。
    // 两个 RTP 时间基准随同新轨道一起重建。
    p->paused=p->answered=p->offered=false;
    p->video_pts=p->audio_pts=0;
    return cubee_peer_resize(p,f);
}

// 订阅侧是应答方，先设置远端描述，立即生成 Answer，后续候选走 Trickle。
// 首次协商执行 ICE 收集，后续更新沿用原有连接。
int cubee_peer_subscribe(struct cubee_publisher *p,const char *offer,cubee_sdp_writer writer,
                         uint8_t *buf,size_t cap,size_t *written)
{
    if (!p || !p->receiver || !offer || !*offer || strlen(offer)>MAX_SESSION_DESCRIPTION_INIT_SDP_LEN)
        return -EINVAL;
    RtcSessionDescriptionInit *desc=calloc(1,sizeof(*desc));
    if (!desc) return -ENOMEM;
    // 接收方向的信令与主动发布刚好相反。
    // 先让 SDK 解析远端提供的编解码器和候选。
    desc->type=SDP_TYPE_OFFER;
    // 对端可能保留许多已停止的订阅。压缩过程中始终保留相同的活动 MID。
    bool trimmed=false;
    int rc=cubee_remote_offer(offer,desc->sdp,sizeof(desc->sdp),&trimmed);
    if (rc) goto done;
    rc=-EIO;
    // 远端描述核验失败时不会构造本地应答。
    // 测试仅报告 SDK 返回码，不输出候选或鉴权字段。
    STATUS remote=setRemoteDescription(p->pc,desc);
#ifdef CUBEE_TEST_RECEIVER
    if (remote!=STATUS_SUCCESS) fprintf(stderr,"receiver offer code=%08x\n",(unsigned)remote);
#endif
    if (remote!=STATUS_SUCCESS) goto done;
    memset(desc,0,sizeof(*desc));
    // 订阅协商和麦克风发布共用观看线程。等 ICE 收集完成会阻塞约两秒，
    // 远超听音队列的 60 ms 预算。先生成 Answer，再启动收集，避免重复携带候选。
    // 序列化时 SDP 仍归临时结构所有。
    // 编码器必须在函数返回前完成拷贝。
    STATUS answer=createAnswer(p->pc,desc);
#ifdef CUBEE_TEST_RECEIVER
    if (answer!=STATUS_SUCCESS) fprintf(stderr,"receiver answer code=%08x\n",(unsigned)answer);
#endif
    // 首次应答生成失败时尚未启动本地收集，不向信令层交付半成品。
    if (answer!=STATUS_SUCCESS) goto done;
    if (!p->ice_started) {
        // 候选回调可能同步发生。此时只进入本连接队列，不能在回调中抢先发送。
        // 重订阅只改变远端轨道映射，不启动第二轮本地收集。
        if (setLocalDescription(p->pc,desc)!=STATUS_SUCCESS) goto done;
        p->ice_started=true;
    }
    // 将旧的订阅槽以明确拒绝的形式归位，遵循 Offer 的完整顺序。
    if (trimmed && (rc=cubee_remote_answer(offer,desc->sdp,sizeof(desc->sdp)))) goto done;
    rc=writer(desc->sdp,buf,cap,written);
    if (!rc) p->answered=true;
done:
    free(desc);
    return rc;
}

// cubee_publish_frame 只接受选定轨道的完整帧，编码、尺寸和时间戳必须保持一致。
// 发送失败后关闭视频参考链，等待 IDR。返回零只代表本地提交成功。
// 发布方向保持单独的音视频时间线。
int cubee_publish_frame(struct cubee_publisher *p, const struct cubee_frame *f)
{
    // 时间戳从微秒转换为百纳秒前先检查乘法上限。
    // 载荷内存一直归媒体端所有。
    if (!p || !f || !f->payload || !f->payload_size || !f->timestamp_us || !f->duration_us ||
        f->timestamp_us > UINT64_MAX / 10) return -EINVAL;
    bool audio = f->kind == CUBEE_FRAME_OPUS_UPLINK;
    bool key = f->flags == CUBEE_FRAME_FLAG_KEYFRAME;
    // 音频流不使用视频关键帧标志。
    // 不同轨道之间的采集时刻没有可比较的先后要求。
    if (audio) {
        if (!p->audio) return -EACCES;
        if (f->flags || f->timestamp_us <= p->audio_pts || f->payload_size > 1275 ||
            cubee_opus_duration(f->payload, f->payload_size) != f->duration_us) return -EPROTO;
    } else if (p->kind != f->kind || p->width != f->width || p->height != f->height ||
               f->timestamp_us <= p->video_pts || cubee_inspect_video(f, NULL)) {
        // 非法视频意味着当前帧不能成为后续帧的参考。
        // 请求恢复的同时暂停普通帧提交。
        p->waiting = true;
        atomic_store(&p->request_idr, true);
        return -EPROTO;
    }
    // 连接可用并不等于已有视频参考链。
    // 音频时钟可以独立运行。
    if (!p->answered || !atomic_load(&p->connected) || (!audio && p->waiting && !key))
        return -EAGAIN;
    // 采集时钟为微秒，WebRTC C 核心的 Frame 输入为 100ns 单位。
    Frame frame = {.presentationTs=f->timestamp_us * 10, .decodingTs=f->timestamp_us * 10,
                   .duration=(uint64_t)f->duration_us * 10, .size=(UINT32)f->payload_size,
                   .frameData=(PBYTE)f->payload, .flags=key ? FRAME_FLAG_KEY_FRAME : 0};
    // 写入期间不能把原始缓冲区归还生产者。
    // 核心完成 RTP 分包后才结束本次借用。
    if (writeFrame(audio ? p->audio : p->video, &frame) != STATUS_SUCCESS) {
        if (!audio) {
            // 视频提交失败时保留最后一个成功的时间戳。
            // 后续恢复点仍须满足单调性。
            p->waiting = true;
            atomic_store(&p->request_idr, true);
        }
        return -EIO;
    }
    // 只有明确提交成功才更新本轨时间。
    // 网络失败不导致另一轨道跳时。
    if (audio) p->audio_pts = f->timestamp_us;
    else {
        p->video_pts = f->timestamp_us;
        // 能在等待状态通过前述门禁的只能是自带恢复参数的 IDR。
        p->waiting = false;
    }
    return 0;
}
