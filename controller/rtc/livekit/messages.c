// 负责 LiveKit 的协议编码和信令到 WebRTC 参数的转换。
// 只有完成入房校验后才可消费响应中的 ICE 设置。每次调用只同步借用输入。
#define _POSIX_C_SOURCE 200809L
#include "room_internal.h"
#include "peer.h"
#include "pb_encode.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

// cubee_send_control 使用 LiveKit DataPacket 发送单收件人的控制响应。
// 只允许 viewer:<十进制用户编号>:<会话>，与现有音频和画质协议共用主题。
int cubee_send_control(struct cubee_publisher *p, const char *session, const char *viewer,
                       const uint8_t *payload, size_t size)
{
    // 正文预算与现有画质、语音信封一致。
    // 不能为单个字段单独扩容。
    if (!p || !payload || !size || size > 1024) return -EINVAL;
    // 限制完整身份的字节数。
    // 空会话不能退化成任意后缀通配。
    if (!session || !*session || !viewer || strnlen(viewer, 513) > 512 ||
        strncmp(viewer, "viewer:", 7)) return -EACCES;
    const char *id = viewer + 7;
    // 十进制 ID 不允许带符号或空格。
    // 会话剩余部分必须逐字节相等。
    size_t digits = strspn(id, "0123456789");
    if (!digits || id[digits] != ':' || strcmp(id + digits + 1, session)) return -EACCES;
    // 两层地址、主题与控制正文均计入容量，编码失败不会发送半包。
    uint8_t buf[2200];
    return cubee_send_user(p,viewer,"cubee.voice.control.v1",payload,size,buf,sizeof(buf));
}

// 协议的字符串与二进制均采用长度分隔格式。
// 这里使用独立的原始字段写入，以便兼容官方精简绑定省略的历史字段。
static bool cubee_field(pb_ostream_t *out,uint32_t tag,const void *data,size_t size)
{
    return pb_encode_tag(out,PB_WT_STRING,tag) && pb_encode_string(out,data,size);
}

// 旧版 SDK 还在 UserPacket 的第六个字段写入目标。
// 同一值同时放入 DataPacket，兼容两代接收方，禁止向房间广播。
static bool cubee_user_packet(pb_ostream_t *out,const char *viewer,const char *topic,
                              const uint8_t *data,size_t size)
{
    return cubee_field(out,LIVEKIT_PB_USER_PACKET_PAYLOAD_TAG,data,size) &&
           cubee_field(out,LIVEKIT_PB_USER_PACKET_TOPIC_TAG,topic,strlen(topic)) &&
           cubee_field(out,6,viewer,strlen(viewer));
}

// 可靠类型为协议缺省值。消息序号只在 SCTP 同步接受该包后提交。
// 容量由调用者控制，正文不会被额外复制到堆上的 protobuf 对象。
int cubee_send_user(struct cubee_publisher *p,const char *viewer,const char *topic,
                    const uint8_t *data,size_t size,uint8_t *buf,size_t capacity)
{
    uint32_t sequence;
    // 所有业务共用同一条可靠通道。
    // 编码前取得可用序号，失败时不会留下中断的序列。
    int rc=cubee_peer_sequence(p,&sequence);
    if (rc) return rc;
    // 先计算内层长度，再直接编码进最终缓冲区。
    // 两次编码同步进行，输入在此期间由外层持有且不变。
    pb_ostream_t inner=PB_OSTREAM_SIZING;
    pb_ostream_t out=pb_ostream_from_buffer(buf,capacity);
    // UserPacket 是嵌入的长度分隔消息。
    // 外层长度与实际编码均使用同一份有效载荷。
    if (!cubee_user_packet(&inner,viewer,topic,data,size) ||
        !pb_encode_tag(&out,PB_WT_STRING,LIVEKIT_PB_DATA_PACKET_USER_TAG) ||
        !pb_encode_varint(&out,inner.bytes_written) ||
        !cubee_user_packet(&out,viewer,topic,data,size) ||
        !cubee_field(&out,LIVEKIT_PB_DATA_PACKET_DESTINATION_IDENTITIES_TAG,viewer,strlen(viewer)) ||
        !pb_encode_tag(&out,PB_WT_VARINT,LIVEKIT_PB_DATA_PACKET_SEQUENCE_TAG) ||
        !pb_encode_varint(&out,sequence)) return -EMSGSIZE;
    return cubee_peer_data(p,buf,out.bytes_written);
}

// cubee_room_ice 只展开一次入房配置。保持原有地址上限和强制中继策略。
// 只有全为普通 STUN 时才用本次平台校验过的数字地址，避免两个 SDK 重复查 DNS。
// 混合 TURN、未知协议及无地址的场景仍由原有 SDK 适配层分别处理。
int cubee_room_ice(struct cubee_ice_config *ice, const livekit_pb_join_response_t *join,
                   const char *stun)
{
    if (!join || !ice) return -EINVAL;
    *ice=(struct cubee_ice_config){.relay=join->has_client_configuration &&
        join->client_configuration.force_relay==LIVEKIT_PB_CLIENT_CONFIG_SETTING_ENABLED};
    bool local=stun && *stun && !ice->relay;
    for (unsigned i=0; i<join->ice_servers_count; ++i) {
        const livekit_pb_ice_server_t *server=join->ice_servers+i;
        for (unsigned j=0; j<server->urls_count; ++j) {
            // 先完整校验数量，禁止用合并掩盖超限或缺失的地址。
            const char *url=server->urls[j];
            if (ice->count==CUBEE_ICE_LIMIT || !url) return -EPROTO;
            if (strncmp(url,"stun:",5) || !url[5]) local=false;
            ice->servers[ice->count++]=(struct cubee_ice_server){
                url,server->username,server->credential
            };
        }
    }
    if (local && ice->count) {
        // STUN 仅发现当前套接字的映射。两个 Peer 仍独立建连和检查候选。
        ice->servers[0]=(struct cubee_ice_server){.url=stun};
        ice->count=1;
    }
    return 0;
}

// cubee_trickle 将服务端增量发布候选交给 WebRTC 解析，拒绝跨连接混用。
// 最后的空标志无需创建候选；单次 JSON 的长度也受协议预算约束。
int cubee_trickle(struct cubee_publisher *p, livekit_pb_trickle_request_t *t)
{
    if (!p || !t || t->target != LIVEKIT_PB_SIGNAL_TARGET_PUBLISHER) return -EINVAL;
    if (!t->candidate_init || !*t->candidate_init) return t->final ? 0 : -EPROTO;
    return cubee_peer_candidate(p,t->candidate_init);
}

// cubee_encode_request 直接写入调用方的有界二进制消息区，不记录或泄露 SDP。
static int cubee_encode_request(const livekit_pb_signal_request_t *req, uint8_t *buf,
                                size_t capacity, size_t *written)
{
    // 写入范围由信令工作者持有。
    // 编码器不会自行扩展输出。
    pb_ostream_t stream = pb_ostream_from_buffer(buf, capacity);
    if (!pb_encode(&stream, LIVEKIT_PB_SIGNAL_REQUEST_FIELDS, req)) return -EMSGSIZE;
    // 上层使用实际编码长度。
    // 尾部未写字节不能作为额外协议字段发送。
    *written = stream.bytes_written;
    return 0;
}

// SDK 的本地候选已经是 RTCIceCandidateInit JSON，按原样放入官方信令。
// 编码失败或网络失败都会关闭本次房间，候选不能跨授权重发。
int cubee_local_trickle(struct cubee_publisher *pub, bool subscriber, uint8_t *buf, size_t capacity, size_t *written)
{
    if (!buf || !capacity || !written) return -EINVAL;
    *written = 0;
    livekit_pb_signal_request_t req = {0};
    // 相同的 JSON 属于不同的 PeerConnection，必须显式区分信令目标。
    // 候选收集结束只影响本地取队列，不把空字符串编码成候选。
    req.which_message = LIVEKIT_PB_SIGNAL_REQUEST_TRICKLE_TAG;
    req.message.trickle.target = subscriber ? LIVEKIT_PB_SIGNAL_TARGET_SUBSCRIBER :
                                              LIVEKIT_PB_SIGNAL_TARGET_PUBLISHER;
    int rc = cubee_peer_local(pub, &req.message.trickle.candidate_init);
    if (rc) return rc;
    // protobuf 同步复制字符串，只在编码期间借用队列移交的内存。
    rc = cubee_encode_request(&req, buf, capacity, written);
    free(req.message.trickle.candidate_init);
    return rc;
}

// cubee_track_request 与官方 SDK 使用相同的 cid、来源和单层视频语义。
// 麦克风未获许可时连轨道描述都不创建。
int cubee_track_named(struct cubee_publisher *p, bool audio, bool playback, uint8_t *buf,
                        size_t capacity, size_t *written)
{
    if (!p || !buf || !written || !capacity) return -EINVAL;
    *written = 0;
    // 没有上行轨道时拒绝声明麦克风来源。
    // 后续不能靠临时打开音频绕过协商。
    uint16_t width, height;
    int rc = cubee_peer_track(p,audio,&width,&height);
    if (rc) return rc;
    livekit_pb_signal_request_t req = {0};
    req.which_message = LIVEKIT_PB_SIGNAL_REQUEST_ADD_TRACK_TAG;
    // 本地轨道名可供平台展示。
    // cid 服务于 SDP 和发布回执的关联。
    livekit_pb_add_track_request_t *m = &req.message.add_track;
    // 首次建轨的本地标识固定，后续发布使用本轮生成的标识。
    // 回放的音视频代次同步变化，直播切档则保留原来的麦克风。
    memcpy(m->cid, audio ? cubee_peer_audio_cid(p) : cubee_peer_video_cid(p), 3);
    // 观看者根据发布名选择实时摄像头或录像轨道。使用原设备端的固定名称。
    const char *name=playback ? (audio ? "playback.audio" : "playback.video") :
                               (audio ? "ipc-microphone" : "ipc-camera");
    // 浏览器按固定的轨道名筛选来源。
    // 实际关联视频时还要依靠服务端返回的 SID。
    strcpy(m->name,name);
    // 类型区分音视频。
    // 来源标识对应设备实际的摄像头和麦克风。
    m->type = audio ? LIVEKIT_PB_TRACK_TYPE_AUDIO : LIVEKIT_PB_TRACK_TYPE_VIDEO;
    m->source = audio ? LIVEKIT_PB_TRACK_SOURCE_MICROPHONE : LIVEKIT_PB_TRACK_SOURCE_CAMERA;
    if (!audio) {
        // 每次只启用一个编码档位。
        // 单层使用 HIGH 枚举，与产品画质名称无关。
        m->layers_count = 1;
        m->layers[0].quality = LIVEKIT_PB_VIDEO_QUALITY_HIGH;
        // 轨道和层使用一致的实际像素尺寸。
        // 尺寸来自媒体端已经确认的首帧。
        m->layers[0].width = m->width = width;
        m->layers[0].height = m->height = height;
    }
    return cubee_encode_request(&req, buf, capacity, written);
}

// 默认入口用于直播。回放在数据通道准备后显式指定自己的发布名。
int cubee_track_request(struct cubee_publisher *p,bool audio,uint8_t *buf,size_t cap,size_t *n)
{
    return cubee_track_named(p,audio,false,buf,cap,n);
}

// cubee_write_offer 在 SDP 临时结构释放前写完 SignalRequest。
// 发布核心无需依赖协议编码库或知道外层消息的字段号。
static int cubee_write_offer(char *sdp, uint8_t *buf, size_t capacity, size_t *written)
{
    livekit_pb_signal_request_t req = {0};
    req.which_message = LIVEKIT_PB_SIGNAL_REQUEST_OFFER_TAG;
    // type 使用官方约定的小写文本。
    // SDP 指针只在同步编码过程中借出。
    memcpy(req.message.offer.type, "offer", 6);
    req.message.offer.sdp = sdp;
    return cubee_encode_request(&req, buf, capacity, written);
}

// cubee_offer 只在本次同步调用中提供编码函数，不注册跨线程回调。
int cubee_offer(struct cubee_publisher *p, bool gather, uint8_t *buf,
                size_t capacity, size_t *written)
{
    return cubee_peer_offer(p,gather,cubee_write_offer,buf,capacity,written);
}

// cubee_answer 消费已经解码的 Answer，避免对完整 SDP 再解码一次。
// 调用者核对外层 oneof 并在此函数返回后统一释放消息。
int cubee_answer(struct cubee_publisher *p, const livekit_pb_session_description_t *answer)
{
    if (!answer || strcmp(answer->type,"answer") || !answer->sdp) return -EPROTO;
    return cubee_peer_answer(p,answer->sdp);
}
