// 直播发布只连接两个独立的资源，媒体输入和已授权的房间。
// 两者都允许在准备中途失败，统一由创建它们的工作线程清理。
#include "cubee_live.h"
#include "cubee_source.h"
#include "cubee_voice.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// 句柄不含传输 SDK 类型。相机服务不因单个观看退出而关闭。
struct cubee_live {
    // 两个句柄分别由各自模块构造和销毁。
    // 业务代码不访问其内部队列或套接字。
    struct cubee_source *source;
    struct cubee_room *room;
    struct cubee_race *race;
    unsigned caps;
    char session[513];
    // 音频控制只在实际采集会话中运行。
    // 诊断源可通过已有测试接口使用同一房间。
    struct cubee_voice *voice;
    // 配置归观看槽持有。
    // 停止过程不能先释放配置再归还采集租约。
    const struct cubee_view_options *options;
    struct cubee_quality_state quality;
    struct cubee_frame format;
    enum cubee_live_quality current;
    uint8_t kind;
    bool acquired, preview;
    // 同一会话允许在多个物理编码器之间切换。
    // 需要保存最后一次成功发送的媒体时间。
    uint64_t last_pts,offset;
};

// 正常关播和隐私切换共用释放顺序。隐私切换保留信令房间与控制请求历史。
static int cubee_release_source(struct cubee_live *s,bool pause)
{
    // 取流线程不持有任何房间引用。
    // 一个资源清理失败时仍可以尝试释放另一个。
    // 先关闭监听和扬声器。
    // 保证媒体子进程仍能处理最后的音频方向关闭回执。
    int rc=pause ? cubee_voice_pause(s->voice) : cubee_voice_close(&s->voice);
    int closed=cubee_source_close(&s->source);
    if (!rc) rc=closed;
    // 释放查看租约不会影响仍在录制的主流消费者。
    if (s->acquired) {
        // 副路已经关闭。取消、启动失败和正常关播均交还检测权限。
        int resumed=cubee_capture_hold_detection(s->options->capture,false);
        if (!rc) rc=resumed;
        int released=cubee_capture_release(s->options->capture,CUBEE_VIEWER);
        if (!rc) rc=released;
        s->acquired=false;
    }
    return rc;
}

// 撤销旧轨道并等待协商回执，再交还相机，禁止复用旧采集队列。
int cubee_live_pause(struct cubee_live *s)
{
    // 隐私暂停先停止两路媒体。只有已经存在的原房间允许在恢复时重新发布。
    if (s->race) {
        int closed=cubee_race_close(&s->race);
        if (closed || !s->room) return closed ? closed : -ENOTCONN;
    }
    int rc=cubee_room_pause(s->room); // 只有撤轨成功才能通知控制线程暂停完成。
    return rc ? rc : cubee_release_source(s,true); // 撤轨失败时由 stop 走完整关闭流程。
}

// 正常退出时还需要关闭房间，失败时保留未回收的句柄。
int cubee_live_stop(struct cubee_live **live)
{
    if (!live || !*live) return 0;
    struct cubee_live *s = *live;
    int rc=cubee_release_source(s,false);
    int race=cubee_race_close(&s->race);
    if (!rc) rc=race;
    int err = cubee_room_close(&s->room);
    // 未能释放的句柄不能丢失。
    // 外层根据是否为空决定能否归还观看槽。
    if (!s->source && !s->room && !s->race) {
        free(s);
        *live = NULL;
    }
    return rc ? rc : err;
}

// 仅当主路编码和尺寸均吻合时直接复用，避免重复占用硬件编码通道。
static const char *const cubee_quality_names[]={"","economy","standard","hd","uhd"};

// 返回的首帧有两种所有权。
// 副路借用预热缓存，主路由调用者释放 copy 中的载荷。
// 两种路径均以真实 IDR 作为协商依据。
static int cubee_choose_source(struct cubee_live *s,enum cubee_live_quality q,
                               const struct cubee_frame **initial,struct cubee_capture_frame *copy)
{
    const struct cubee_view_options *o=s->options;
    // 变更档位前先让上一条副路归还编码通道。
    // 不能同时保留两个额外的 VENC 输出。
    int rc=cubee_source_close(&s->source);
    if (rc) return rc;
    uint32_t duration=o->duration_us;
    if (o->capture) {
        // 仅在编码也匹配时才能复用主路。
        // 即使尺寸相同，H.265 也不能发给只接受 H.264 的客户端。
        bool primary=s->format.kind==s->kind &&
            ((s->format.width==1280 && q==CUBEE_LIVE_STANDARD) ||
             (s->format.width==2560 && q==CUBEE_LIVE_UHD));
        // 打开副路时停止向观看队列复制主路视频。
        // 录像仍可独立使用主路数据。
        // 1440p 主路使用紧凑布局后，省流与标准档可以让硬件继续检测。
        // 只有手选大尺寸副路才预先释放模型，保留媒体服务的余量保护。
        // 切回主路、较小副路或回退旧档位时解除阻止，不修改持久录像策略。
        bool reserve=s->room && !primary && s->format.width==2560 &&
                     (q==CUBEE_LIVE_HD || q==CUBEE_LIVE_UHD);
        rc=cubee_capture_hold_detection(o->capture,reserve);
        if (!rc) rc=cubee_capture_primary(o->capture,primary);
        if (rc) return rc;
        if (primary) {
            // 主码流等待新的关键帧有明确上限。
            // 超时后由上层选择恢复旧档位或释放会话。
            rc=cubee_capture_view(o->capture,copy,5000);
            if (!rc) *initial=&copy->frame;
            return rc;
        }
        // 标准档位复用主流实际帧时长。
        // 多路板的独立编码按已有媒体协议使用三十帧标称值。
        duration=s->format.width==1280 && q==CUBEE_LIVE_STANDARD ? s->format.duration_us : 33333;
    }
    return cubee_source_open(&s->source,initial,o->socket_path,q,s->kind,duration);
}

// 只有拿到实际恢复帧并完成建轨后才更新可见状态。
// 初次入房耗时较长，必须丢弃协商期间积攒的旧帧。
static int cubee_activate(struct cubee_live *s,enum cubee_live_quality q,const struct cubee_frame *f)
{
    // 只在协商后依据实际帧头报告宽高与 FPS。
    // 每次成功切换独立递增版本号。
    struct cubee_quality_state state={.quality=cubee_quality_names[q],.width=f->width,.height=f->height,
        .fps=(1000000+f->duration_us/2)/f->duration_us,.codec=f->kind==CUBEE_FRAME_H265 ? "h265":"h264",
        .sid=cubee_room_video_sid(s->room),.generation=s->quality.generation+1};
    // 预热阶段结束后重新请求 IDR。
    // 不会把用户等待连接期间积压的内容倒序发送。
    if (s->source) cubee_source_tcp_relay(s->source,cubee_room_tcp_video(s->room,s->race));
    int rc=s->source ? cubee_source_activate(s->source) : cubee_capture_primary(s->options->capture,true);
    s->preview=false;
    if (!rc) {
        s->quality=state;
        s->current=q;
        fprintf(stderr,"live source generation=%llu primary=%d width=%u height=%u\n",
                (unsigned long long)state.generation,!s->source,state.width,state.height);
    }
    return rc;
}

// 只在原观看工作线程调用，使用同一档位并重新获取恢复点。
// 轨道建立失败时结束本次观看，不沿用旧首帧、音频授权或已失效的 SID。
int cubee_live_resume(struct cubee_live *s)
{
    struct cubee_capture *capture=s->options->capture;
    // 成功后即使重新建轨失败，也由统一退出路径归还本次租约。
    int rc=cubee_capture_acquire(capture,CUBEE_VIEWER);
    if (rc) return rc;
    s->acquired=true;
    rc=cubee_capture_format(capture,&s->format);
    unsigned caps=0;
    if (!rc && cubee_sound_capabilities(capture,&caps)) caps=0;
    struct cubee_capture_frame copy={0};
    const struct cubee_frame *first=NULL;
    // 副路的首帧由 source 持有，主路则由 copy 持有并在函数结尾释放。
    // 重新选源也会按新媒体进程的能力决定是否暂时释放检测资源。
    if (!rc) rc=cubee_choose_source(s,s->current,&first,&copy);
    // 保留原房间重新发布，音频能力来自新采集进程。
    if (!rc) rc=cubee_room_live_tracks(s->room,first,(caps&1)!=0);
    // 在首个新 IDR 之前处理协商期间排队的房间消息。
    if (!rc) rc=cubee_room_service(s->room,1);
    if (!rc) rc=cubee_room_frame(s->room,first);
    if (!rc) {
        s->last_pts=first->timestamp_us;
        s->offset=0;
        // 新轨道从本次采集时间起算，档位间的时间补偿不跨进程继承。
        // 首帧交付后更新质量版本与 SID。
        rc=cubee_activate(s,s->current,first);
    }
    free((void *)copy.frame.payload);
    return rc;
}

// 变更失败时重新打开原档位。恢复失败则整个会话都必须结束。
// 切换路径与首次建轨的区别在于复用已授权房间。
// 尺寸改变后仍须重新确认完整恢复参数。
static int cubee_change_source(struct cubee_live *s,enum cubee_live_quality q)
{
    struct cubee_capture_frame copy={0};
    const struct cubee_frame *first=NULL;
    int rc=cubee_choose_source(s,q,&first,&copy);
    // 提交恢复帧的元数据后才允许启动新帧队列。
    // 失败时由上层重新选择之前的物理源。
    bool replace=q!=s->current;
    if (!rc && replace) {
        rc=cubee_room_switch(s->room,first);
        if (!rc) {
            // 新轨道有自己的采集基准。首个 IDR 在确认切档之前已提交。
            s->last_pts=first->timestamp_us;
            s->offset=0;
        }
    } else if (!rc) rc=cubee_room_resize(s->room,first);
    if (!rc) rc=cubee_activate(s,q,first);
    free((void *)copy.frame.payload);
    return rc;
}

// 低分辨率单流板不允许启动额外高分辨率编码器。
static const char *cubee_change_quality(void *ctx,const char *name,struct cubee_quality_state *state)
{
    struct cubee_live *s=ctx;
    // 远端只能选择协议预先定义的四个档位。
    // 传入值不能直接作为本机路径或裸命令。
    unsigned q=CUBEE_LIVE_ECONOMY;
    while (q<=CUBEE_LIVE_UHD && strcmp(name,cubee_quality_names[q])) ++q;
    if (q>CUBEE_LIVE_UHD || (s->format.width!=2560 && q!=CUBEE_LIVE_STANDARD))
        return "UNSUPPORTED_QUALITY";
    if (q==s->current || !cubee_change_source(s,q)) return "COMPLETED";
    // 切换失败后的恢复不算一次用户可见的档位变更。
    // 保留原来成功档位的代号用于回执。
    uint64_t generation=state->generation;
    if (!cubee_room_video_sid(s->room) || !*cubee_room_video_sid(s->room) ||
        cubee_change_source(s,s->current)) return NULL;
    state->generation=generation;
    return "MEDIA_ERROR";
}

// 原房间建连期间只消费可独立起播的真实副路，不重复创建编码器。
// 激活后每轮至多消费一帧，副路阻塞和超龄的处理仍由原采集线程负责。
static int cubee_live_preview(void *source,struct cubee_room *room,bool idr)
{
    struct cubee_live *s=source;
    if (!s->preview) {
        int rc=cubee_source_activate(s->source);
        if (rc) return rc;
        s->preview=true;
        idr=false;
    }
    const struct cubee_frame *frame=NULL;
    int rc=cubee_source_next(s->source,idr,&frame);
    if (!rc && frame) {
        cubee_room_preview_frame(room,frame);
        cubee_source_release(s->source);
    }
    return rc;
}

// cubee_live_start 在访问副路前复核授权。准备期间读线程会持续排空编码器。
// 建轨须使用实际关键帧的尺寸、编码参数和时钟，禁止从请求档位猜测。
int cubee_live_start(struct cubee_live **out, const struct cubee_admission *auth,
                     const struct cubee_view_options *o,uint8_t kind,const char *session)
{
    if (!out || *out || !auth || !session || strlen(session)>512) return -EINVAL;
    // 从接单到工作者开始之间，令牌可能已到期。
    // 连接媒体之前再检查一次。
    int rc = cubee_rtc_validate(auth->url,auth->token,auth->expires,auth->ca);
    if (rc) return rc;
    // 独立的 activeUntil 限制观看生命周期。
    // 它可能早于入房凭据的过期时间。
    time_t now = time(NULL);
    if (now < 0 || (auth->active_until && auth->active_until <= now)) return -EACCES;
    struct cubee_live *s = calloc(1,sizeof(*s));
    if (!s) return -ENOMEM;
    const struct cubee_frame *initial = NULL;
    // 观看线程持有新会话所有资源。
    // 失败路径也使用正常停止函数，避免遗漏部分取得的租约。
    s->options=o;
    s->kind=kind;
    // 只在本次授权有效且已进入观看线程后预连。取流不等待 DNS、TLS 和 WSS。
    struct cubee_dial *dial=cubee_room_dial(auth);
    unsigned caps=0;
    if (o->capture) {
        // 拿到观看租约之后才能检查当前主路配置。
        // 其他录像线程可能已经先于观看启动了媒体服务。
        rc=cubee_capture_acquire(o->capture,CUBEE_VIEWER);
        s->acquired=!rc;
        if (!rc) rc=cubee_capture_format(o->capture,&s->format);
        // 缺少音频端点时仍允许真实视频，能力回复明确不可用。
        if (!rc && cubee_sound_capabilities(o->capture,&caps)) caps=0;
    }
    enum cubee_live_quality q=o->quality ? o->quality : CUBEE_LIVE_STANDARD;
    struct cubee_capture_frame copy={0};
    // 检测开启时优先复用真实的 H.265 主路，不为缺少 HEVC 能力的终端增加大尺寸副路。
    // 该策略只影响起播，用户通过控制消息选择新档位后仍按显式请求执行。
    if (q==CUBEE_LIVE_UHD && (kind!=CUBEE_FRAME_H265 || !o->capture ||
        s->format.kind!=CUBEE_FRAME_H265 || s->format.width!=2560 || s->format.height!=1440))
        q=CUBEE_LIVE_STANDARD;
    if (!rc) rc=cubee_choose_source(s,q,&initial,&copy);
    // 激活后队列会重新使用原首帧槽，先复制发布和质量报告需要的帧头。
    struct cubee_frame header={0};
    if (!rc && s->source && initial) {
        header=*initial;
        initial=&header;
        cubee_dial_preview(dial,s,cubee_live_preview);
    }
    // 无论取流成败都收回信令线程；没有真实恢复帧时不声明轨道。
    bool audio=o->capture ? (caps&1)!=0 : o->audio;
    if (!rc) s->race=cubee_race_start(dial,initial,audio);
    if (s->race) {
        s->caps=caps;
        strcpy(s->session,session);
    } else rc=cubee_room_finish(&s->room,auth,initial,audio,dial,rc);
    if (!rc) rc=cubee_activate(s,q,initial);
    if (!rc && s->room && o->capture) rc=cubee_voice_open(&s->voice,o->capture,s->room,o->device,session,caps);
    free((void *)copy.frame.payload);
    if (rc) {
        // 没有成功移交的资源也必须回收。
        // 清理未完成时保留句柄，禁止开始第二次观看。
        if (cubee_live_stop(&s) && s) *out = s;
        return rc;
    }
    *out = s;
    return 0;
}

// SFU 失败仅撤销依赖它的语音和控制；视频直连只服从平台租约。
static int cubee_live_transport_lost(struct cubee_live *s,int error)
{
    if (!s->race || !s->room) return error;
    int closed=cubee_voice_close(&s->voice);
    if (closed) return closed;
    s->quality.sid=NULL;
    return cubee_race_lost(s->race,&s->room,error);
}

bool cubee_live_pending(struct cubee_live *s)
{
    return s && cubee_race_pending(s->race);
}

// cubee_live_step 每轮给信令和视频各一次处理机会。
// 信令接收会复查观看时限，退出后不能再提交媒体。
int cubee_live_step(struct cubee_live *s, bool *published)
{
    if (!s || !published) return -EINVAL;
    *published = false;
    // 信令服务限定本轮等待，防止视频长时间积压。
    // 调用返回时已经更新心跳和远端关键帧请求。
    bool had_room=s->room!=NULL;
    int rc=s->race ? cubee_race_step(s->race,&s->room) : 0;
    if (rc) return rc;
    bool attached=!had_room && s->room;
    if (attached) {
        s->quality.sid=cubee_room_video_sid(s->room);
        if (s->options->capture)
            rc=cubee_voice_open(&s->voice,s->options->capture,s->room,s->options->device,s->session,s->caps);
    }
    if (!rc && s->room) rc=cubee_room_service_live(s->room,5);
    // 区分信令关闭和编码源关闭。只记录阶段、规格与错误码，避免泄露入房信息。
    if (rc) {
        fprintf(stderr,"live signaling ended rc=%d\n",rc);
        return cubee_live_transport_lost(s,rc);
    }
    const struct cubee_frame *frame = NULL;
    // 无帧是正常的调度结果，不能据此回报发布成功。
    // 先处理到达的控制命令，再选择该轮要读取的编码源。
    // 画质切换可以在同一轮改变 source。
    if (s->voice) {
        rc=cubee_voice_service(s->voice,&s->quality,cubee_change_quality,s);
        // 数据通道失败也会结束观看，须和上一条已经送达的切档回执区分。
        if (rc) {
            fprintf(stderr,"live control ended rc=%d\n",rc);
            return cubee_live_transport_lost(s,rc);
        }
    }
    struct cubee_capture_frame copy={0};
    bool idr=cubee_room_idr(s->room);
    idr=cubee_race_idr(s->race) || idr || attached;
    if (s->source) {
        // 并行协商时房间可能晚于编码器激活，直连提交与回退也会改变视频路径。
        cubee_source_tcp_relay(s->source,cubee_room_tcp_video(s->room,s->race));
        rc=cubee_source_next(s->source,idr,&frame);
    } else {
        if (idr) cubee_capture_idr(s->options->capture);
        rc=cubee_capture_view(s->options->capture,&copy,1);
        // 一毫秒内没有主码流属于正常情况。
        // 只有采集读线程自身报告的长超时才表示断流。
        if (rc==-ETIMEDOUT) return 0;
        frame=&copy.frame;
    }
    // 无新帧时不输出日志。取流失败仅登记当前档位，不记录用户媒体。
    if (rc) fprintf(stderr,"live capture ended width=%u rc=%d\n",s->quality.width,rc);
    if (rc || !frame) return rc;
    // SDK 只同步借用本帧。即使发送失败也要归还本地槽位。
    // 切换编码器时采集时钟可能从头开始，保持同一轨道的 RTP 时间单调。
    struct cubee_frame current=*frame;
    // 本地时钟允许重新起算。
    // 对远端同一条轨道仍需保留单调递增的时间间隔。
    if (current.timestamp_us+s->offset<=s->last_pts)
        s->offset=s->last_pts+current.duration_us-current.timestamp_us;
    current.timestamp_us+=s->offset;
    if (s->race) rc=cubee_race_frame(s->race,s->room,&current,published);
    else {
        rc=cubee_room_frame(s->room,&current);
        *published=!rc;
    }
    if ((current.flags && s->last_pts==0) || rc)
        fprintf(stderr,"live frame width=%u height=%u bytes=%zu published=%d\n",
                current.width,current.height,(size_t)current.payload_size,rc);
    if (!rc) s->last_pts=current.timestamp_us;
    free((void *)copy.frame.payload);
    if (s->source) cubee_source_release(s->source);
    return rc ? cubee_live_transport_lost(s,rc) : 0;
}

// cubee_live_room 供同一个工作者投递授权音频和控制数据。
// 任何借用都在本次观看退出时结束。
struct cubee_room *cubee_live_room(struct cubee_live *s)
{
    return s ? s->room : NULL;
}
