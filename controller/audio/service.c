// 由会话工作者处理远端控制、采集和对讲。所有状态只存在于当前观看期。
#include "voice.h"
#include <errno.h>

// 每次新对讲只允许使用该房间未使用过的 SID，防止旧媒体恢复进入新授权。
// 只有实际设备和信令都完成时才报告已开启。
// 发话能力和监听能力互相独立。
// 扬声器不受本地麦克风开关控制。
// 开启时仍要经过全双工能力检查。
static const char *cubee_talk(struct cubee_voice *v,const struct cubee_voice_request *r,bool *waiting)
{
    // 只有控制循环需要等待轨道传播；停止路径不设置该输出。
    // 等待时返回空指针且不打开扬声器或消耗 SID，由服务循环继续重试。
    if (waiting) *waiting=false;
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
        // 由房间模块核对当前实际轨道来源。
        // 不能按客户端请求直接接通输出设备。
        int rc=cubee_room_talk(v->room,r->sender,r->value,true);
        if (rc) {
            // -EACCES 在名册中尚看不到该轨道，可能只是信令传播落后于控制包。
            // 控制循环保留 ACCEPTED 并在五秒内重试，不立即判成身份错误。
            if (rc==-EACCES && waiting) { *waiting=true; return NULL; }
            return rc==-EACCES ? "TRACK_MISMATCH" : "MEDIA_ERROR";
        }
        // 若本机扬声器无法启动，立即撤销已递交的订阅。
        // 不能遗留一个无人消费的远端流。
        if (cubee_sound_talk(v->capture,true)) {
            cubee_room_talk(v->room,r->sender,r->value,false);
            return "MEDIA_ERROR";
        }
        // 只有房间确认轨道归属且硬件订阅申请成功，才把 SID 计入退役列表。
        // 传播延迟或授权失败不能污染该表，否则无状态重试同一 SID 会永久失败。
        strcpy(v->used[v->used_count++],r->value);
        // 扬声器方向和订阅已就绪，现在记录唯一活动发话者。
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
// 同一次设备麦克风开启可以对应多个独立请求号。
// 每个请求都需要单独的终态确认。
static int cubee_finish_pending(struct cubee_voice *v,const char *code)
{
    // 只有设备麦克风的实际发布需要等待首个有效样本。
    // 监听可以在对讲已就绪时独立启动，两个方向的等待不共享名额。
    struct cubee_voice_reply **pending=v->listening;
    int rc=0;
    // 在编码终态之前移除准备标记。
    // 保证成功回执读取到 publishing 的实际状态。
    unsigned size=v->mic_pending;
    v->mic_pending=0;
    for (unsigned i=0;!rc && i<size;++i) {
        // 请求缓存的有效期远大于五秒准备窗口。
        // 等待期间引用保持在同一会话内。
        struct cubee_voice_reply *entry=pending[i];
        rc=cubee_voice_ack(v,&entry->request,code,NULL,entry);
    }
    v->mic_pending=0;
    return rc;
}

// 对讲轨道传播期间收到的多个开启请求共享同一次最终确认循环。
// 停止、暂停或超时统一结束这些等待者；先清空数量避免已结算请求再次调度。
static int cubee_finish_talking(struct cubee_voice *v,const char *code)
{
    unsigned size=v->talk_pending;
    v->talk_pending=0;
    int rc=0;
    for (unsigned i=0;!rc && i<size;++i) {
        struct cubee_voice_reply *entry=v->talking[i];
        rc=cubee_voice_ack(v,&entry->request,code,NULL,entry);
    }
    v->talk_pending=0;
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
            if (!strcmp(r.kind,"audio.talk.set")) cubee_talk(v,&r,NULL);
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
        // 关闭设备麦克风不能等待之前的开启自然成功。
        // 停止对讲也先取消仍在等待轨道可见的开启请求。
        if (!talk && v->mic_pending && !r.enabled) {
            int rc=cubee_finish_pending(v,"BUSY");
            if (rc) return rc;
        }
        if (talk && v->talk_pending && !r.enabled) {
            int rc=cubee_finish_talking(v,"BUSY");
            if (rc) return rc;
        }
        // 对讲只有轨道尚未可见的请求需要在后续服务循环重试。
        // 等待槽已满时拒绝新请求，不能把未登记的指针写出数组。
        if (talk && r.enabled && v->talk_pending>=8)
            return cubee_voice_ack(v,&r,"BUSY",NULL,entry);
        // 重复的设备麦克风开启请求只附加等待者。
        if (!talk && r.enabled && v->mic_pending) {
            // 分组限制单一硬件动作挂起的请求数量。
            // 多余请求会有自己的最终拒绝回执。
            if (v->mic_pending>=8) return cubee_voice_ack(v,&r,"BUSY",NULL,entry);
            v->listening[v->mic_pending++]=entry;
            return cubee_voice_ack(v,&r,"ACCEPTED",NULL,entry);
        }
        // 实际切换需要先告知接单状态。
        // 不改变硬件的状态查询可以直接完成。
        if (r.enabled!=(talk ? v->talk : v->listen)) {
            int rc=cubee_voice_ack(v,&r,"ACCEPTED",NULL,entry);
            if (rc) return rc;
        }
        bool waiting=false;
        code=talk ? cubee_talk(v,&r,&waiting) : cubee_listen(v,&r);
        // 轨道尚未进入名册时房间返回 -EACCES，只保留已发送的 ACCEPTED。
        // 请求已在回复表登记并保存完整 SID，后续服务循环会在预算内重试。
        if (waiting) {
            v->talking[v->talk_pending++]=entry;
            return 0;
        }
        v->error=!strcmp(code,"MEDIA_ERROR") ? code : NULL;
        // 扬声器方向开启且订阅成功即可报告 ready，首包仅用于随后的 playing 状态。
        // 客户端收到 COMPLETED 后才解除本地静音，板端不能等待首包来发送最终回执。
        // 设备麦克风发布仍需等待真实样本，保留 ACCEPTED 到首个有效音频。
        if (!talk && r.enabled && !strcmp(code,"COMPLETED") && !previous_listen) {
            v->listening[v->mic_pending++]=entry;
            v->mic_limit=now+5;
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

// 按服务节拍重试等待对讲轨道的请求，直到房间确认归属并在五秒内完成开启。
// 成功后的最终 COMPLETED/ready 在此立即发送，首包只负责之后的 playing 状态。
// 请求从登记时起算自己的准备预算，超时或发送失败不再继续占用硬件入口。
static int cubee_retry_talking(struct cubee_voice *v,double now)
{
    if (!v->talk_pending) return 0;
    bool before=v->talk;
    int rc=0;
    unsigned keep=0,total=v->talk_pending;
    for (unsigned i=0;i<total;++i) {
        struct cubee_voice_reply *entry=v->talking[i];
        if (rc || now-entry->created>=5.0) {
            if (!rc) rc=cubee_voice_ack(v,&entry->request,"TIMEOUT",NULL,entry);
            else v->talking[keep++]=entry;
            continue;
        }
        bool waiting=false;
        const char *code=cubee_talk(v,&entry->request,&waiting);
        if (waiting) {
            v->talking[keep++]=entry;
            continue;
        }
        v->error=code && !strcmp(code,"MEDIA_ERROR") ? "MEDIA_ERROR" : NULL;
        rc=cubee_voice_ack(v,&entry->request,code,NULL,entry);
    }
    v->talk_pending=keep;
    if (!rc && before!=v->talk) rc=cubee_voice_state(v);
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
            rc=cubee_finish_pending(v,"MICROPHONE_DISABLED");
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
    // 轨道更新由独立的房间信令循环处理；控制工作线程每轮重试等待中的对讲。
    // 此轮若已有请求就绪会先发送最终回执，再处理可能已经到达的音频包。
    rc=cubee_retry_talking(v,now);
    if (rc) return rc;
    // 麦克风开启没有按时产生有效样本时关闭采集。
    // 超时不允许迟到媒体改变业务终态。
    if (v->mic_pending && now>=v->mic_limit) {
        struct cubee_voice_request stop={0};
        cubee_listen(v,&stop);
        rc=cubee_finish_pending(v,"TIMEOUT");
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
                rc=cubee_finish_pending(v,"COMPLETED");
                if (!rc) rc=cubee_voice_state(v);
            }
            free((void *)f.payload);
        }
        if (rc) {
            v->listen=false;
            v->error="MEDIA_ERROR";
            cubee_sound_listen(v->capture,false);
            rc=cubee_finish_pending(v,"MEDIA_ERROR");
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
        // ready 已在扬声器方向和订阅成功时确认，首包只推动实际播放状态。
        // 客户端此前已收到最终回执并解除静音，板端不能再次等待首包才完成开启。
        free((void *)f.payload);
    }
    // 播放确认可能早于本次工作循环。
    // 先提交 ready 回执，再判断是否需要独立的 playing 通知。
    bool playing=false;
    if (!rc) rc=cubee_sound_status(v->capture,&playing);
    if (rc) {
        struct cubee_voice_request stop={0};
        cubee_talk(v,&stop,NULL);
        // 轨道正常离场与本机播放出错有不同含义。
        // 对讲已没有待确认请求，停止硬件后只刷新真实状态。
        v->error=rc==-ENOTCONN ? NULL : "MEDIA_ERROR";
        return cubee_voice_state(v);
    }
    if (playing==v->playing) return 0;
    v->playing=playing;
    return cubee_voice_state(v);
}

// 视频隐私代际切换会释放实际媒体进程，旧音频许可不可隐式重放。
// 保留请求去重表，明确结束尚未发布成功的设备麦克风请求，并通知当前用户。
int cubee_voice_pause(struct cubee_voice *v)
{
    if (!v || (!v->talk && !v->listen && !v->mic_pending && !v->talk_pending)) return 0;
    struct cubee_voice_request stop={0};
    const char *a=cubee_listen(v,&stop);
    const char *b=cubee_talk(v,&stop,NULL);
    if (strcmp(a,"COMPLETED") || strcmp(b,"COMPLETED")) return -EIO;
    int rc=cubee_finish_pending(v,"MEDIA_ERROR");
    if (!rc && v->talk_pending) rc=cubee_finish_talking(v,"MEDIA_ERROR");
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
