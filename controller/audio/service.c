// 由会话工作者处理远端控制、采集和对讲。所有状态只存在于当前观看期。
#include "voice.h"
#include <errno.h>

// 每次新对讲只允许使用该房间未使用过的 SID，防止旧媒体恢复进入新授权。
// 只有实际设备和信令都完成时才报告已开启。
// 发话能力和监听能力互相独立。
// 扬声器不受本地麦克风开关控制。
// 开启时仍要经过全双工能力检查。
static const char *cubee_talk(struct cubee_voice *v,const struct cubee_voice_request *r)
{
    if (r->enabled) {
        if (!(v->caps&2)) return "UNSUPPORTED_TYPE";
        if (!(v->caps&4)) return "DUPLEX_UNSUPPORTED";
        // 有活动发话者时禁止其他观看者接管。
        // 即便两人声称使用相同轨道名称也必须复核身份。
        if (v->talk && strcmp(v->talker,r->sender)) return "TRACK_MISMATCH";
        // 同一发话人更换 SID 也必须先明确停止。
        // 已在使用的同一 SID 可重放成功状态。
        if (v->talk && strcmp(v->sid,r->value)) return "BUSY";
        if (v->talk) return "COMPLETED";
        // 显式停止后不复用历史 SID。
        // 该保护不受一分钟请求缓存过期影响。
        // 每名参与者独立保存最近一次请求序号。
        // 预留容量不随输入无限增长。
        for (unsigned i=0;i<v->used_count;++i)
            if (!strcmp(v->used[i],r->value)) return "TRACK_MISMATCH";
        // 退休记录的上限作用于单次观看。
        // 满载时拒绝继续分配，避免旧授权重新生效。
        if (v->used_count>=64) return "BUSY";
        strcpy(v->used[v->used_count++],r->value);
        // 由房间模块核对当前实际轨道来源。
        // 不能按客户端请求直接接通输出设备。
        int rc=cubee_room_talk(v->room,r->sender,r->value,true);
        if (rc) return rc==-EACCES ? "TRACK_MISMATCH" : "MEDIA_ERROR";
        // 若本机扬声器无法启动，立即撤销已递交的订阅。
        // 不能遗留一个无人消费的远端流。
        if (cubee_sound_talk(v->capture,true)) {
            cubee_room_talk(v->room,r->sender,r->value,false);
            return "MEDIA_ERROR";
        }
        // 只有硬件和订阅申请都通过才记为活动方向。
        // 最终成功还要等待实际 Opus 到达。
        strcpy(v->sid,r->value);
        strcpy(v->talker,r->sender);
        v->talk=true;
    } else if (v->talk) {
        // 先关本地输出，避免网络停止延迟期间继续发声。
        // 远端订阅撤销也必须单独尝试。
        int a=cubee_sound_talk(v->capture,false);
        int b=cubee_room_talk(v->room,v->talker,v->sid,false);
        v->talk=v->playing=false;
        if (a || b) return "MEDIA_ERROR";
    }
    return "COMPLETED";
}

// 设备侧总权限高于控制消息。关闭录音权限后不会自动恢复监听。
// 开启前检查当前设备授权。
// 实际音频端点仍会在自己的互斥区内再次复核。
static const char *cubee_listen(struct cubee_voice *v,const struct cubee_voice_request *r)
{
    if (r->enabled && !(v->caps&1)) return "UNSUPPORTED_TYPE";
    if (r->enabled && !v->microphone) return "MICROPHONE_DISABLED";
    // 重复开关不重启已工作的拾音器。
    // 这样本地录音和直播不会因重投产生音频间隙。
    if (r->enabled==v->listen) return "COMPLETED";
    // 音频服务的忙错误映射到可重试业务码。
    // 其他硬件故障不伪装为不支持。
    int rc=cubee_sound_listen(v->capture,r->enabled);
    v->listen=!rc && r->enabled;
    if (rc==-EACCES) return "MICROPHONE_DISABLED";
    if (rc==-EBUSY) return "BUSY";
    return rc ? "MEDIA_ERROR" : "COMPLETED";
}

// 同一请求按已解析字段比较，不依赖结构体填充字节。
// 请求编号和发送者已作为复合索引校验。
// 其余影响副作用的参数都必须逐项相同。
static bool cubee_same(const struct cubee_voice_request *a,const struct cubee_voice_request *b)
{
    return a->seq==b->seq && a->ts==b->ts && a->expires==b->expires && a->enabled==b->enabled &&
        !strcmp(a->kind,b->kind) && !strcmp(a->value,b->value);
}

// 过期检查在精确重放之后执行；水位只在本会话结束时清除。
// 画质和音频使用独立的容量，画质切换不能抢占停止对讲的请求窗口。
// 同一次硬件开启可以对应多个独立请求号。
// 每个请求都需要单独的终态确认。
static int cubee_finish_pending(struct cubee_voice *v,bool talk,const char *code)
{
    // 两个方向的准备等待互不占用名额。
    // 监听可以在对讲尚未收到第一包时独立启动。
    unsigned *count=talk ? &v->talk_pending : &v->mic_pending;
    struct cubee_voice_reply **pending=talk ? v->talking : v->listening;
    int rc=0;
    // 在编码终态之前移除准备标记。
    // 保证成功回执读取到 publishing 或 ready 的实际状态。
    unsigned size=*count;
    *count=0;
    for (unsigned i=0;!rc && i<size;++i) {
        // 请求缓存的有效期远大于五秒准备窗口。
        // 等待期间引用保持在同一会话内。
        struct cubee_voice_reply *entry=pending[i];
        rc=cubee_voice_ack(v,&entry->request,code,NULL,entry);
    }
    *count=0;
    return rc;
}

// 同方向的开启请求共用一次硬件操作，停止则先取消所有待确认开启。
static int cubee_control(struct cubee_voice *v,struct cubee_quality_state *q,
                         cubee_switch_quality change,void *ctx)
{
    // 先清空未出现的可选字段。
    // 不得意外继承上一次授权中出现的轨道标识。
    struct cubee_voice_request r={0};
    const char *code=cubee_voice_decode(v,&r);
    if (!code) return 0;
    // 一个信封只由一种业务消费。
    // 语音操作不能通过重复的画质请求号干扰另一类回执。
    bool quality=!strcmp(r.kind,"live.quality.set");
    if (!quality) q=NULL;
    struct cubee_controls *ctl=quality ? &v->quality : &v->audio;
    double now=cubee_voice_now();
    // 先定位精确重放，再考虑新请求。
    // 即便表满也要允许已有请求领取最终回执。
    struct cubee_voice_reply *entry=NULL;
    for (unsigned i=0;i<32;++i) {
        struct cubee_voice_reply *x=&ctl->replies[i];
        // 回收旧响应并释放序列化缓冲。
        // 已保存的观看者水位独立于这个缓存。
        if (x->wire && now-x->created>=60) {
            free(x->wire);
            x->wire=NULL;
        }
        if (!x->wire) entry=x;
        // 只有同一个真实发起者才有权取回历史回复。
        // 其他用户使用同名请求不会碰撞。
        else if (!strcmp(x->request.id,r.id) && !strcmp(x->request.sender,r.sender)) {
            // 原样重放不能产生新的输出序号。
            // 相同 ID 更改参数时不覆盖历史结果。
            if (!*code && cubee_same(&x->request,&r))
                return cubee_room_send(v->room,r.sender,(uint8_t *)x->wire,strlen(x->wire));
            return cubee_voice_ack(v,&r,"BAD_PAYLOAD",q,NULL);
        }
    }
    unsigned i=0;
    while (i<8 && *ctl->viewer[i] && strcmp(ctl->viewer[i],r.sender)) ++i;
    // 已经过期的请求不得执行动作。
    // 画质命令还限制设备当前时间之后的最大授权跨度。
    if (!*code && (r.expires<=now || (quality && r.expires>now+10))) code="EXPIRED";
    // 先检查参与者数量再访问相应的序号槽。
    // 收到第九名观看者时仍可返回明确繁忙结果。
    if (!*code && i==8) code="BUSY";
    if (!*code && r.seq<=ctl->seq[i]) code="STALE_SEQ";
    if (*code) return cubee_voice_ack(v,&r,code,q,NULL);
    // 只有通过身份与时间核对后才占用水位。
    // 后续同一编号不能借更换 reqId 重新执行。
    strcpy(ctl->viewer[i],r.sender);
    ctl->seq[i]=r.seq;
    // 回执缓存满了也必须实际关闭已授权输入或扬声器。
    // 无法保留本次确认时返回 BUSY，不能因失去回执容量而继续播放。
    // 缓存满时不执行新的开启动作。
    // 关闭操作的安全性优先于重放便利。
    if (!entry) {
        if (!quality && !r.enabled) {
            if (!strcmp(r.kind,"audio.mic.set")) cubee_listen(v,&r);
            if (!strcmp(r.kind,"audio.talk.set")) cubee_talk(v,&r);
        }
        return cubee_voice_ack(v,&r,"BUSY",q,NULL);
    }
    // 登记规范化请求后才能启动真实动作。
    // 该记录与输入缓冲区没有共享字节。
    entry->request=r;
    entry->created=now;
    bool previous_listen=v->listen,previous_talk=v->talk;
    // 画质档位和主副码流归直播模块管理。
    // 语音模块只负责共用控制信封和回执顺序。
    if (quality) code=change(ctx,r.value,q);
    else if (!strcmp(r.kind,"audio.state.get")) code="COMPLETED";
    else {
        bool talk=!strcmp(r.kind,"audio.talk.set");
        unsigned *count=talk ? &v->talk_pending : &v->mic_pending;
        struct cubee_voice_reply **pending=talk ? v->talking : v->listening;
        // 关闭命令不能等待之前的开启自然成功。
        // 结束旧的开启等待后再执行硬件停止。
        if (*count && !r.enabled) {
            int rc=cubee_finish_pending(v,talk,"BUSY");
            if (rc) return rc;
        }
        // 重复的同方向开启请求只附加等待者。
        // 对讲还须确保原始发起人和轨道完全一致。
        if (r.enabled && *count && (!talk ||
            (!strcmp(v->talker,r.sender) && !strcmp(v->sid,r.value)))) {
            // 分组限制单一硬件动作挂起的请求数量。
            // 多余请求会有自己的最终拒绝回执。
            if (*count>=8) return cubee_voice_ack(v,&r,"BUSY",NULL,entry);
            pending[(*count)++]=entry;
            return cubee_voice_ack(v,&r,"ACCEPTED",NULL,entry);
        }
        // 实际切换需要先告知接单状态。
        // 不改变硬件的状态查询可以直接完成。
        if (r.enabled!=(talk ? v->talk : v->listen)) {
            int rc=cubee_voice_ack(v,&r,"ACCEPTED",NULL,entry);
            if (rc) return rc;
        }
        code=talk ? cubee_talk(v,&r) : cubee_listen(v,&r);
        v->error=!strcmp(code,"MEDIA_ERROR") ? code : NULL;
        // 硬件命令完成后仍有媒体准备阶段。
        // 只有首个实际样本通过才更新最终可见状态。
        if (r.enabled && !strcmp(code,"COMPLETED") && !(talk ? previous_talk : previous_listen)) {
            pending[(*count)++]=entry;
            if (talk) v->talk_limit=now+5;
            else v->mic_limit=now+5;
            return 0;
        }
    }
    // 画质切换无法恢复旧来源时必须结束观看。
    // 不能以仍在播放原档位的状态回复。
    if (!code) {
        // 硬件恢复失败时不能再报告原来的轨道信息。
        cubee_voice_ack(v,&r,"MEDIA_ERROR",NULL,NULL);
        return -EIO;
    }
    int rc=cubee_voice_ack(v,&r,code,q,entry);
    if (!rc && (v->listen!=previous_listen || v->talk!=previous_talk)) rc=cubee_voice_state(v);
    return rc;
}

// 每轮最多处理一条控制和各一帧音频，视频和心跳不能因语音输入饿死。
// 正常运行中只有该工作线程改变会话状态。
// 音频服务读线程只提交原始样本和事件。
int cubee_voice_service(struct cubee_voice *v,struct cubee_quality_state *q,
                         cubee_switch_quality change,void *ctx)
{
    if (!v || !q || !change) return -EINVAL;
    // 检查平台对设备总权限的异步变更。
    // 撤销权限优先于处理队列中的远端开启请求。
    bool allowed=cubee_sound_allowed(v->capture);
    int rc=0;
    if (allowed!=v->microphone) {
        // 总开关关闭时本地服务已经停止采集。
        // 仍待确认的启动命令必须明确失败。
        if (!allowed) {
            v->listen=false;
            rc=cubee_finish_pending(v,false,"MICROPHONE_DISABLED");
            if (rc) return rc;
        }
        v->microphone=allowed;
        rc=cubee_voice_state(v);
    }
    // 每轮限制一条控制命令。
    // 不得因为请求淹没而饿死信令或视频线程。
    if (!rc) rc=cubee_room_receive(v->room,&v->input);
    if (rc==1) rc=cubee_control(v,q,change,ctx);
    if (rc) return rc;
    struct cubee_frame f;
    double now=cubee_voice_now();
    // 麦克风开启没有按时产生有效样本时关闭采集。
    // 超时不允许迟到媒体改变业务终态。
    if (v->mic_pending && now>=v->mic_limit) {
        struct cubee_voice_request stop={0};
        cubee_listen(v,&stop);
        rc=cubee_finish_pending(v,false,"TIMEOUT");
        if (rc) return rc;
    }
    // 对讲准备需要远端实际发送 Opus。
    // 长时间收不到首包时释放订阅和扬声器。
    if (v->talk_pending && now>=v->talk_limit) {
        struct cubee_voice_request stop={0};
        cubee_talk(v,&stop);
        rc=cubee_finish_pending(v,true,"TIMEOUT");
        if (rc) return rc;
    }
    if (v->listen) {
        // 取样不等待新包，返回零表示本轮没有待发音频。
        // 收到完整样本后才交给 RTP 发布。
        rc=cubee_sound_next(v->capture,&f);
        if (rc==1) {
            rc=cubee_room_frame(v->room,&f);
            // 首个样本提交给 WebRTC 后才能报告监听就绪。
            // 状态通知排在请求的最终确认之后。
            if (!rc && v->mic_pending) {
                rc=cubee_finish_pending(v,false,"COMPLETED");
                if (!rc) rc=cubee_voice_state(v);
            }
            free((void *)f.payload);
        }
        if (rc) {
            v->listen=false;
            v->error="MEDIA_ERROR";
            cubee_sound_listen(v->capture,false);
            rc=cubee_finish_pending(v,false,"MEDIA_ERROR");
            return rc ? rc : cubee_voice_state(v);
        }
    }
    // 没有活动授权时不读取远端声音。
    // 独立的接收连接也不会主动打开设备输出。
    if (!v->talk) return 0;
    rc=cubee_room_audio(v->room,&f);
    if (rc==1) {
        // 远端 RTP 可以从零开始。
        // 设备使用非零值表示有效的采集时间。
        if (!f.timestamp_us) f.timestamp_us=1;
        rc=cubee_sound_play(v->capture,&f);
        // 将对端第一包送入本机才完成对讲准备。
        // 扬声器是否真实播放还要单独等待设备事件。
        if (!rc && v->talk_pending) {
            rc=cubee_finish_pending(v,true,"COMPLETED");
            if (!rc) rc=cubee_voice_state(v);
        }
        free((void *)f.payload);
    }
    // 播放确认可能早于本次工作循环。
    // 先提交 ready 回执，再判断是否需要独立的 playing 通知。
    bool playing=false;
    if (!rc) rc=cubee_sound_status(v->capture,&playing);
    if (rc) {
        struct cubee_voice_request stop={0};
        cubee_talk(v,&stop);
        // 轨道正常离场与本机播放出错有不同含义。
        // 两种情况都要停止尚未完成的动作。
        v->error=rc==-ENOTCONN ? NULL : "MEDIA_ERROR";
        rc=cubee_finish_pending(v,true,"MEDIA_ERROR");
        return rc ? rc : cubee_voice_state(v);
    }
    if (playing==v->playing) return 0;
    v->playing=playing;
    return cubee_voice_state(v);
}

// 视频隐私代际切换会释放实际媒体进程，旧音频许可不可隐式重放。
// 保留请求去重表，明确结束尚未获得首包确认的操作，并通知当前用户。
int cubee_voice_pause(struct cubee_voice *v)
{
    if (!v || (!v->talk && !v->listen && !v->talk_pending && !v->mic_pending)) return 0;
    struct cubee_voice_request stop={0};
    const char *a=cubee_listen(v,&stop);
    const char *b=cubee_talk(v,&stop);
    if (strcmp(a,"COMPLETED") || strcmp(b,"COMPLETED")) return -EIO;
    int rc=cubee_finish_pending(v,false,"MEDIA_ERROR");
    if (!rc) rc=cubee_finish_pending(v,true,"MEDIA_ERROR");
    return rc ? rc : cubee_voice_state(v);
}

// 能力来自 .audio 查询，不允许由观看请求自行声明。
// 构造时只借用当前相机和房间。
// 请求表、轨道历史和授权标记不会跨会话共享。
int cubee_voice_open(struct cubee_voice **out,struct cubee_capture *capture,struct cubee_room *room,
                     const char *device,const char *session,unsigned caps)
{
    if (!out || *out || !capture || !room || !device || !session) return -EINVAL;
    struct cubee_voice *v=calloc(1,sizeof(*v));
    if (!v) return -ENOMEM;
    v->capture=capture;
    v->room=room;
    v->device=device;
    v->session=session;
    v->caps=caps;
    v->microphone=cubee_sound_allowed(capture);
    *out=v;
    return 0;
}

// 只停止本观看持有的方向，AAC 可继续由本地录像消费者使用。
// 即使第一条停止动作失败，也尝试清理另一条方向。
// 最后释放两组已缓存的独立回复。
int cubee_voice_close(struct cubee_voice **out)
{
    if (!out || !*out) return 0;
    struct cubee_voice *v=*out;
    int a=v->listen ? cubee_sound_listen(v->capture,false) : 0;
    int b=v->talk ? cubee_sound_talk(v->capture,false) : 0;
    for (unsigned i=0;i<32;++i) {
        free(v->audio.replies[i].wire);
        free(v->quality.replies[i].wire);
    }
    free(v);
    *out=NULL;
    return a ? a : b;
}
