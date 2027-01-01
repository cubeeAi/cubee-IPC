// LiveKit 发布会话。连接、信令和媒体提交由同一工作者串行调度。
// 未经服务端确认的轨道不得用于发送；候选与 SID 在关房时一起失效。
#define _POSIX_C_SOURCE 200809L
#include "cubee_room.h"
#include "cubee_signal.h"
#include "cubee_video.h"
#include "room_internal.h"
#include "peer.h"
#include "direct.h"
#include "pb_decode.h"
#include "pb_encode.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// 对讲麦克风由客户端先静音预发布，这个阶段必须可以用于开启握手。
// 只有同一条发布解除过静音、随后再次静音，才表示应停止对讲播放。
enum cubee_track_phase {
    CUBEE_TRACK_NONE,
    CUBEE_TRACK_PREMUTED,
    CUBEE_TRACK_UNMUTED,
    CUBEE_TRACK_STOPPED
};

// 保存一次观看的可变状态，不缓存 JWT。复用同一消息区收发，避免额外 SDP 副本。
// 观看者数量沿用原主控限制，身份只能由认证后的参与者列表更新。
struct cubee_room {
#ifdef CUBEE_TEST_RECEIVER
    // 双端验收的观察者只订阅本轮名册已公布的视频，用于模拟真实客户端的发布事件。
    // 新旧轨道可在一份快照中短暂并存。只在隔离观察端保存这两个 SID。
    char observed_video[8][2][64];
#endif
    // 信令连接拥有短期授权头。
    // 上层凭据在入房调用返回后即可释放。
    struct cubee_signal *signal;
    // 发布端管理本次协商的轨道及数据通道。
    // 未创建时也能执行关闭。
    struct cubee_publisher *pub, *sub;
    // 参与者身份用于定向控制，SID 用于核对是否仍是原连接。
    // 订阅状态只保留一名对讲者。
    // 设备身份供下行目的地址复核。
    char viewer_sid[8][32],tracks[8][64],talk_sid[64],talker[257],device[257];
    // 只在服务端授权订阅后建立接收端。
    // 设备不能自行扩大 Token 允许的权限。
    bool allow_sub, subscribed;
    // 每个观看槽保存当前对讲麦克风发布及其静音阶段。
    // ParticipantInfo 每次给出完整快照，阶段用于记住该 SID 是否曾经解除静音。
    unsigned char track_phase[8];
    // 服务端已见到参与者与其传输通道已经可用是两个不同的阶段。
    // ACTIVE 只用于控制初次发送时机，不扩大该参与者的权限。
    bool active[8];
    // 发布端的直连授权还要求当前观看者仍有可靠数据权限。
    // 名册中的空槽不参与判断，离房后其余字段可能仍保留上次快照。
    // 强制中继属于房间服务端策略，优先于本设备可选策略。
    bool can_data[8], relay;
    struct cubee_direct *direct;
    // 另一路 TLS 只在具备直连授权时创建，由房间线程单次接管。
    struct cubee_early *early;
    // 直连抢先取走恢复点时原轨必须重新从关键帧起播。
    bool previewed;
    int64_t first_retry;
    // 首个 Answer 成功前保持为零，不能让先到的候选消耗唯一一次 ICE 重启。
    int64_t publisher_progress;
    bool subscription_idr;
    // 只在直播工作者调用时检查空房。名册与计时均归信令工作者持有。
    // 首次并行建会与已有观看者离房采用不同的等待预算。
    bool viewer_seen;
    int64_t empty_deadline;
    // 每个身份至多保存五百一十二字节。
    // 空字符串表示可用槽位。
    char session[513], viewers[8][513];
    // 未收到相应回执时字段为空。
    // 两个 SID 必须分别确认。
    char video_sid[64], audio_sid[64];
    // 两个期限均使用单调毫秒。
    // pending_since 为零表示没有未确认的心跳。
    int64_t next_ping, pending_since;
    // 直播允许先交付 SRTP。可靠控制仍受原协商截止时间约束。
    int64_t control_deadline;
    int interval, timeout;
    // audio 决定需要等待的轨道集合。
    // ready 还要求当前传输处于可用状态。
    bool audio, ready;
    // 发布端已选中的中继类型，和平台是否强制中继是两个独立条件。
    bool tcp_relay;
    // 收集结束且本地队列排空后，媒体循环不再访问候选锁。
    // 两条连接的 ICE 收集可能重叠，也可能在不同时间开始。
    // sub_started 表示本地已发送第一次 Answer，不表示对讲获批。
    // sub_done 只结束本地候选投递，远端仍可发来增量候选。
    bool local_done, sub_started, sub_done;
    // 短期 Token 仅控制入房，active_until 控制已经建立的会话。
    time_t active_until;
    // 这个区域只能由当前房间工作者串行使用。
    // 任何解码引用都不得延长到下一次读写。
    uint8_t buf[CUBEE_SIGNAL_LIMIT];
};

// cubee_publication 补读官方 livekit_rtc.proto 中被嵌入式 options 忽略的字段。
// SignalResponse.track_published=6，子字段 cid=1 和 track=2。
// TrackInfo 仍用官方描述表解码，类型与本端创建的 cid 必须相符。
static int cubee_publication_for(const uint8_t *buf,size_t size,bool *audio,char sid[64],
                                 const char *video_cid,const char *audio_cid)
{
    if (!buf || !size || size > CUBEE_SIGNAL_LIMIT || !audio || !sid) return -EINVAL;
    // 先识别顶层 oneof 标记。
    // 其他常规消息交给完整的官方解码器。
    pb_istream_t in = pb_istream_from_buffer(buf, size), sub;
    bool eof;
    pb_wire_type_t wire;
    uint32_t tag;
    if (!pb_decode_tag(&in, &wire, &tag, &eof)) return -EPROTO;
    // track_unpublished=17 表示平台已撤回轨道，禁止沿用旧 SID。
    if (tag == 17) return -ECONNRESET;
    if (tag != 6) return -ENOMSG;
    // 发布回执必须是长度分隔的子消息。
    // 禁止在同一信封尾部追加第二个操作。
    if (wire != PB_WT_STRING || !pb_make_string_substream(&in, &sub) || in.bytes_left)
        return -EPROTO;
    // 可变的轨道字段由 nanopb 管理。
    // 无论业务验证结果如何都需要释放。
    livekit_pb_track_info_t track = {0};
    // 匹配本端固定的两字节标识。
    // 第三字节留作字符串终止位。
    char cid[3] = {0};
    int rc = -EPROTO;
    // 不要求两个字段按编号顺序到达，但拒绝重复结果及嵌套长度越界。
    while (sub.bytes_left) {
        if (!pb_decode_tag(&sub, &wire, &tag, &eof)) goto done;
        if (tag == 1) {
            // 单独建立受长度约束的子流。
            // 禁止把后面的轨道字段误读为 cid 后缀。
            pb_istream_t part;
            if (wire != PB_WT_STRING || cid[0] || !pb_make_string_substream(&sub, &part) ||
                part.bytes_left != 2 || !pb_read(&part, (pb_byte_t *)cid, 2) ||
                !pb_close_string_substream(&sub, &part) ||
                (strcmp(cid,audio_cid) && strcmp(cid,video_cid))) goto done;
        } else if (tag == 2) {
            // 未知的轨道媒体种类不能用于补齐别的发布请求。
            // 实际类型在两个字段收齐后一起校验。
            if (wire != PB_WT_STRING || track.sid ||
                !pb_decode_delimited(&sub, LIVEKIT_PB_TRACK_INFO_FIELDS, &track)) goto done;
        } else if (!pb_skip_field(&sub, wire)) goto done;
    }
    // 回执字段顺序由服务端编码器决定。
    // 关闭子流后才能确认读取没有越过外层边界。
    if (!pb_close_string_substream(&in, &sub) || !cid[0] || !track.sid || !*track.sid ||
        strlen(track.sid) >= 64 || track.type != (!strcmp(cid,audio_cid) ? LIVEKIT_PB_TRACK_TYPE_AUDIO :
        LIVEKIT_PB_TRACK_TYPE_VIDEO)) goto done;
    // SID 仅由服务器给出，拒绝截断或依据本地 trackId 推算。
    memcpy(sid, track.sid, strlen(track.sid) + 1);
    *audio = !strcmp(cid,audio_cid);
    rc = 0;
done:
    // 解码成功后 sid 仍是临时分配的数据。
    // 对外只提供已检查长度的独立副本。
    pb_release(LIVEKIT_PB_TRACK_INFO_FIELDS, &track);
    return rc;
}

// 初始轨道使用本地固定名称。后续代次则核对当前协商分配的实际 CID。
int cubee_publication(const uint8_t *buf,size_t size,bool *audio,char sid[64])
{
    return cubee_publication_for(buf,size,audio,sid,"v0","a0");
}

// cubee_participant 只接纳 viewer:<数字>:<当前会话>，离房立即撤销。
// 参与者表不代表已授予发话权限，也不自动开启音频订阅。
static void cubee_participant(struct cubee_room *r, const livekit_pb_participant_info_t *p,size_t size,bool joining)
{
    const char *id = p->identity;
    // 过滤其他设备和非观看身份。
    // 不从数据通道正文补造参与者。
    if (!id || strncmp(id, "viewer:", 7) || strlen(id) > 512) return;
    size_t digits = strspn(id + 7, "0123456789");
    // 会话后缀必须整体相等。
    // 平台的数字用户 ID 不能包含额外分隔符。
    if (!digits || id[7 + digits] != ':' || strcmp(id + 8 + digits, r->session)) return;
    // 拒绝无法匹配当前名册的匿名参与者。
    // 上层控制缓冲区采用与这里相同的身份长度限制。
    if (!*p->sid || strlen(id)>256) return;
    // 更新已有身份优先于分配新槽。
    // 房间超过八名观看者时不再授权额外控制来源。
    int slot=-1;
    for (unsigned i=0;i<8;++i) {
        if (!strcmp(r->viewers[i],id)) {
            slot=(int)i;
            break;
        }
        if (!r->viewers[i][0]) slot=(int)i;
    }
    if (slot<0) return;
    // SID 用于区分身份相同但已经重新入房的参与者。
    // 连接退役时保存的 ACTIVE 标记不再单独生效。
    // 后续同名参与者必须随新 SID 重新确认活跃状态。
    if (p->state==LIVEKIT_PB_PARTICIPANT_INFO_STATE_DISCONNECTED) {
        // 离场事件可能落后于相同身份重新加入。
        // 只有退出事件仍属于这条连接时才撤销记录。
        if (!strcmp(r->viewer_sid[slot],p->sid)) {
            r->viewers[slot][0]=r->viewer_sid[slot][0]=r->tracks[slot][0]=0;
            r->track_phase[slot]=CUBEE_TRACK_NONE;
        }
        return;
    }
    if (p->state!=LIVEKIT_PB_PARTICIPANT_INFO_STATE_JOINED &&
        p->state!=LIVEKIT_PB_PARTICIPANT_INFO_STATE_ACTIVE) return;
    // 同连接的更新需保留上一份快照，才能识别“曾解除静音，随后又被静音”。
    // 同名参与者重新入房时连接 SID 改变，新连接不能继承旧发布的阶段。
    bool same_connection = !strcmp(r->viewer_sid[slot],p->sid);
    char previous[64] = "";
    unsigned char previous_phase = CUBEE_TRACK_NONE;
    if (same_connection) {
        memcpy(previous,r->tracks[slot],sizeof(previous));
        previous_phase = r->track_phase[slot];
    }
    // 要求原视频仍然可订阅，权限更新覆盖首次准入。
    r->can_data[slot]=p->permission.can_publish_data && p->permission.can_subscribe;
    r->active[slot]=p->state==LIVEKIT_PB_PARTICIPANT_INFO_STATE_ACTIVE;
    // 只有当前会话的合法参与者可以解除空房回收，静音和换轨不算离场。
    r->viewer_seen=true;
    r->empty_deadline=0;
    strcpy(r->viewers[slot],id);
    // 每次 ParticipantInfo 携带该参与者当前的完整轨道集，旧 SID 不跨快照沿用。
    // 阶段随同一连接和同一发布保留，以便区分初始静音与解除静音后的停止信号。
    strcpy(r->viewer_sid[slot],p->sid);
    r->tracks[slot][0]=0;
#ifdef CUBEE_TEST_RECEIVER
    memset(r->observed_video[slot],0,sizeof(r->observed_video[slot]));
    unsigned count=0;
    for (unsigned i=0;i<p->tracks_count && count<2;i++) {
        const livekit_pb_track_info_t *video=p->tracks+i;
        if (video->type==LIVEKIT_PB_TRACK_TYPE_VIDEO && video->sid && strlen(video->sid)<64)
            strcpy(r->observed_video[slot][count++],video->sid);
    }
#endif
    r->track_phase[slot]=CUBEE_TRACK_NONE;
    // 预发布只保留一个候选。多个静音麦克风同时存在时不能按列表顺序选取。
    // 静音候选需要等整个快照遍历完毕，防止遗漏后面的活跃麦克风。
    char muted[64] = "";
    bool muted_multiple=false, ambiguous=false;
    // 对讲只允许单个 Opus 麦克风源，优先采用已解除静音的候选。
    // 客户端等 COMPLETED 后才解除静音，因此最初静音的预发布必须能被房间查到。
    for (unsigned i=0;i<p->tracks_count;++i) {
        const livekit_pb_track_info_t *t=p->tracks+i;
        if (t->type!=LIVEKIT_PB_TRACK_TYPE_AUDIO || !t->sid || !*t->sid || strlen(t->sid)>=64) continue;
        // 音轨发布可标记 RED；订阅端仍在 SDP 里只协商 Opus，由 SFU 选用对应编码。
        // MIME token 不区分大小写，未给 MIME 的预发布仍要通过下方麦克风来源校验。
        const char *mime=t->mime_type;
        if (mime && *mime && strcasecmp(mime,"audio/opus") && strcasecmp(mime,"audio/red")) continue;
        // 仅凭 MIME 无法区分远端麦克风与屏幕共享声音。
        // 额外核对未出现在 SDK 裁剪头中的 TrackInfo.source。
        // 必须在原始消息区被下一次读写覆盖之前完成补读。
        // 只将通过来源校验的 SID 复制进房间名册，不保留临时 protobuf 指针。
        if (!cubee_mic_source(r->buf,size,joining,t->sid)) continue;
        if (t->muted) {
            if (*muted) muted_multiple=true;
            else strcpy(muted,t->sid);
            continue;
        }
        // 多个未静音麦克风仍视为来源歧义，不任选其中一个。
        if (*r->tracks[slot]) {
            r->tracks[slot][0]=0;
            r->track_phase[slot]=CUBEE_TRACK_NONE;
            ambiguous=true;
            break;
        }
        strcpy(r->tracks[slot],t->sid);
        r->track_phase[slot]=CUBEE_TRACK_UNMUTED;
    }
    // 没有可用未静音轨道时保留唯一的静音预发布，供 audio.talk.set 核对 SID。
    // 同一 SID 曾解除静音又静音，记作停止态；从未解除过的静音不触发停止。
    // 多个静音候选同样不猜测，避免旧发布与新发布短暂并存时授权错误轨道。
    if (!ambiguous && !r->tracks[slot][0] && !muted_multiple && *muted) {
        strcpy(r->tracks[slot],muted);
        r->track_phase[slot] = same_connection && !strcmp(previous,muted) &&
            (previous_phase==CUBEE_TRACK_UNMUTED || previous_phase==CUBEE_TRACK_STOPPED)
            ? CUBEE_TRACK_STOPPED : CUBEE_TRACK_PREMUTED;
    }
}

// cubee_room_send 在投递回执前再次确认收件人还在当前已发布的观看会话。
int cubee_room_send(struct cubee_room *r, const char *viewer, const uint8_t *data, size_t size)
{
    // 房间关闭后名册中的历史身份不能再用于发送控制消息。
    // 空字符串也不能匹配尚未使用的槽位。
    if (!r || !r->ready || !viewer || !*viewer) return -EACCES;
    // 参与者更新与发送由同一线程排序。
    // 无需在网络回调内访问这张表。
    for (unsigned i = 0; i < 8; ++i)
        if (!strcmp(r->viewers[i], viewer))
            return cubee_send_control(r->pub, r->session, viewer, data, size);
    // 不存在的目标不能退回房间广播。
    return -EACCES;
}

// cubee_room_close 关闭控制入口后再回收轨道。失败时保留仍在使用的回调上下文。
int cubee_room_close(struct cubee_room **room)
{
    if (!room || !*room) return 0;
    struct cubee_room *r = *room;
    // 先撤销状态，避免关闭过程中仍然对外提供可用轨道。
    r->ready = false;
    // 终止信令使这一连接的授权不再复用。
    // 媒体资源由发布端继续清理。
    cubee_early_take(&r->early,NULL);
    cubee_signal_close(&r->signal);
    int rc = cubee_publisher_close(&r->pub);
    // 发布端内部回调可能仍在运行。
    // 不能在它们退出之前释放房间内存。
    int sub=cubee_publisher_close(&r->sub);
    if (!rc) rc=sub;
    // 房间已不可发送消息，关闭直连无需依赖其可靠通道。
    // 任意连接仍持有回调都要保留房间，交由调用方重试。
    int direct=cubee_direct_close(&r->direct);
    if (!rc) rc=direct;
    if (r->pub || r->sub || r->direct) return rc;
    free(r);
    *room = NULL;
    return rc;
}

// cubee_now 只用于本地期限。平台 Ping 的绝对时间单独取实时时钟。
static int64_t cubee_now(void)
{
    struct timespec t;
    // 时间源失败不能沿用旧时间。
    // 超时判断必须有当前时刻的实际依据。
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// cubee_ping 仅使用平台提供的心跳周期，不为无响应的连接无限续期。
// 超时预算从首个未应答的 Ping 起算，连续发送不能延长该期限。
static int cubee_ping(struct cubee_room *r)
{
    int64_t now = cubee_now();
    if (now < 0) return -EIO;
    // 以最早未确认的消息为超时基准。
    // 正常心跳周期独立推进。
    if (r->pending_since && now >= r->pending_since + r->timeout) return -ETIMEDOUT;
    if (!r->interval || now < r->next_ping) return 0;
    // Ping 的平台时间戳为 Unix 毫秒。
    // 系统校时不改变本地等待预算。
    struct timespec wall;
    if (clock_gettime(CLOCK_REALTIME, &wall)) return -EIO;
    livekit_pb_signal_request_t req = {0};
    req.which_message = LIVEKIT_PB_SIGNAL_REQUEST_PING_TAG;
    req.message.ping = (int64_t)wall.tv_sec * 1000 + wall.tv_nsec / 1000000;
    // 写入心跳会复用消息区。
    // 调用位置必须在开始读取下一条信令之前。
    pb_ostream_t out = pb_ostream_from_buffer(r->buf, sizeof(r->buf));
    if (!pb_encode(&out, LIVEKIT_PB_SIGNAL_REQUEST_FIELDS, &req)) return -EPROTO;
    // 已有未应答心跳时只推进下次发送时刻。
    // 不能让重发掩盖失效的连接。
    if (!r->pending_since) r->pending_since = now;
    r->next_ping = now + r->interval;
    return cubee_signal_send(r->signal, r->buf, out.bytes_written);
}

// 订阅连接与发布连接使用不同的 SDP 方向。只响应本房间的订阅信令。
// 应答内容只发回当前信令连接。
// 不会通过平台控制消息传递 SDP。
static int cubee_write_answer(char *sdp,uint8_t *buf,size_t cap,size_t *size)
{
    livekit_pb_signal_request_t req={.which_message=LIVEKIT_PB_SIGNAL_REQUEST_ANSWER_TAG};
    strcpy(req.message.answer.type,"answer");
    req.message.answer.sdp=sdp;
    pb_ostream_t out=pb_ostream_from_buffer(buf,cap);
    if (!pb_encode(&out,LIVEKIT_PB_SIGNAL_REQUEST_FIELDS,&req)) return -EMSGSIZE;
    *size=out.bytes_written;
    return 0;
}

// 固定版 C 绑定不含 SignalResponse.track_subscribed (23)。只接收单一
// TrackSubscribed.track_sid (1)，旧代次、音频或无效通知均不能请求视频刷新。
int cubee_video_subscribed(const uint8_t *buf,size_t size,const char *sid)
{
    if (!buf || !size || size>CUBEE_SIGNAL_LIMIT || !sid) return -EINVAL;
    pb_istream_t in=pb_istream_from_buffer(buf,size),sub;
    pb_wire_type_t wire;
    uint32_t tag;
    bool eof;
    if (!pb_decode_tag(&in,&wire,&tag,&eof)) return -EPROTO;
    if (tag!=23) return -ENOMSG;
    uint32_t length;
    char received[64];
    if (wire!=PB_WT_STRING || !pb_make_string_substream(&in,&sub) || in.bytes_left ||
        !pb_decode_tag(&sub,&wire,&tag,&eof) || tag!=1 || wire!=PB_WT_STRING ||
        !pb_decode_varint32(&sub,&length) || !length || length>=sizeof(received) ||
        length!=sub.bytes_left || !pb_read(&sub,(pb_byte_t *)received,length) ||
        !pb_close_string_substream(&in,&sub)) return -EPROTO;
    return length==strlen(sid) && !memcmp(received,sid,length);
}

// cubee_send_candidates 分别推进两条 ICE 连接。每轮每条连接最多发送四个候选，
// 队列暂空立即让出观看线程，既能继续发布音视频，又不丢较晚出现的中继候选。
static int cubee_send_candidates(struct cubee_room *r, bool subscriber)
{
    // 连接和信令目标必须来自同一个角色，不能把接收端的地址交给发布端。
    // 两个方向复用房间缓冲，每次编码后先完成同步写入才可覆盖。
    struct cubee_publisher *peer = subscriber ? r->sub : r->pub;
    bool *done = subscriber ? &r->sub_done : &r->local_done;
    for (unsigned i=0; !*done && i<4; ++i) {
        size_t size = 0;
        int rc = cubee_local_trickle(peer, subscriber, r->buf, sizeof(r->buf), &size);
        if (rc == -EAGAIN) break;
        // 只有 SDK 发出结束通知且已入队的地址全部移交后，才停止轮询。
        // 当前会话重订阅沿用同一 ICE 连接，不重新发送已消费的候选。
        if (rc == -ENODATA) {
            *done = true;
            break;
        }
        if (rc || (rc = cubee_signal_send(r->signal, r->buf, size))) return rc;
        if (!subscriber && r->publisher_progress>0) r->publisher_progress=cubee_now();
    }
    return 0;
}

// cubee_event 每次只处理一条完整消息。空闲和收包中途掉线有不同语义。
// 识别授权撤销、重复入房、重复发布和不支持的订阅协商，禁止静默续播。
// 不从 SDK 网络回调发起设备操作。
static int cubee_event(struct cubee_room *r, int wait)
{
    int rc = cubee_ping(r);
    if (rc) return rc;
    size_t size = 0;
    // 发布端已发出 Offer，订阅端则必须先成功写出 Answer 才能发送其候选。
    rc = cubee_send_candidates(r, false);
    if (!rc && r->sub_started) rc = cubee_send_candidates(r, true);
    if (rc) return rc;
    // 信令读函数只会在没有消费数据时报告空闲。
    // 分片中断则结束整个会话。
    rc = cubee_signal_read(r->signal, r->buf, &size, wait);
    if (rc == -ETIMEDOUT) return 0;
    if (rc) return rc;
    bool audio;
    char sid[64];
    // 发布响应中的两个字段被官方 C 绑定忽略。
    // 在普通解码前单独识别。
    rc=cubee_publication_for(r->buf,size,&audio,sid,cubee_peer_video_cid(r->pub),
                             cubee_peer_audio_cid(r->pub));
    if (!rc) {
        // 只允许当前已声明的轨道获得一个 SID。
        // 重复结果意味着本地与远端的状态不同步。
        char *track = audio ? r->audio_sid : r->video_sid;
        if (*track || (audio && !r->audio)) return -EPROTO;
        memcpy(track, sid, strlen(sid) + 1);
        return 0;
    }
    if (rc != -ENOMSG) return rc;
    // 观看者收到发布通知、完成订阅时，先前的 IDR 可能早已发完。
    // 由当前房间的工作者合并刷新请求，不在信令线程直接操作编码器。
    rc=cubee_video_subscribed(r->buf,size,r->video_sid);
    if (rc>=0) {
        if (rc) r->subscription_idr=true;
        return 0;
    }
    if (rc!=-ENOMSG) return rc;
    // 只有非发布响应进入通用解析。
    // 前一步遇到的畸形响应不能在此退化为空消息。
    pb_istream_t in = pb_istream_from_buffer(r->buf, size);
    livekit_pb_signal_response_t res = {0};
    if (!pb_decode(&in, LIVEKIT_PB_SIGNAL_RESPONSE_FIELDS, &res)) return -EPROTO;
    rc = 0;
    // 分支内指针均借用自本次解码。
    // 网络回调不会持有 res。
    switch (res.which_message) {
    case LIVEKIT_PB_SIGNAL_RESPONSE_ANSWER_TAG:
        // 交给发布端检查 offer/answer 阶段并设置远端描述。
        rc = cubee_answer(r->pub, &res.message.answer);
        if (!rc) r->publisher_progress=cubee_now();
        break;
    case LIVEKIT_PB_SIGNAL_RESPONSE_TRICKLE_TAG:
        // 增量候选还需由发布端核对目标连接。
        // 未授权下行不会复用发布连接。
        // 发布和订阅拥有各自的 ICE 状态。
        // 不能把另一连接收到的候选注入本地发布连接。
        if (res.message.trickle.target==LIVEKIT_PB_SIGNAL_TARGET_SUBSCRIBER) {
            char *candidate=res.message.trickle.candidate_init;
            if (candidate && *candidate)
                rc=r->sub ? cubee_peer_candidate(r->sub,candidate) : -EACCES;
        } else {
            rc=cubee_trickle(r->pub,&res.message.trickle);
            // 空的结束标记没有新增路径。迟到的实际发布候选才需要留出连通检查时间。
            const char *candidate=res.message.trickle.candidate_init;
            if (!rc && candidate && *candidate && r->publisher_progress>0)
                r->publisher_progress=cubee_now();
        }
        break;
    case LIVEKIT_PB_SIGNAL_RESPONSE_UPDATE_TAG:
        // 一次参与者更新可以包含多个离房或入房事件。
        // 按服务器提供的顺序应用。
        for (unsigned i = 0; i < res.message.update.participants_count; ++i)
            cubee_participant(r, &res.message.update.participants[i],size,false);
        break;
    case LIVEKIT_PB_SIGNAL_RESPONSE_PONG_TAG:
    case LIVEKIT_PB_SIGNAL_RESPONSE_PONG_RESP_TAG:
        // 兼容新旧两种确认消息。
        // 下一次发送心跳时重新记录待确认的起点。
        r->pending_since = 0;
        break;
    case LIVEKIT_PB_SIGNAL_RESPONSE_LEAVE_TAG:
        // 平台要求离房后不使用旧 Token 自动重连。
        rc = -ECONNRESET;
        break;
    case LIVEKIT_PB_SIGNAL_RESPONSE_OFFER_TAG:
        // 未经请求的订阅协商不能启动接收。
        // 只接受与当前端点角色对应的 Offer。
        if (!r->sub || strcmp(res.message.offer.type,"offer")) rc=-EACCES;
        else {
            rc=cubee_peer_subscribe(r->sub,res.message.offer.sdp,cubee_write_answer,
                                    r->buf,sizeof(r->buf),&size);
            if (!rc) rc=cubee_signal_send(r->signal,r->buf,size);
            // 本轮释放 Offer 后再由下轮事件循环取候选，避免重入共用的信令缓冲。
            // 若发送失败，会话统一收口，队列里的候选由所属连接释放。
            if (!rc) r->sub_started=true;
        }
        break;
    case LIVEKIT_PB_SIGNAL_RESPONSE_JOIN_TAG:
        // 不在原有的轨道身份上重放入房操作。
        // 订阅方向需要独立协商和发话授权。
        rc = -ENOTSUP;
        break;
    default:
        // 未使用的房间元数据不会改变发布权限。
        break;
    }
    // 不能只在处理成功时释放消息。
    // 候选应用或断连错误同样经过这里。
    pb_release(LIVEKIT_PB_SIGNAL_RESPONSE_FIELDS, &res);
    return rc;
}

// 每次直播只预备既有的一个语音接收端。借用的入房响应在工作线程退出后才释放。
// 线程没有房间或采集句柄，不能提前发送订阅或接收媒体。
struct cubee_sub_prepare {
    const struct cubee_ice_config *ice;
    struct cubee_publisher *peer;
    int rc;
    int64_t finished;
};

// 与发布端共享只读 ICE 参数，两个 SDK 实例独立创建自己的传输。
static void *cubee_prepare_sub(void *arg)
{
    struct cubee_sub_prepare *sub=arg;
    sub->rc=cubee_peer_open(&sub->peer,0,0,0,true,sub->ice,NULL);
    sub->finished=cubee_now();
    return NULL;
}

// cubee_join 复核服务端实际加入的房间、身份与发布许可，再启动 ICE。
// 音视频发布权和数据授权分开处理，不能根据成功入房推断任意操作均被允许。
static int cubee_join(struct cubee_room *r, const struct cubee_admission *a,
                      const struct cubee_frame *first, const char *profile)
{
    size_t size;
    // WebSocket 升级成功不代表平台已接纳身份。
    // 必须等待首个正式的 JoinResponse。
    int rc = cubee_signal_read(r->signal, r->buf, &size, 10000);
    if (rc) return rc;
    livekit_pb_signal_response_t res = {0};
    pb_istream_t in = pb_istream_from_buffer(r->buf, size);
    if (!pb_decode(&in, LIVEKIT_PB_SIGNAL_RESPONSE_FIELDS, &res)) return -EPROTO;
    livekit_pb_join_response_t *join = &res.message.join;
    rc = -EACCES;
    // 对端回报的实际身份必须与本次授权完全一致。
    // 房间名同样不能依赖请求中的预期值。
    if (res.which_message != LIVEKIT_PB_SIGNAL_RESPONSE_JOIN_TAG ||
        !join->has_room || !join->room.name || strcmp(join->room.name, a->room) ||
        !join->participant.identity || strcmp(join->participant.identity, a->identity) ||
        (first && !join->participant.permission.can_publish) || !join->participant.permission.can_publish_data)
        goto done;
    // 该入口只管理发布连接；不能伪造订阅端 Answer。
    rc = -ENOTSUP;
    // 即使没有 ICE 列表也应遵守强制中继设置。
    if (join->subscriber_primary) goto done;
    // 只使用本次 startLive 已验证的数字 STUN，不从 SDP 或历史会话借地址。
    struct cubee_ice_config ice;
    rc=cubee_room_ice(&ice,join,first && *a->direct_viewer ? a->direct_stun : NULL);
    if (rc) goto done;
    r->relay=ice.relay;
    rc = -EPROTO;
    // 服务端以秒提供期限。
    // 限制上限后转换到毫秒不会溢出。
    if (join->ping_interval < 0 || join->ping_interval > 3600 || join->ping_timeout < 0 ||
        join->ping_timeout > 3600 || (join->ping_interval && !join->ping_timeout)) goto done;
    // 周期为零表示当前会话没有要求主动心跳。
    // 开启心跳时必须同时提供超时值。
    r->interval = join->ping_interval * 1000;
    r->timeout = join->ping_timeout * 1000;
    r->next_ping = cubee_now() + r->interval;
    // 当前参与者快照与后续事件共用同一套身份过滤。
    for (unsigned i = 0; i < join->other_participants_count; ++i)
        cubee_participant(r, &join->other_participants[i],size,true);
    // 显式关闭自动订阅，只有语音控制完成身份验证后才向 SFU 订阅。
    // 订阅需要额外连接资源。
    // 纯回放与文件导出无需远端麦克风，不为其创建订阅连接。
    r->allow_sub=first && r->audio && join->participant.permission.can_subscribe;
#ifdef CUBEE_TEST_RECEIVER
    // 另一个测试端从纯数据房间入场，仍需作为观看者订阅对端视频。
    // 此处始终服从服务端显式授权。
    r->allow_sub=join->participant.permission.can_subscribe;
#endif
    // 创建传输时 SDK 会同步解析 STUN 域名。授权和名册确认后重叠两个方向的等待，
    // 避免在发出首轮 Offer 前串行等待两次。线程资源不足则沿用原串行路径。
    struct cubee_sub_prepare sub={.ice=&ice};
    pthread_t worker;
    int64_t begin=cubee_now();
    bool parallel=first && r->allow_sub && !pthread_create(&worker,NULL,cubee_prepare_sub,&sub);
    rc=cubee_peer_open(&r->pub,first ? first->kind : 0,first ? first->width : 0,
                              first ? first->height : 0,r->audio,&ice,profile);
    int64_t pub=cubee_now();
    // 即使发布端失败也收回任务和部分创建的连接，统一交给房间关闭路径处理。
    if (parallel) pthread_join(worker,NULL);
    else if (!rc && r->allow_sub) cubee_prepare_sub(&sub);
    r->sub=sub.peer;
    if (!rc) rc=sub.rc;
    if (first) fprintf(stderr,"live peers parallel=%d pub_ms=%lld sub_ms=%lld own_stun=%d\n",
                       parallel,(long long)(pub-begin),
                       sub.finished ? (long long)(sub.finished-(parallel ? begin : pub)) : 0LL,
                       ice.count==1 && ice.servers[0].url==a->direct_stun);
done:
    pb_release(LIVEKIT_PB_SIGNAL_RESPONSE_FIELDS, &res);
    return rc;
}

// 预连接只归一个观看槽所有。网络线程不读写采集状态，也不接触音视频帧。
struct cubee_dial {
    const struct cubee_admission *auth;
    struct cubee_signal *signal;
    pthread_t worker;
    int rc;
    int64_t start, connected;
    struct cubee_early *early;
    // 独立直连已在采集工作者运行，SFU 不再接管它的资源或读取首帧负载。
    struct cubee_race *race;
    cubee_preview_fn preview;
    void *source;
};

// 跨线程只交换一次完整 SFU 句柄。直连独占单独的缓冲、连接、授权截止和健康进度。
struct cubee_race {
    struct cubee_dial *dial;
    struct cubee_direct *direct;
    struct cubee_early *early;
    struct cubee_room *joined, *retired;
    struct cubee_frame first;
    struct cubee_video_info info;
    pthread_t worker;
    atomic_bool done, relay, cancel;
    bool pending, audio, need_key;
    time_t until;
    int64_t deadline;
    int status, phase;
    uint8_t buf[CUBEE_SIGNAL_LIMIT];
};

// WSS 升级完成后暂停，直到观看线程核对首帧并独占接管连接。
static void *cubee_dial_worker(void *arg)
{
    struct cubee_dial *d=arg;
    const struct cubee_admission *a=d->auth;
    d->rc=cubee_signal_open(&d->signal,a->url,a->token,a->expires,a->ca);
    d->connected=cubee_now();
    return NULL;
}

// 每个已受理的直播至多一个握手线程，沿用单次连接的超时和证书校验。
struct cubee_dial *cubee_room_dial(const struct cubee_admission *a)
{
    if (!a) return NULL;
    struct cubee_dial *d=calloc(1,sizeof(*d));
    if (!d) return NULL;
    d->auth=a;
    d->start=cubee_now();
    if (pthread_create(&d->worker,NULL,cubee_dial_worker,d)) {
        free(d);
        return NULL;
    }
    if (*a->direct_viewer) d->early=cubee_early_start(a->url,a->token,a->expires,a->ca);
    return d;
}

// 只在主工作者内登记，预览复用同一次授权和一个采集消费者。
void cubee_dial_preview(struct cubee_dial *d,void *source,cubee_preview_fn preview)
{
    if (!d) return;
    d->source=source;
    d->preview=preview;
}

// 早期预览不提交原发布端、音频和控制消息。
void cubee_room_preview_frame(struct cubee_room *r,const struct cubee_frame *f)
{
    cubee_direct_video(r->direct,f);
}

// 统一校验入房中和入房后的唯一观看身份，不允许在已见到对端后退回匿名等待。
static int cubee_direct_service(struct cubee_room *r,struct cubee_dial *dial,int64_t now)
{
    struct cubee_signal *incoming=NULL;
    cubee_early_take(&r->early,&incoming);
    cubee_direct_poll(r->direct,&incoming,r->buf,now);
    unsigned count=0, slot=0;
    for (unsigned i=0;i<8;i++) {
        if (!*r->viewers[i] || !strcmp(r->device,r->viewers[i])) continue;
        count++;
        slot=i;
    }
    if (count>1 || (count && !r->can_data[slot])) {
        cubee_direct_stop(r->direct);
        return 0;
    }
    const char *viewer=count ? r->viewers[slot] : NULL;
    if (!dial) {
        cubee_direct_tick(r->direct,viewer,r->viewer_sid[slot],now);
        return 0;
    }
    // 预览不等待原轨 ICE。授权到期立即退出，不允许延长原房间期限。
    time_t wall=time(NULL);
    if (wall<0 || (r->active_until && wall>=r->active_until)) return -EACCES;
    if (cubee_direct_preview(r->direct,viewer,r->viewer_sid[slot],now) && dial->preview) {
        r->previewed=true;
        return dial->preview(dial->source,r,cubee_direct_idr(r->direct));
    }
    return 0;
}

// 按官方顺序先声明轨道，再发布 SDP。接管后由房间统一清理连接。
// 首帧用于确定协商格式，不在轨道就绪之前将媒体交给网络线程。
static int cubee_room_admit(struct cubee_room **out,const struct cubee_admission *a,
                            const struct cubee_frame *first,bool audio,struct cubee_dial *dial)
{
    struct cubee_video_info info={0};
    // 保留现有控制合同的字段上限。
    // 在内存分配和网络连接之前先检查本地约束。
    if (!out || *out || !a || !a->room || !*a->room || strlen(a->room) > 512 ||
        !a->identity || !*a->identity || strlen(a->identity) > 256 ||
        !a->session || !*a->session || strlen(a->session) > 512 ||
        (!first && audio) || (first && (first->flags != CUBEE_FRAME_FLAG_KEYFRAME || !first->width ||
        !first->height || !first->duration_us || !first->timestamp_us ||
        (!(dial && dial->race) && cubee_inspect_video(first, &info))))) return -EINVAL;
    if (dial && dial->race) info=dial->race->info;
    // 结构体以零初始化。
    // 空轨道名和空参与者槽不代表任何有效许可。
    struct cubee_room *r = calloc(1, sizeof(*r));
    if (!r) return -ENOMEM;
    r->audio = audio;
    strcpy(r->device,a->identity);
    r->active_until = a->active_until;
    memcpy(r->session, a->session, strlen(a->session)+1);
    // URL、令牌以及过期时间由传输层在握手之前复核。
    // 授权头不保存到房间状态。
    int rc=0;
    if (dial) {
        r->signal=dial->signal;
        dial->signal=NULL;
    } else {
        rc=cubee_signal_open(&r->signal,a->url,a->token,a->expires,a->ca);
    }
    if (rc) goto fail;
    rc = cubee_join(r, a, first, info.profile);
    if (dial && dial->race && r->relay) atomic_store(&dial->race->relay,true);
    if (rc) goto fail;
    size_t n;
    // 已确认发布权限和强制中继策略。独立信令无需等待 SFU ICE、轨道或数据通道。
    if (first && !r->relay && *a->direct_viewer && !(dial && dial->race)) {
        r->direct=cubee_direct_new(r,a,first,info.profile);
        if (dial && r->direct) {
            r->early=dial->early;
            dial->early=NULL;
            rc=cubee_direct_service(r,dial,cubee_now());
            if (rc) goto fail;
        }
    }
    // 视频始终是首条轨道。
    // 未获授权的麦克风连发布声明也不能发送。
    for (unsigned i = 0; first && i < (audio ? 2u : 1u); ++i) {
        rc = cubee_track_request(r->pub, i == 1, r->buf, sizeof(r->buf), &n);
        if (rc || (rc = cubee_signal_send(r->signal, r->buf, n))) goto fail;
    }
    // 只有所有声明发送完成后才生成 SDP。
    // 过早发出会导致服务端无法关联 cid。
    rc = cubee_offer(r->pub, true, r->buf, sizeof(r->buf), &n);
    if (rc || (rc = cubee_signal_send(r->signal, r->buf, n))) goto fail;
    // 轨道确认与传输层连接相互独立，任何一项超时都不能报告开始成功。
    int64_t start = cubee_now();
    // 远端 Answer 和发布回执的到达顺序没有保证。
    // 每次处理消息后重新核对共同条件。
    // DTLS 已连接不表示 SCTP 通道已经可写。
    // 回放入房后要立即发送状态，必须在这里等待真正的通道开启。
    uint32_t next;
    bool checked=false;
    // 只对直播把可靠通道与新 IDR 并行。回放、导出仍然同步等待。
    while ((!dial && cubee_peer_sequence(r->pub,&next)==-EAGAIN) ||
           (first && !r->video_sid[0]) || (audio && !r->audio_sid[0]) ||
           !cubee_publisher_ready(r->pub)) {
        int64_t now = cubee_now();
        if (dial && dial->race && atomic_load(&dial->race->cancel)) { rc=-ECANCELED; goto fail; }
        if (start < 0 || now < 0 || now - start >= 10000) {
            if (dial) fprintf(stderr,"live handshake timeout transport=%d video=%d audio=%d gathered=%d checked=%d relay=%d\n",
                              cubee_publisher_ready(r->pub),!!r->video_sid[0],!!r->audio_sid[0],
                              r->local_done,checked,r->relay);
            rc = -ETIMEDOUT;
            goto fail;
        }
        // Answer 或晚到的中继候选交付后，给连通检查和提名留出一秒。
        // 同步重启会拆掉原套接字，实测可耗时两秒以上。剩余不足三秒保留原协商。
        // 不重复申请轨道、不延长截止。已选路、强制中继、回放和直连不走此分支。
        if (dial && !checked && !r->relay && r->local_done && r->video_sid[0] &&
            (!audio || r->audio_sid[0]) && now-start>=2200 && now-start<7000 &&
            r->publisher_progress>0 && now-r->publisher_progress>=1000) {
            checked=true;
            rc=cubee_peer_restart_pending(r->pub);
            if (rc<0) goto fail;
            if (rc>0) {
                // 同步回收结束时授权或原握手预算可能已到期，不再发出下一轮信令。
                time_t wall=time(NULL);
                int64_t resumed=cubee_now();
                if (wall<0 || (r->active_until && wall>=r->active_until)) { rc=-EACCES; goto fail; }
                if (resumed<start || resumed-start>=10000) { rc=-ETIMEDOUT; goto fail; }
                r->local_done=false;
                rc=cubee_offer(r->pub,true,r->buf,sizeof(r->buf),&n);
                if (rc || (rc=cubee_signal_send(r->signal,r->buf,n))) goto fail;
                fprintf(stderr,"live handshake ice_restart_ms=%lld\n",(long long)(cubee_now()-start));
            }
        }
        // 小段等待使握手回调在没有新消息时也能推动就绪判断。
        // 仅在握手阶段缩短等待，尽快转发 SDK 异步交付的首批候选。
        rc = cubee_event(r, 25);
        if (!rc && dial && r->direct) rc=cubee_direct_service(r,dial,cubee_now());
        if (rc) goto fail;
    }
    if (dial) {
        r->tcp_relay=cubee_peer_tcp_relay(r->pub);
        // 若首次激活恰好撞到媒体层限频，在下一窗口只补一次恢复点。
        r->first_retry=cubee_now()+300;
        if (cubee_peer_sequence(r->pub,&next)==-EAGAIN) r->control_deadline=start+10000;
        fprintf(stderr,"live handshake media_ready_ms=%lld pending_control=%d\n",
                (long long)(cubee_now()-start),r->control_deadline!=0);
    }
    // 所有条件满足后一次性交付房间。
    // 调用者不会看到未完成的协商状态。
    r->ready = true;
    *out = r;
    return 0;
fail:
    // 若 SDK 暂时不能释放回调上下文，保留对象供调用方继续清理。
    if (cubee_room_close(&r) && r) *out = r;
    return rc;
}

// 取流与 WSS 并行，两个耗时都从本次申请开始计算，不能相加。
// 预连接失败不重新使用凭据。取流失败、授权过期及校验拒绝均关闭原连接。
int cubee_room_finish(struct cubee_room **out,const struct cubee_admission *a,
                      const struct cubee_frame *first,bool audio,struct cubee_dial *d,int rc)
{
    if (d) {
        int64_t source=cubee_now()-d->start;
        // 线程是此处创建的唯一可 join 线程，没有分离或第二个回收者。
        pthread_join(d->worker,NULL);
        if (!rc) rc=d->rc;
        if (!rc && d->auth!=a) rc=-EINVAL;
        fprintf(stderr,"live startup source_ms=%lld wss_ms=%lld rc=%d\n",
                (long long)source,(long long)(d->connected-d->start),rc);
    }
    if (!rc && (!first || !a)) rc=-EINVAL;
    if (!rc) {
        time_t now=time(NULL);
        if (now<0 || now>=a->expires || (a->active_until && now>=a->active_until)) rc=-EACCES;
    }
    if (!rc) rc=cubee_room_admit(out,a,first,audio,d);
    if (d) {
        cubee_early_take(&d->early,NULL);
        cubee_signal_close(&d->signal);
        free(d);
    }
    return rc;
}

// SFU 的 DNS、ICE 重启、握手失败以及回收不阻塞直连供帧。
static void *cubee_race_join(void *arg)
{
    struct cubee_race *x=arg;
    struct cubee_dial *dial=x->dial;
    x->status=cubee_room_finish(&x->joined,dial->auth,&x->first,x->audio,dial,0);
    atomic_store(&x->done,true);
    return NULL;
}

// 首帧在采集工作者内完成格式校验，跨线程只借用帧头和已冻结的授权，绝不复用采集槽。
struct cubee_race *cubee_race_start(struct cubee_dial *dial,const struct cubee_frame *first,bool audio)
{
    if (!dial || !dial->early || !first || !dial->auth->active_until ||
        !*dial->auth->direct_viewer || first->flags!=CUBEE_FRAME_FLAG_KEYFRAME) return NULL;
    struct cubee_race *x=calloc(1,sizeof(*x));
    if (!x) return NULL;
    if (cubee_inspect_video(first,&x->info) ||
        !(x->direct=cubee_direct_new(NULL,dial->auth,first,x->info.profile))) {
        free(x);
        return NULL;
    }
    x->first=*first;
    x->first.payload=NULL;
    x->first.payload_size=0;
    x->dial=dial;
    x->audio=audio;
    x->until=dial->auth->active_until;
    x->deadline=dial->start+8000;
    x->early=dial->early;
    dial->early=NULL;
    dial->race=x;
    x->pending=true;
    x->need_key=true;
    atomic_init(&x->done,false);
    atomic_init(&x->relay,false);
    atomic_init(&x->cancel,false);
    if (pthread_create(&x->worker,NULL,cubee_race_join,x)) {
        dial->race=NULL;
        dial->early=x->early;
        cubee_direct_close(&x->direct);
        free(x);
        return NULL;
    }
    return x;
}

bool cubee_race_pending(struct cubee_race *x)
{
    return x && x->pending;
}

// 已失败的原轨只留待结束时回收。不得因同步销毁阻塞另一条路径的健康回执。
int cubee_race_lost(struct cubee_race *x,struct cubee_room **room,int error)
{
    if (!x || !error) return error;
    x->retired=*room;
    *room=NULL;
    x->status=error;
    return x->phase<0 ? error : 0;
}

// 只在当前工作者内接管 SFU。未取得双方独立配对或已撤权时，不能继续直连。
int cubee_race_step(struct cubee_race *x,struct cubee_room **room)
{
    time_t wall=time(NULL);
    int64_t now=cubee_now();
    if (wall<0 || wall>=x->until || now<0) return -EACCES;
    if (x->pending && atomic_load(&x->done)) {
        pthread_join(x->worker,NULL);
        x->pending=false;
        if (!x->status) {
            *room=x->joined;
            x->joined=NULL;
        }
    }
    if (x->phase>=0) {
        struct cubee_signal *incoming=NULL;
        cubee_early_take(&x->early,&incoming);
        int prior=x->phase;
        if (atomic_load(&x->relay) || (!prior && now>=x->deadline)) {
            cubee_signal_close(&incoming);
            cubee_direct_stop(x->direct);
            x->phase=-ENOTCONN;
        } else {
            x->phase=cubee_direct_lease(x->direct,&incoming,x->buf,now);
            if (*room && !x->phase) {
                (*room)->direct=cubee_direct_adopt(&x->direct,*room);
                if ((*room)->direct) x->phase=-ENOTCONN;
            }
            if (prior==2 && x->phase<0) x->need_key=true;
        }
    }
    if (!*room && !x->pending && x->phase<0) return x->status ? x->status : -ENOTCONN;
    if (!*room) {
        const struct timespec tick={.tv_nsec=3000000};
        nanosleep(&tick,NULL);
    }
    return 0;
}

// 原轨首次接管或回切只从新 IDR 开始。只有实际写入任一路才向平台报告出流。
bool cubee_race_idr(struct cubee_race *x)
{
    return x && cubee_direct_idr(x->direct);
}

int cubee_race_frame(struct cubee_race *x,struct cubee_room *room,const struct cubee_frame *f,bool *sent)
{
    *sent=cubee_direct_deliver(x->direct,f);
    if (!room || x->phase==2) return 0;
    if (x->need_key && !(f->flags&CUBEE_FRAME_FLAG_KEYFRAME)) return 0;
    int rc=cubee_room_frame(room,f);
    if (!rc) { x->need_key=false; *sent=true; }
    return rc;
}

// 取消优先于回收；等待握手线程归还授权后，才允许上层清零观看凭据。
int cubee_race_close(struct cubee_race **handle)
{
    struct cubee_race *x=*handle;
    if (!x) return 0;
    atomic_store(&x->cancel,true);
    cubee_early_take(&x->early,NULL);
    int rc=cubee_direct_close(&x->direct);
    if (x->pending) {
        pthread_join(x->worker,NULL);
        x->pending=false;
    }
    int joined=cubee_room_close(&x->joined);
    int retired=cubee_room_close(&x->retired);
    if (!x->direct && !x->joined && !x->retired) { free(x); *handle=NULL; }
    return rc ? rc : (joined ? joined : retired);
}

// 回放和导出在原工作者内同步建连，不新增握手线程。
int cubee_room_open(struct cubee_room **out,const struct cubee_admission *a,
                    const struct cubee_frame *first,bool audio)
{
    return cubee_room_admit(out,a,first,audio,NULL);
}

// cubee_room_service 发现离房或连接丢失立即封闭媒体入口，禁止沿用旧权限重连。
int cubee_room_service(struct cubee_room *r, int timeout_ms)
{
    if (!r || !r->ready || timeout_ms < 1 || timeout_ms > 1000) return -EINVAL;
    // 时间到期后不能让后续心跳延长授权。
    if (r->active_until) {
        time_t now = time(NULL);
        if (now < 0 || now >= r->active_until) {
            r->ready = false;
            return -EACCES;
        }
    }
    // 超时参数受限，避免单次信令处理长期占用媒体工作者。
    int rc = cubee_event(r, timeout_ms);
    if (!rc && !cubee_publisher_ready(r->pub)) rc = -ENOTCONN;
    // 不重置十秒预算。发布端控制尚不能写时，入站命令保留在 SDK 有界队列内。
    if (!rc && r->control_deadline) {
        uint32_t next;
        int64_t now=cubee_now();
        if (now<0 || now>=r->control_deadline) rc=-ETIMEDOUT;
        else if ((rc=cubee_peer_sequence(r->pub,&next))==-EAGAIN) rc=0;
        else if (!rc) {
            fprintf(stderr,"live handshake control_ready_ms=%lld\n",
                    (long long)(now-(r->control_deadline-10000)));
            r->control_deadline=0;
        }
    }
    // 断线后原始 SID 只留待销毁。
    // 对外读取轨道或者继续投递均会失败。
    if (rc) r->ready = false;
    return rc;
}

// 并行建会先给观看端留出协商时间。看过直播后，最后一人离开只等短暂重入。
// 只检查已校验会话后缀和 SID 的名册，媒体包、心跳和旧连接迟到的退出都不续期。
static int cubee_check_viewers(struct cubee_room *r,int64_t now)
{
    if (now<0) return -EIO;
    for (unsigned i=0;i<8;i++) if (*r->viewers[i]) return 0;
    // 初次等待覆盖十秒协商预算和入房信令延迟。空房时不额外发网络请求。
    if (!r->empty_deadline) r->empty_deadline=now+(r->viewer_seen ? 3000 : 15000);
    return now>=r->empty_deadline ? -ENOTCONN : 0;
}

// 先处理信令，让同一会话的重入事件有机会取消计时。退出沿用观看线程的统一清理。
int cubee_room_service_live(struct cubee_room *r,int timeout_ms)
{
    int rc=cubee_room_service(r,timeout_ms);
    if (rc) return rc;
    int64_t now=cubee_now();
    rc=cubee_check_viewers(r,now);
    if (!rc && r->direct) rc=cubee_direct_service(r,NULL,now);
    if (rc) {
        r->ready=false;
        if (rc==-ENOTCONN) fprintf(stderr,"live viewer absent, releasing room seen=%d\n",r->viewer_seen);
    }
    return rc;
}

// cubee_room_frame 不改变采集时钟，丢帧后的恢复由发布端统一处理。
int cubee_room_frame(struct cubee_room *r, const struct cubee_frame *frame)
{
    if (!r || !r->ready) return -ENOTCONN;
    // 已预览的副路不能向尚无参考帧的原发布端发送 P 帧。
    if (frame && (frame->kind==CUBEE_FRAME_H264 || frame->kind==CUBEE_FRAME_H265)) {
        if (frame->flags&CUBEE_FRAME_FLAG_KEYFRAME) {
            r->previewed=false;
            r->first_retry=0;
        } else if (r->previewed) {
            cubee_direct_video(r->direct,frame);
            return 0;
        }
    }
    // 音频继续由原入口校验，直连没有播放或对讲权限。
    if (r->direct && frame && (frame->kind==CUBEE_FRAME_H264 || frame->kind==CUBEE_FRAME_H265))
        return cubee_direct_frame(r->direct,r->pub,frame);
    return cubee_publish_frame(r->pub,frame);
}

// cubee_room_video_sid 只返回已确认、仍处于活动状态的轨道。
const char *cubee_room_video_sid(const struct cubee_room *r)
{
    return r && r->ready ? r->video_sid : NULL;
}

// 两种直连只要已经接管画面，就不再受备用 SFU 上行限制。
// 失联恢复时与恢复 IDR 一起切回 TCP 预算，无需再建轨道。
bool cubee_room_tcp_video(const struct cubee_room *r,const struct cubee_race *x)
{
    return r && r->ready && r->tcp_relay && !(x && x->phase==2) &&
           !cubee_direct_committed(r->direct);
}

// cubee_room_idr 获取被网络线程合并的恢复请求，由采集工作者处理。
bool cubee_room_idr(struct cubee_room *r)
{
    if (!r || !r->ready) return false;
    // 两边的请求都要消费，短路跳过一方会导致下一轮重复申请 IDR。
    bool requested=cubee_take_idr(r->pub);
    if (r->subscription_idr) {
        r->subscription_idr=false;
        requested=true;
        // 副路编码器在 250 ms 内合并请求。若仍未产出 IDR，下一窗口仅补一次。
        r->first_retry=cubee_now()+300;
    }
    if (r->first_retry && cubee_now()>=r->first_retry) {
        requested=true;
        r->first_retry=0;
    }
    return cubee_direct_idr(r->direct) || requested;
}

// 为控制协议查询实际参与者，不能仅凭 JSON 的 viewer 字段判断发件人。
bool cubee_room_present(struct cubee_room *r,const char *viewer)
{
    if (!r || !r->ready || !viewer || !*viewer) return false;
    for (unsigned i=0;i<8;i++) if (!strcmp(viewer,r->viewers[i])) return true;
    return false;
}

// ACTIVE 只用于决定向浏览器投递回放初态的时机。
bool cubee_room_active(struct cubee_room *r,const char *viewer)
{
    if (!r || !r->ready || !viewer || !*viewer) return false;
    for (unsigned i=0;i<8;i++) if (!strcmp(viewer,r->viewers[i])) return r->active[i];
    return false;
}

// 导出端与控制端使用同一个可靠通道序号源。
int cubee_room_sequence(struct cubee_room *r,uint32_t *next)
{
    return r && r->ready ? cubee_peer_sequence(r->pub,next) : -ENOTCONN;
}

// 原始 DataPacket 只允许定向发送。导出流的 stream_id 由业务层绑定具体文件。
// 对应发送序号在可靠通道提交成功后递增。
int cubee_room_packet(struct cubee_room *r,const uint8_t *data,size_t size)
{
    if (!r || !r->ready || !data || !size || size>16384) return -EINVAL;
    // 设备生成头只描述部分 DataStream 字段，不能用它解码整个导出消息。
    // 直接遍历外层字段，保留业务已编码的完整媒体属性与长流标识。
    pb_istream_t in=pb_istream_from_buffer(data,size);
    bool target=false,serial=false;
    uint32_t expected;
    int rc=cubee_peer_sequence(r->pub,&expected);
    if (rc) return rc;
    while (in.bytes_left) {
        uint32_t tag;
        pb_wire_type_t wire;
        bool eof;
        if (!pb_decode_tag(&in,&wire,&tag,&eof)) return -EPROTO;
        if (tag==LIVEKIT_PB_DATA_PACKET_DESTINATION_IDENTITIES_TAG) {
            char viewer[257];
            pb_istream_t sub;
            if (target || wire!=PB_WT_STRING || !pb_make_string_substream(&in,&sub) ||
                !sub.bytes_left || sub.bytes_left>=sizeof(viewer)) return -EPROTO;
            size_t n=sub.bytes_left;
            viewer[n]=0;
            if (!pb_read(&sub,(pb_byte_t *)viewer,n) || !pb_close_string_substream(&in,&sub) ||
                strlen(viewer)!=n || !cubee_room_present(r,viewer)) return -EACCES;
            target=true;
        } else if (tag==LIVEKIT_PB_DATA_PACKET_SEQUENCE_TAG) {
            uint32_t seq;
            if (serial || wire!=PB_WT_VARINT || !pb_decode_varint32(&in,&seq) ||
                seq!=expected) return -EPROTO;
            serial=true;
        } else if (!pb_skip_field(&in,wire)) return -EPROTO;
    }
    // 原始包必须包含且仅包含一个当前房间的接收者。
    // 序号也必须与共享可靠通道的下一条消息一致。
    if (!target || !serial) return -EACCES;
    return cubee_peer_data(r->pub,(uint8_t *)data,size);
}

// 控制主题在调用者中按业务固定，不能让观看者指定回执目的地。
// 只接受有明确主题的用户消息。
// 播放和导出各自限制业务正文大小。
// 通用层还有固定的序列化上限。
int cubee_room_data(struct cubee_room *r,const char *viewer,const char *topic,
                    const uint8_t *data,size_t size)
{
    if (!cubee_room_present(r,viewer)) return -EACCES;
    if (!topic || !*topic || strlen(topic)>128 || !data || !size || size>16384) return -EINVAL;
    // 复用工作者自己的信令缓冲区。收发在同一线程上串行完成。
    return cubee_send_user(r->pub,viewer,topic,data,size,r->buf,sizeof(r->buf));
}

// 身份来自平台签发的回放权限。回调只在同步编码期间借用该字符串。
static bool cubee_permission_identity(pb_ostream_t *out,const pb_field_t *field,void *const *arg)
{
    const char *viewer=*arg;
    return pb_encode_tag_for_field(out,field) && pb_encode_string(out,(const pb_byte_t *)viewer,strlen(viewer));
}

// 每次回放授权仅允许一个明确指定的参与者订阅该设备所有轨道。
// 不能将本条授权复用到后续房间。
static bool cubee_permission_track(pb_ostream_t *out,const pb_field_t *field,void *const *arg)
{
    livekit_pb_track_permission_t track={.all_tracks=true};
    track.participant_identity.funcs.encode=cubee_permission_identity;
    track.participant_identity.arg=*arg;
    return pb_encode_tag_for_field(out,field) &&
           pb_encode_submessage(out,LIVEKIT_PB_TRACK_PERMISSION_FIELDS,&track);
}

// 在申请首个回放轨道前限制订阅范围。
// 订阅许可和数据包投递各自独立，不能依靠定向状态包保护录像内容。
// 订阅允许的范围与当前一次回放会话绑定。
// 重新开启任意录像时仍受同一参与者约束。
int cubee_room_restrict(struct cubee_room *r,const char *viewer)
{
    if (!cubee_room_present(r,viewer) || *r->video_sid) return -EACCES;
    livekit_pb_signal_request_t request={.which_message=LIVEKIT_PB_SIGNAL_REQUEST_SUBSCRIPTION_PERMISSION_TAG};
    // 精简绑定将轨道许可表保留为编码回调。
    // 本次只序列化一个参与者，不建立无限增长的授权数组。
    pb_callback_t *list=&request.message.subscription_permission.track_permissions;
    list->funcs.encode=cubee_permission_track;
    list->arg=(void *)viewer;
    pb_ostream_t out=pb_ostream_from_buffer(r->buf,sizeof(r->buf));
    if (!pb_encode(&out,LIVEKIT_PB_SIGNAL_REQUEST_FIELDS,&request)) return -EMSGSIZE;
    return cubee_signal_send(r->signal,r->buf,out.bytes_written);
}

// SFU 填充参与者身份，若同时携带 SID 则必须匹配当前房间名册。
// 只接收普通用户数据，拒绝将其他轨道和未知数据流转为指令。
// 一次只处理一个原始包。
// 发送者身份来自 SFU 包头，不从业务正文提取。
int cubee_room_receive(struct cubee_room *r,struct cubee_user_data *out)
{
    if (!r || !r->ready || !out) return -EINVAL;
    if (r->control_deadline) return 0;
    size_t size;
    int rc=cubee_peer_receive(r->pub,r->buf,sizeof(r->buf),&size);
    if (rc!=1) return rc;
    livekit_pb_data_packet_t packet={0};
    pb_istream_t in=pb_istream_from_buffer(r->buf,size);
    if (!pb_decode(&in,LIVEKIT_PB_DATA_PACKET_FIELDS,&packet)) return 0;
    rc=0;
    const char *id=packet.participant_identity;
    livekit_pb_user_packet_t *u=&packet.value.user;
    // 在展开生成头的联合体之前核对消息类型。
    // 非用户数据和过长消息直接忽略。
    if (packet.which_value!=LIVEKIT_PB_DATA_PACKET_USER_TAG || !u->payload ||
        !u->payload->size || u->payload->size>sizeof(out->body) || !u->topic ||
        !*u->topic || strlen(u->topic)>=sizeof(out->topic)) goto done;
    // 服务器可能移除已经完成路由的目的列表。
    // 若列表存在，必须唯一且精确地指向本设备。
    if (packet.destination_identities_count && (packet.destination_identities_count!=1 ||
        strcmp(packet.destination_identities[0],r->device))) goto done;
    for (unsigned i=0;i<8;++i) {
        if (!r->viewers[i][0] || (id && *id && strcmp(id,r->viewers[i])) ||
            (*packet.participant_sid && strcmp(packet.participant_sid,r->viewer_sid[i]))) continue;
        // 身份和 SID 至少要有一个可以核对。
        // 两者同时出现时必须映射到同一个有效槽。
        if ((!id || !*id) && !*packet.participant_sid) break;
        // 只复制通过名册验证的身份。
        // 释放 protobuf 后输出仍可交给业务线程。
        strcpy(out->sender,r->viewers[i]);
        strcpy(out->topic,u->topic);
        memcpy(out->body,u->payload->bytes,u->payload->size);
        out->size=u->payload->size;
        rc=1;
        break;
    }
done:
    pb_release(LIVEKIT_PB_DATA_PACKET_FIELDS,&packet);
    // 解码对象已释放，回复时可安全复用房间信令缓冲。
    // 直连消息与语音命令共享每轮至多一包的消费预算。
    if (rc==1 && r->direct && !strcmp(out->topic,CUBEE_DIRECT_TOPIC)) {
        cubee_direct_receive(r->direct,out,cubee_now());
        return 0;
    }
    return rc;
}

// 权限和音轨同时复核，防止按旧 SID 播放已离场用户的声音。
// 音轨与参与者绑定，不能仅凭 Track SID 打开扬声器。
// 初始静音预发布可用于对讲握手；解除静音后再静音及已离场轨道不可继续交付。
static bool cubee_track_present(const struct cubee_room *r,const char *user,const char *sid)
{
    for (unsigned i=0;i<8;++i) {
        if (strcmp(r->viewers[i],user) || strcmp(r->tracks[i],sid)) continue;
        return r->track_phase[i]!=CUBEE_TRACK_NONE && r->track_phase[i]!=CUBEE_TRACK_STOPPED;
    }
    return false;
}

#ifdef CUBEE_TEST_RECEIVER
// 测试观察端仅向本次隔离房间请求真实发布得到的视频 SID。
// 不引入设备业务可调用的无条件视频订阅入口。
int cubee_test_video_subscription(struct cubee_room *r,const char *sid,bool enabled)
{
    // 发布端确认早于观察端收到名册时，不向尚未可见的 SID 发送订阅。
    if (enabled) {
        bool found=false;
        for (unsigned i=0;i<8;i++)
            if (*r->viewers[i] && (!strcmp(sid,r->observed_video[i][0]) ||
                                   !strcmp(sid,r->observed_video[i][1]))) found=true;
        if (!found) return -EAGAIN;
    }
    char *track=(char *)sid;
    livekit_pb_signal_request_t req={.which_message=LIVEKIT_PB_SIGNAL_REQUEST_SUBSCRIPTION_TAG};
    req.message.subscription=(livekit_pb_update_subscription_t){.track_sids_count=1,
        .track_sids=&track,.subscribe=enabled};
    pb_ostream_t out=pb_ostream_from_buffer(r->buf,sizeof(r->buf));
    if (!pb_encode(&out,LIVEKIT_PB_SIGNAL_REQUEST_FIELDS,&req)) return -EMSGSIZE;
    return cubee_signal_send(r->signal,r->buf,out.bytes_written);
}

// 白盒测试专用：将一条完整 SignalResponse.update 交给正式名册解析和音轨状态机。
// 不建立网络或发送信令，只借用房间接收区解析 TrackInfo.source 并保留测试事件。
bool cubee_test_room_update(struct cubee_room *r,const uint8_t *buf,size_t size)
{
    if (!r || !buf || !size || size>sizeof(r->buf)) return false;
    memcpy(r->buf,buf,size);
    livekit_pb_signal_response_t response={0};
    pb_istream_t in=pb_istream_from_buffer(r->buf,size);
    bool ok=pb_decode(&in,LIVEKIT_PB_SIGNAL_RESPONSE_FIELDS,&response);
    // 只接受参与者更新；其他消息不能修改本测试所核对的房间名册。
    if (ok && response.which_message==LIVEKIT_PB_SIGNAL_RESPONSE_UPDATE_TAG) {
        for (pb_size_t i=0;i<response.message.update.participants_count;++i)
            cubee_participant(r,&response.message.update.participants[i],size,false);
    } else ok=false;
    pb_release(LIVEKIT_PB_SIGNAL_RESPONSE_FIELDS,&response);
    return ok;
}

// 测试用只读入口；正式对讲授权和音频交付都复用同一个轨道有效性判断。
bool cubee_test_room_track_present(const struct cubee_room *r,const char *viewer,const char *sid)
{
    return cubee_track_present(r,viewer,sid);
}

// 离线回归注入单调时间，避免真实等待或借用生产连接。
int cubee_test_viewers(struct cubee_room *room,int64_t now)
{
    return cubee_check_viewers(room,now);
}

// 产品结构只在实现单元可见，白盒测试通过独立生命周期入口取得空房间。
// 只填入参与者身份校验需要的会话后缀，不建立连接或注册回调。
struct cubee_room *cubee_test_room_new(const char *session)
{
    if (!session || strlen(session)>=sizeof(((struct cubee_room *)0)->session)) return NULL;
    struct cubee_room *r=calloc(1,sizeof(struct cubee_room));
    if (r) strcpy(r->session,session);
    return r;
}

// 仅释放空测试房间；未连接的房间不持有信令、发布端或额外分配。
void cubee_test_room_free(struct cubee_room *r)
{
    free(r);
}
#endif

// 订阅仅覆盖一个明确音轨。切换时先废弃旧队列，未收到确认前不会报告播放。
int cubee_room_talk(struct cubee_room *r,const char *viewer,const char *sid,bool enabled)
{
    if (!r || !r->ready || !r->sub || !viewer || !*viewer || !sid || !*sid) return -EINVAL;
    // 申请时检查当前有效性。
    // 关闭时允许轨道已消失，确保仍能完成本地清理。
    // 授权的身份必须与更新事件中记录的麦克风同时匹配。
    // 浏览器正在撤销轨道时宁可拒绝启用，不能选择其他在线用户。
    if (enabled && !cubee_track_present(r,viewer,sid)) return -EACCES;
    // 不得通过重复请求将已激活订阅切换到其他身份。
    // 需要先完整撤销上一条订阅。
    if (r->subscribed && (strcmp(r->talker,viewer) || strcmp(r->talk_sid,sid))) return -EBUSY;
    if (r->subscribed==enabled) return 0;
    // 信令只包含一个目标音轨。
    // 没有全房间订阅或视频自动订阅。
    char *track=(char *)sid;
    livekit_pb_signal_request_t req={.which_message=LIVEKIT_PB_SIGNAL_REQUEST_SUBSCRIPTION_TAG};
    req.message.subscription=(livekit_pb_update_subscription_t){.track_sids_count=1,
        .track_sids=&track,.subscribe=enabled};
    pb_ostream_t out=pb_ostream_from_buffer(r->buf,sizeof(r->buf));
    if (!pb_encode(&out,LIVEKIT_PB_SIGNAL_REQUEST_FIELDS,&req)) return -EMSGSIZE;
    int rc=cubee_signal_send(r->signal,r->buf,out.bytes_written);
    if (rc) return rc;
    // 只有信令成功发送后才更新本地状态。
    // 音频是否真正到达由业务线程另行确认。
    r->subscribed=enabled;
    strcpy(r->talk_sid,sid);
    strcpy(r->talker,viewer);
    // 无条件回收在订阅切换之前到达的数据，包括仍在等待缺包的载荷。
    cubee_peer_audio_reset(r->sub);
    return 0;
}

// 没有活动对讲授权时不交付任何音频数据。
int cubee_room_audio(struct cubee_room *r,struct cubee_frame *out)
{
    if (!r || !r->ready || !out) return -EINVAL;
    // 未开启时无样本可读。
    // 已授权却发现音轨消失时返回断开错误以通知扬声器停止。
    if (!r->subscribed) return 0;
    if (!cubee_track_present(r,r->talker,r->talk_sid)) return -ENOTCONN;
    return cubee_peer_audio(r->sub,out);
}

// 重新协商视频轨道，保持同房间数据和语音传输。
// 本次 AddTrack 并不隐含媒体可用，必须等 Answer、SID 和第一帧提交成功。
int cubee_room_switch(struct cubee_room *r,const struct cubee_frame *first)
{
    if (!r || !r->ready || !*r->video_sid) return -ENOTCONN;
    // 底层交换发送器后需先提交申请，再发送携带同一 CID 的 Offer。
    // 音轨不重新申请，以免播放端需要同时切换声音。
    // 新格式不能继承旧轨道 SDP。切换后保持 SFU 到本次观看结束。
    cubee_direct_stop(r->direct);
    int rc=cubee_peer_swap(r->pub,first);
    if (rc) return rc;
    size_t n;
    char old[64];
    // 旧的 SID 仅用于核对服务端回执，不再提供给本次恢复点。
    // 协商阶段的消息仍由当前工作者处理。
    strcpy(old,r->video_sid);
    r->subscription_idr=false;
    r->first_retry=0;
    *r->video_sid=0;
    rc=cubee_track_named(r->pub,false,false,r->buf,sizeof(r->buf),&n);
    if (!rc) rc=cubee_signal_send(r->signal,r->buf,n);
    if (!rc) rc=cubee_offer(r->pub,true,r->buf,sizeof(r->buf),&n);
    if (!rc) rc=cubee_signal_send(r->signal,r->buf,n);
    // 给五秒控制请求保留部分响应时间。
    // 不能无限等待服务端返回一个已经失效的轨道。
    int64_t end=cubee_now()+4500;
    while (!rc && (!*r->video_sid || !cubee_publisher_ready(r->pub))) {
        if (cubee_now()>=end) return !*r->video_sid ? -ENODATA : -ETIMEDOUT;
        rc=cubee_event(r,50);
    }
    // 接收者依靠新的发布 SID 选择画面。
    // 仅收到旧的回执不能确认已经切换。
    if (!rc && !strcmp(old,r->video_sid)) return -EPROTO;
    if (!rc) rc=cubee_room_frame(r,first);
    return rc;
}

// 只更新同一轨道内的编码参数，恢复已有源时不申请额外的 SID。
int cubee_room_resize(struct cubee_room *r,const struct cubee_frame *first)
{
    if (r) cubee_direct_stop(r->direct);
    return r && r->ready ? cubee_peer_resize(r->pub,first) : -ENOTCONN;
}

// 关闭一代回放发布并等待远端接受停用，保留已经授权的控制连接。
// 清空 SID 后不再允许客户端绑定旧窗口。
// 服务端没有确认时返回错误，不得宣称已经成功停止。
int cubee_room_pause(struct cubee_room *r)
{
    if (!r || !r->ready) return -ENOTCONN;
    if (!*r->video_sid) return 0;
    // 暂停后不再读取帧，不能将直连回收推迟到下一个 IDR。
    // 恢复时重新走原来的建轨流程，不复用旧身份。
    cubee_direct_stop(r->direct);
    int closed=cubee_direct_close(&r->direct);
    if (closed) return closed;
    int rc=cubee_peer_pause(r->pub);
    size_t n=0;
    if (!rc) rc=cubee_offer(r->pub,true,r->buf,sizeof(r->buf),&n);
    if (!rc) rc=cubee_signal_send(r->signal,r->buf,n);
    // 停止与重新申请共用回放准备的总预算。
    // 旧轨未确认释放时不能把它的 SID 借给新媒体。
    int64_t end=cubee_now()+1500;
    while (!rc && !cubee_publisher_ready(r->pub)) {
        if (cubee_now()>=end) return -ETIMEDOUT;
        rc=cubee_event(r,50);
    }
    if (!rc) {
        // 只有在收发方向已经更新后清理两个身份。
        // 后续成功的发布必须重新登记所有需要的 SID。
        *r->video_sid=*r->audio_sid=0;
        r->audio=false;
    }
    return rc;
}

// 回放与隐私切换共享重新协商逻辑，选用各自的固定来源名。
// 只有实际收到新发布回执后才允许提交第一帧。
static int cubee_room_republish(struct cubee_room *r,const struct cubee_frame *first,bool audio,bool playback)
{
    if (!r || !r->ready || !first) return -EINVAL;
    // 发布轨道不能与上一代重叠。
    // 在新的一代开始前必须先确认旧发布已经撤销。
    if (*r->video_sid) return -EBUSY;
    // 首次播放按文件实际编码建立传输器。
    // 这样在尚未选择录像时无需猜测编码。
    int rc=cubee_peer_add_tracks(r->pub,first,audio);
    if (rc) return rc;
    r->audio=audio;
    size_t n;
    for (unsigned i=0;i<(audio ? 2u : 1u);++i) {
        // 轨道申请先于第二轮 Offer。
        // SID 由服务端分配，不能从文件标识推断。
        rc=cubee_track_named(r->pub,i==1,playback,r->buf,sizeof(r->buf),&n);
        if (rc || (rc=cubee_signal_send(r->signal,r->buf,n))) return rc;
    }
    rc=cubee_offer(r->pub,true,r->buf,sizeof(r->buf),&n);
    if (!rc) rc=cubee_signal_send(r->signal,r->buf,n);
    // 保持事件处理直到收到全部预期回执。
    // 超时后不得把只收到部分回执的媒体视作可播放。
    // 回放准备期间还需读取卡片并提交第一个恢复点。
    // 单次协商不能用掉全部会话存活时间。
    int64_t end=cubee_now()+3500;
    while (!rc && (!r->video_sid[0] || (audio && !r->audio_sid[0]) || !cubee_publisher_ready(r->pub))) {
        if (cubee_now()>=end) return -ETIMEDOUT;
        rc=cubee_event(r,100);
    }
    return rc;
}

// 历史回放保持原轨道名称，不从相机取帧。
int cubee_room_tracks(struct cubee_room *r,const struct cubee_frame *first,bool audio)
{
    return cubee_room_republish(r,first,audio,true);
}

// 直播只有旧媒体被暂停且授权仍有效时才能从新的 IDR 恢复。
int cubee_room_live_tracks(struct cubee_room *r,const struct cubee_frame *first,bool audio)
{
    int rc=cubee_room_service(r,1);
    return rc ? rc : cubee_room_republish(r,first,audio,false);
}

// 仅返回已经收到真实发布回执的音轨 SID。
const char *cubee_room_audio_sid(const struct cubee_room *r)
{
    return r && r->ready && *r->audio_sid ? r->audio_sid : NULL;
}
