// 两端均在本机，候选仅由本机接口生成。测试不使用房间、云令牌或真实媒体。
// 建立 ICE、DTLS、SRTP 与 SCTP 后，必须在接收端收到帧和定向控制正文。
#include "cubee_rtc.h"
#include "room_internal.h"
#include "../webrtc/layout.h"
#include "peer.h"
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdio.h>
#include <com/amazonaws/kinesis/video/webrtcclient/Include.h>
#include "livekit_rtc.pb.h"
#include "pb_decode.h"
#include "pb_encode.h"
#include <arpa/inet.h>
#include <usrsctp.h>

// 控制端创建 _reliable 后还会创建 _lossy。
// 两条流共用 SCTP 关联，可靠流不能继承后一条流的无序或限次重传设置。
ssize_t __real_usrsctp_sendv(struct socket *, const void *, size_t, struct sockaddr *, int,
                             void *, socklen_t, unsigned int, int);

// 回环中只有控制消息使用二进制 PPID 53，DCEP 握手和媒体不参与此断言。
// 检查后把同一份参数交给真实 SCTP 实现，接收端还要解码并比对定向正文。
ssize_t __wrap_usrsctp_sendv(struct socket *so, const void *data, size_t len, struct sockaddr *to,
                             int count, void *info, socklen_t size, unsigned int type, int flags)
{
    if (type == SCTP_SENDV_SPA && info && size == sizeof(struct sctp_sendv_spa)) {
        const struct sctp_sendv_spa *spa = info;
        if (ntohl(spa->sendv_sndinfo.snd_ppid) == 53) {
            assert(!(spa->sendv_sndinfo.snd_flags & SCTP_UNORDERED));
            assert(!(spa->sendv_flags & SCTP_SEND_PRINFO_VALID));
        }
    }
    return __real_usrsctp_sendv(so, data, len, to, count, info, size, type, flags);
}

// 原子位图允许网络线程和主测试线程独立更新状态。
// 接收端回调借用的指针在连接完全释放之前保持有效。
// 每一个事件只表示一次真实回调。
// 等待条件按位组合，不依赖回调的到达顺序。
enum { ICE = 1, RELIABLE = 2, LOSSY = 4, VIDEO = 8, AUDIO = 16, MESSAGE = 32 };
static atomic_uint events;
// 已知的 Opus 静音帧用于逐字节确认音频送达。
// 不保存任何录制素材。
static const uint8_t silence[] = {0xf8, 0xff, 0xfe};

// cubee_candidate 的结束通知表示此时可以生成包含本地候选的 Answer。
static void cubee_candidate(UINT64 arg, PCHAR candidate)
{
    (void)arg;
    // 单条候选有效不代表收集结束。
    // 空通知到达后再读取完整的本地描述。
    if (!candidate) atomic_fetch_or(&events, ICE);
}

// cubee_message 在 SCTP 接收回调内核对 DataPacket，确保投递没有退化为广播。
// 协议解码区只存活到当前回调结束，禁止保存 SDK 的临时载荷。
static void cubee_message(UINT64 arg, PRtcDataChannel ch, BOOL binary, PBYTE data, UINT32 size)
{
    (void)arg;
    // 通道名、传输类型和字节上限均须匹配。
    // 任何文本回执都不能通过这项测试。
    assert(!strcmp(ch->name, "_reliable") && binary && size <= 1664);
    pb_istream_t in = pb_istream_from_buffer(data, size);
    livekit_pb_data_packet_t p = {0};
    // 使用发送方相同的官方绑定进行线协议回读。
    // 避免只检查发送接口返回值。
    assert(pb_decode(&in, LIVEKIT_PB_DATA_PACKET_FIELDS, &p));
    // 本轮授权失败的尝试不应消耗可靠包序号。
    // 首个有效回执从一开始。
    assert(p.which_value == LIVEKIT_PB_DATA_PACKET_USER_TAG && p.sequence == 1);
    // 收件人必须匹配具体的设备会话。
    // 空列表在 LiveKit 中可能被解释为广播。
    assert(p.destination_identities_count == 1 && !strcmp(*p.destination_identities, "viewer:42:test"));
    assert(p.value.user.topic && !strcmp(p.value.user.topic, "cubee.voice.control.v1"));
    // 空对象只是人工的二字节载荷。
    // 业务模块另行校验不同控制消息的字段。
    assert(p.value.user.payload && p.value.user.payload->size == 2);
    assert(!memcmp(p.value.user.payload->bytes, "{}", 2));
    // 释放解码器申请的字符串后再发出通过信号。
    // 避免主线程提前开始下一组测试。
    pb_release(LIVEKIT_PB_DATA_PACKET_FIELDS, &p);
    atomic_fetch_or(&events, MESSAGE);
}

// cubee_channel 监听远端实际打开的标签，控制响应只走可靠通道。
static void cubee_channel(UINT64 arg, PRtcDataChannel ch)
{
    (void)arg;
    if (!strcmp(ch->name, "_reliable")) {
        // 先安装可靠消息接收端。
        // 随后才允许测试工作者发送控制请求。
        assert(dataChannelOnMessage(ch, 0, cubee_message) == STATUS_SUCCESS);
        atomic_fetch_or(&events, RELIABLE);
    } else {
        // 另一条通道应为 LiveKit 约定的有损数据通道。
        // 未知第三种标签同样使测试失败。
        assert(!strcmp(ch->name, "_lossy"));
        atomic_fetch_or(&events, LOSSY);
    }
}

// cubee_received 验证 SRTP 解密和分片重组后尾部未截断。
// Annex B 的起始码在接收端可能标准化为四字节，不按原始长度强行匹配。
static void cubee_received(UINT64 kind, PFrame frame)
{
    // 音视频回调通过注册时的标识区分。
    // 回调时不依赖未受保护的全局轨道指针。
    if (kind == AUDIO) {
        assert(frame->size == sizeof(silence) && !memcmp(frame->frameData, silence, sizeof(silence)));
    } else {
        // 跨过多个 MTU 才能收到最后的标记字节。
        // 只有第一段到达不能满足断言。
        assert(frame->size >= 3000 && frame->frameData[frame->size - 1] == 0x7d);
    }
    atomic_fetch_or(&events, (unsigned)kind);
}

// cubee_receiver 按测试编码建立单向接收轨，保持生产发布侧的方向约束。
static void cubee_receiver(PRtcPeerConnection pc, RTC_CODEC codec, bool audio)
{
    RtcMediaStreamTrack t = {.codec=codec, .kind=audio ? MEDIA_STREAM_TRACK_KIND_AUDIO : MEDIA_STREAM_TRACK_KIND_VIDEO};
    // 接收方向显式设为只收。
    // 测试端无需采集设备或额外编码器。
    RtcRtpTransceiverInit opt = {.direction=RTC_RTP_TRANSCEIVER_DIRECTION_RECVONLY};
    PRtcRtpTransceiver tr = NULL;
    // 协商中声明的编解码能力需与实际轨道一致。
    // 无法协商时不能靠伪造接收事件继续。
    assert(addSupportedCodec(pc, codec) == STATUS_SUCCESS);
    assert(addTransceiver(pc, &t, &opt, &tr) == STATUS_SUCCESS);
    // SDK 会在回调返回后复用帧数据。
    // 接收检查在回调内同步完成。
    assert(transceiverOnFrame(tr, audio ? AUDIO : VIDEO, cubee_received) == STATUS_SUCCESS);
}

// cubee_wait 给候选、通道和媒体各自有限的等待预算，超时仅报告状态位。
static void cubee_wait(unsigned mask)
{
    // 每十毫秒检查一次事件位。
    // 外层测试运行器还会限制整个进程时长。
    const struct timespec delay = {.tv_nsec=10000000};
    for (unsigned i = 0; i < 500; ++i) {
        if ((atomic_load(&events) & mask) == mask) return;
        assert(!nanosleep(&delay, NULL));
    }
    // 阶段异常时只打印位图。
    // 避免诊断输出包含候选或 SDP。
    fprintf(stderr, "loopback timeout need=%u seen=%u\n", mask, atomic_load(&events));
    abort();
}

// cubee_negotiate 使用实际 LiveKit 二进制消息承载 offer 和 answer。
// 两次 SDP 都来自真实 WebRTC 核心，禁止使用硬编码候选或伪造握手状态。
static void cubee_negotiate(struct cubee_publisher *pub, PRtcPeerConnection pc)
{
    size_t size;
    // 与产品路径使用相同的消息上限。
    // SDP 结构体独立分配，降低线程栈需求。
    uint8_t *buf = malloc(32768);
    RtcSessionDescriptionInit *s = calloc(1, sizeof(*s));
    assert(s && buf);
    // 开启真实 ICE 收集，区别于不建立网络的能力探测。
    int rc = cubee_offer(pub, true, buf, 32768, &size);
    if (rc) fprintf(stderr, "offer rc=%d\n", rc);
    assert(!rc);
    // 先还原外层 SignalRequest，再向接收端交付 SDP。
    // 原始请求序列化数据不能直接作为描述。
    livekit_pb_signal_request_t req = {0};
    pb_istream_t in = pb_istream_from_buffer(buf, size);
    assert(pb_decode(&in, LIVEKIT_PB_SIGNAL_REQUEST_FIELDS, &req));
    assert(req.which_message == LIVEKIT_PB_SIGNAL_REQUEST_OFFER_TAG);
    // 首轮 Offer 在本地收集开始前生成。后续通过独立的 Trickle 消息连接两端。
    // 离线能力探测和真实回环都不能借用上一连接的候选。
    assert(req.message.offer.sdp && !strstr(req.message.offer.sdp, "a=candidate:"));
    size_t n = strlen(req.message.offer.sdp);
    assert(n < sizeof(s->sdp));
    // 复制时包含末尾 NUL。
    // 解码对象释放后副本仍须可用。
    memcpy(s->sdp, req.message.offer.sdp, n + 1);
    pb_release(LIVEKIT_PB_SIGNAL_REQUEST_FIELDS, &req);
    s->type = SDP_TYPE_OFFER;
    // 接收方先应用远端能力。
    // 后续生成的 Answer 必须来自同一连接。
    assert(setRemoteDescription(pc, s) == STATUS_SUCCESS);
    // 原描述已被核心解析，清空避免沿用旧的类型和候选。
    memset(s, 0, sizeof(*s));
    assert(setLocalDescription(pc, s) == STATUS_SUCCESS);
    cubee_wait(ICE);
    // 在接收端实际应用发布者的 Trickle 请求，包括晚于首条消息到达的候选。
    // 只等待本地接口，不访问外部 STUN 服务。
    unsigned count = 0;
    const struct timespec pause = {.tv_nsec=10000000};
    for (unsigned i=0; i<400; ++i) {
        int next = cubee_local_trickle(pub, false, buf, 32768, &size);
        if (next == -ENODATA) break;
        if (next == -EAGAIN) {
            assert(!nanosleep(&pause, NULL));
            continue;
        }
        assert(!next && size);
        livekit_pb_signal_request_t msg = {0};
        pb_istream_t stream = pb_istream_from_buffer(buf, size);
        assert(pb_decode(&stream, LIVEKIT_PB_SIGNAL_REQUEST_FIELDS, &msg));
        assert(msg.which_message == LIVEKIT_PB_SIGNAL_REQUEST_TRICKLE_TAG);
        assert(msg.message.trickle.target == LIVEKIT_PB_SIGNAL_TARGET_PUBLISHER);
        // 用真实 SDK 检查 JSON、字段长度与实际地址的兼容性。
        char *json = msg.message.trickle.candidate_init;
        RtcIceCandidateInit ice = {0};
        assert(json && deserializeRtcIceCandidateInit(json, (UINT32)strlen(json), &ice) == STATUS_SUCCESS);
        assert(addIceCandidate(pc, ice.candidate) == STATUS_SUCCESS);
        pb_release(LIVEKIT_PB_SIGNAL_REQUEST_FIELDS, &msg);
        ++count;
    }
    // 收集结束后不能重复编码最后一条，旧缓冲的长度也要归零。
    assert(count && cubee_local_trickle(pub, false, buf, 32768, &size) == -ENODATA && !size);
    // 接收端维持原来的完整 Answer 路径，独立验证两种候选交付方式。
    assert(createAnswer(pc, s) == STATUS_SUCCESS);
    livekit_pb_signal_response_t res = {0};
    res.which_message = LIVEKIT_PB_SIGNAL_RESPONSE_ANSWER_TAG;
    memcpy(res.message.answer.type, "answer", 7);
    // 编码时临时借用 SDK 的 SDP 缓冲。
    // 直到编码调用返回才允许释放。
    res.message.answer.sdp = s->sdp;
    pb_ostream_t out = pb_ostream_from_buffer(buf, 32768);
    assert(pb_encode(&out, LIVEKIT_PB_SIGNAL_RESPONSE_FIELDS, &res));
    // 畸形消息不得破坏当前协商，成功后禁止重放同一份 Answer。
    livekit_pb_signal_response_t reply = {0};
    pb_istream_t truncated = pb_istream_from_buffer(buf,out.bytes_written-1);
    assert(!pb_decode(&truncated,LIVEKIT_PB_SIGNAL_RESPONSE_FIELDS,&reply));
    // 模拟房间层对完整响应只解码一次。错误的描述方向不得改变发布阶段。
    pb_istream_t response = pb_istream_from_buffer(buf,out.bytes_written);
    assert(pb_decode(&response,LIVEKIT_PB_SIGNAL_RESPONSE_FIELDS,&reply));
    assert(reply.which_message == LIVEKIT_PB_SIGNAL_RESPONSE_ANSWER_TAG);
    reply.message.answer.type[0] = 'x';
    assert(cubee_answer(pub,&reply.message.answer) == -EPROTO);
    reply.message.answer.type[0] = 'a';
    assert(!cubee_answer(pub,&reply.message.answer));
    assert(cubee_answer(pub,&reply.message.answer) == -EINVAL);
    pb_release(LIVEKIT_PB_SIGNAL_RESPONSE_FIELDS,&reply);
    // 应用 Answer 后传输层拥有必要的副本。
    // 通道建立不能依赖测试输入区的生命周期。
    free(s);
    free(buf);
    cubee_wait(RELIABLE | LOSSY);
    // 对端收到 OPEN 和本端收到其 ACK 分属不同的网络线程。
    // 在相同的五秒期限内等待可靠通道，避免把单向就绪当成双向握手。
    uint32_t next = 0;
    for (unsigned i = 0; i < 500 && cubee_peer_sequence(pub, &next) == -EAGAIN; ++i) {
        const struct timespec delay = {.tv_nsec=10000000};
        assert(!nanosleep(&delay, NULL));
    }
    assert(next == 1);
}

// cubee_exchange 合成超过 MTU 的 IDR，覆盖 AVC FU-A 和 HEVC FU 分片。
// 不依赖视频解码器，接收端只比较重组结果，不据此推断画质。
static void cubee_exchange(struct cubee_publisher *pub, uint8_t kind)
{
    // 头部只保留参数集和首片必要字节。
    // 后续填充用来制造真实的 RTP 分片。
    static const uint8_t avc[] = {0,0,0,1,0x67,0x42,0xe0,31, 0,0,0,1,0x68,1, 0,0,0,1,0x65,0x80};
    static const uint8_t hevc[] = {0,0,0,1,64,1,1, 0,0,0,1,66,1,1, 0,0,0,1,68,1,1, 0,0,0,1,38,1,128};
    uint8_t au[3000];
    // 非零尾部使组包缺失可观测。
    // 填充值不会构造额外的起始码。
    memset(au, 0x7d, sizeof(au));
    if (kind == CUBEE_FRAME_H264) memcpy(au, avc, sizeof(avc));
    else memcpy(au, hevc, sizeof(hevc));
    // 两条轨道的包时长不同。
    // 接收方不能沿用视频时钟解析音频。
    struct cubee_frame v = {.kind=kind, .width=1280, .height=720, .flags=1,
        .duration_us=40000, .payload=au, .payload_size=sizeof(au)};
    struct cubee_frame a = {.kind=CUBEE_FRAME_OPUS_UPLINK, .duration_us=20000,
        .payload=silence, .payload_size=sizeof(silence)};
    const uint8_t msg[] = "{}";
    // 无效的观看身份和不匹配的会话都必须在本地拒绝。
    // 它们不会发送到测试对端。
    assert(cubee_send_control(pub, "other", "viewer:42:test", msg, 2) == -EACCES);
    assert(cubee_send_control(pub, "test", "viewer:x:test", msg, 2) == -EACCES);
    assert(!cubee_send_control(pub, "test", "viewer:42:test", msg, 2));
    // 只发送一个 Opus 包，验证静音前的最后一个包独立到达。
    // 视频仍需要下一帧的边界才能验证通用多分片重组。
    a.timestamp_us = 20000;
    assert(!cubee_publish_frame(pub, &a));
    for (unsigned i = 1; i <= 6; ++i) {
        v.timestamp_us = i * 40000;
        assert(!cubee_publish_frame(pub, &v));
        // 给本机网络线程留出运行机会。
        // 此测试不测量编码器帧率。
        const struct timespec delay = {.tv_nsec=20000000};
        assert(!nanosleep(&delay, NULL));
    }
    // 必须同时收到两条媒体轨道和可靠用户消息。
    // 任一通道丢失都不能视作整体成功。
    cubee_wait(AUDIO | VIDEO | MESSAGE);
    // 重送同一视频 PTS 会破坏时间单调性。
    // 恢复请求只能被取走一次。
    assert(cubee_publish_frame(pub, &v) == -EPROTO);
    assert(cubee_take_idr(pub) && !cubee_take_idr(pub));
}

// cubee_pair 每个编码有独立的候选与轨道，防止上轮事件掩盖失败。
static void cubee_pair(uint8_t kind)
{
    // 只有上一轮两端都释放后才清空事件。
    // 旧的候选和通道不能参与本轮判断。
    atomic_store(&events, 0);
    struct cubee_publisher *pub = NULL;
    PRtcPeerConnection pc = NULL;
    RtcConfiguration *cfg = calloc(1, sizeof(*cfg));
    assert(cfg);
    // 没有提供任何 ICE 服务器。
    // 双方只交换本机实际收集到的候选。
    cfg->iceTransportPolicy = ICE_TRANSPORT_POLICY_ALL;
    // 核心默认收集窗口为十秒，必须在外层三秒截止前交付结束通知。
    cfg->kvsRtcConfiguration.iceLocalCandidateGatheringTimeout = 2 * HUNDREDS_OF_NANOS_IN_A_SECOND;
    assert(!cubee_publisher_new(&pub, kind, 1280, 720, true));
    assert(createPeerConnection(cfg, &pc) == STATUS_SUCCESS);
    free(cfg);
    // 所有回调都要在生成描述之前安装。
    // 避免错过本地快速收集时的完成通知。
    assert(peerConnectionOnIceCandidate(pc, 0, cubee_candidate) == STATUS_SUCCESS);
    assert(peerConnectionOnDataChannel(pc, 0, cubee_channel) == STATUS_SUCCESS);
    // 只为当前测试编码创建一条视频轨道。
    // 不能在 HEVC 失败后回退 AVC 冒充成功。
    cubee_receiver(pc, kind == CUBEE_FRAME_H265 ? RTC_CODEC_H265 :
                   RTC_CODEC_H264_PROFILE_42E01F_LEVEL_ASYMMETRY_ALLOWED_PACKETIZATION_MODE, false);
    cubee_receiver(pc, RTC_CODEC_OPUS, true);
    cubee_negotiate(pub, pc);
    cubee_exchange(pub, kind);
    // 校验关闭后指针被清空。
    // 接收端的资源由测试独立回收。
    assert(!cubee_publisher_close(&pub) && !pub);
    assert(closePeerConnection(pc) == STATUS_SUCCESS);
    assert(freePeerConnection(&pc) == STATUS_SUCCESS);
}

// cubee_receipt 使用官方字段号的最小 TrackPublishedResponse。
// type=video 和 cid=v0 匹配时交付真实 SID，截断及轨道类型不符必须拒绝。
static void cubee_receipt(void)
{
    // 信封由独立的固定字节构造。
    // 生成绑定默认忽略发布回执，不能以该绑定生成这个测试向量。
    uint8_t ack[] = {0x32, 14, 0x0a, 2, 'v','0', 0x12, 8, 0x0a, 4, 'T','R','_','1', 0x10, 1};
    char sid[64];
    bool audio;
    assert(!cubee_publication(ack, sizeof(ack), &audio, sid));
    assert(!audio && !strcmp(sid, "TR_1"));
    // 订阅迟到不能让上一代 SID 触发新轨刷新。测试真实字段号、截断和尾随消息。
    const uint8_t sub[]={0xba,1,6,0x0a,4,'T','R','_','1',0};
    assert(cubee_video_subscribed(sub,sizeof(sub)-1,sid)==1);
    assert(!cubee_video_subscribed(sub,sizeof(sub)-1,"TR_2"));
    assert(cubee_video_subscribed(sub,sizeof(sub)-2,sid)==-EPROTO);
    assert(cubee_video_subscribed(sub,sizeof(sub),sid)==-EPROTO);
    assert(cubee_video_subscribed(ack,sizeof(ack),sid)==-ENOMSG);
    assert(cubee_publication(ack, sizeof(ack)-1, &audio, sid) == -EPROTO);
    // 仅更换 cid 不能改变回执里的真实媒体类型。
    // 此时视频 SID 不能用于音频。
    ack[4] = 'a';
    assert(cubee_publication(ack, sizeof(ack), &audio, sid) == -EPROTO);
    // 同时修改媒体类型后才构成有效的音频回执。
    ack[15] = 0;
    assert(!cubee_publication(ack, sizeof(ack), &audio, sid) && audio);
}

// 平台只配置 STUN 时可避免域名解析。显式中继和混合配置必须完整保留。
static void cubee_room_servers(void)
{
    const char *own="stun:192.0.2.1:3478";
    char *urls[]={"stun:edge.invalid:3478","stun:other.invalid:3478"};
    livekit_pb_ice_server_t server={.urls_count=2,.urls=urls};
    livekit_pb_join_response_t join={.ice_servers_count=1,.ice_servers={server}};
    struct cubee_ice_config ice;
    assert(!cubee_room_ice(&ice,&join,own));
    assert(ice.count==1 && ice.servers[0].url==own && !ice.servers[0].credential);
    // 未启用直连、仅主机候选、服务器没有配置 ICE 都不能额外引入地址。
    assert(!cubee_room_ice(&ice,&join,NULL) && ice.count==2 && ice.servers[0].url==urls[0]);
    assert(!cubee_room_ice(&ice,&join,"") && ice.count==2);
    join.ice_servers_count=0;
    assert(!cubee_room_ice(&ice,&join,own) && !ice.count);
    join.ice_servers_count=1;
    // 强制中继时即使服务端只给 STUN 也不改变策略，稍后由建连层拒绝。
    join.has_client_configuration=true;
    join.client_configuration.force_relay=LIVEKIT_PB_CLIENT_CONFIG_SETTING_ENABLED;
    assert(!cubee_room_ice(&ice,&join,own) && ice.relay && ice.count==2);
    join.has_client_configuration=false;
    urls[1]="turn:relay.invalid:3478";
    join.ice_servers[0].username="fixture";
    assert(!cubee_room_ice(&ice,&join,own) && !ice.relay && ice.count==2);
    assert(ice.servers[1].url==urls[1] && ice.servers[1].username==join.ice_servers[0].username);
    urls[1]=NULL;
    assert(cubee_room_ice(&ice,&join,own)==-EPROTO);
}

// main 在同一进程连续建连，覆盖旧连接回收后再次创建的路径。
// 同一负载类型在两个档位交替出现。旧槽只标记来源，活动槽完整保留。
static void cubee_inactive_source(void)
{
    char offer[]="m=video 9 RTP/AVP 96\r\na=mid:0\r\na=inactive\r\n"
                 "a=ssrc:17 cname:old\r\na=ssrc:17 msid:cubee v0\r\na=msid:cubee v0\r\n"
                 "a=ssrc-group:FID 17 18\r\na=ssrc:17 label:v0\r\n"
                 "m=video 9 RTP/AVP 96\r\na=mid:1\r\na=sendonly\r\n"
                 "a=ssrc:23 cname:now\r\na=msid:cubee v1\r\n";
    cubee_disable_sources(offer);
    assert(!strcmp(offer,"m=video 9 RTP/AVP 96\r\na=mid:0\r\na=inactive\r\n"
                         "a=ssrc:17 cname:old\r\nm=video 9 RTP/AVP 96\r\na=mid:1\r\na=sendonly\r\n"
                         "a=ssrc:23 cname:now\r\na=msid:cubee v1\r\n"));
}

int main(void)
{
    cubee_inactive_source();
    assert(!cubee_rtc_init());
    // 先单独验证服务器回执分支。
    // 再启动实际传输，以便区分两类失败。
    cubee_receipt();
    cubee_room_servers();
    cubee_pair(CUBEE_FRAME_H265);
    cubee_pair(CUBEE_FRAME_H264);
    assert(!cubee_rtc_shutdown());
    return 0;
}
