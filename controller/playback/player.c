// 控制和读帧由观看工作者串行调度，网络回调不接触文件系统。
// 每次切换先关闭当前读取者，所有读取都限制为一个片段内的一帧。
#define _POSIX_C_SOURCE 200809L
#include "player.h"
#include <errno.h>
#include <stdio.h>

// 调用者根据用途选择墙钟或单调时钟。
// 统一为微秒后再进行跨帧运算。
int64_t cubee_play_time(clockid_t clock)
{
    struct timespec ts;
    if (clock_gettime(clock,&ts)) return -1;
    return (int64_t)ts.tv_sec*1000000+ts.tv_nsec/1000;
}

// 终结当前读取。重新开窗前不能继续持有借用帧或上一个音频进程。
// 关闭顺序先音频后视频。
// 清理失败需由控制层阻止下一次读者切换。
int cubee_release_reader(struct cubee_player *p)
{
    cubee_decoder_stop(&p->audio);
    // 暂停后重复关闭不会调用无效句柄。
    // 始终将关闭结果沿真实业务路径返回。
    int rc=p->reader ? cubee_recording_close_playback(p->reader) : 0;
    p->reader=NULL;
    p->frame=(struct cubee_playback_frame){0};
    // 旧的间隙判断只能在同一窗口内使用。
    // 重新定位后不得拿上次位置判定为丢帧。
    p->first_at=0;
    p->previous_end=0;
    p->need_key=false;
    return rc;
}

// 从实际发送进度推进单调时钟，不使用 UTC 或文件的原始时戳作为 RTP 时间。
// 收到丢包恢复请求后暂停提交非关键帧，直到下一次可独立解码的 IDR。
// 视频头在栈上复制，载荷仍属于当前读取者。
// 只修改发送时钟，不回写文件中的采集时间。
const char *cubee_write_frame(struct cubee_player *p)
{
    struct cubee_frame f=p->frame.frame;
    // 当前帧同步携带的一批 AAC 必须在重新读取之前解码。
    // 解码失败不能继续宣称音画完整。
    if (cubee_decode_aac(p)) return "MEDIA_CORRUPT";
    // 回放不能命令离线文件插入关键帧。
    // 收到 PLI 后跳过增量图像直到恢复点。
    // 恢复前仍保留媒体的原始播放节拍。
    if (cubee_room_idr(p->room)) p->need_key=true;
    if (f.flags==CUBEE_FRAME_FLAG_KEYFRAME) p->need_key=false;
    // 上报给观看者的位置必须是实际提交的样本。
    // 不能在等待恢复点时上报未播放内容。
    if (!p->need_key) {
        f.timestamp_us=p->pts;
        if (cubee_room_frame(p->room,&f)) return "INTERNAL_ERROR";
        p->position=p->frame.at_us;
    }
    // 按帧时长推进计划发送时间。
    // 将处理耗时计入时间线会造成长时间播放变慢。
    p->deadline+=f.duration_us;
    p->pts+=f.duration_us;
    p->previous_end=p->frame.at_us+f.duration_us;
    p->info.range=p->frame.range;
    return NULL;
}

// 正常结束、跳过间隙和读取失败必须区分。
// 结束位置使用上一帧的排他终点，不能跳到尚未播放的下一段。
// 正常结束保留最后一次播放位置。
// 错误终止不能把未提交的样本算入进度。
static int cubee_end(struct cubee_player *p,const char *reason,const char *error)
{
    if (reason) p->position=p->previous_end;
    int rc=cubee_release_reader(p);
    int stopped=cubee_room_pause(p->room);
    if (!rc) rc=stopped;
    if (rc) error="CLEANUP_TIMEOUT";
    p->phase=error ? "error":"ended";
    p->reason=reason;
    p->error=error;
    // 清理出错仍尝试向当前观看者说明。
    // 返回值优先保留本地回收故障。
    int sent=cubee_play_emit(p,"playback.state",NULL,NULL,false,NULL);
    return rc ? rc : sent;
}

// 每轮先发送到期音频包，再读取至多一帧视频，确保心跳和控制有处理机会。
// 录像报告按毫秒合并，微秒换算抖动不能造成虚假间隙。
// 空闲和暂停阶段不执行文件读取。
// 工作线程可以继续处理控制信令和保活。
int cubee_play_tick(struct cubee_player *p)
{
    // 取消只撤销了上一代的发送权限。旧 I/O 真正结束前不允许启动第二个读者。
    if (p->job || p->pending.action) return cubee_prepare_next(p);
    if (!p->reader) return 0;
    int64_t now=cubee_play_time(CLOCK_MONOTONIC);
    // SFU 转发首帧时浏览器可能尚未订阅。实板首次 PLI 约在提交后 200 ms 到达。
    // 最多保留 250 ms 的读者借用期，不复制整帧，也不阻塞控制消息和撤销。
    if (p->first_at>0) {
        int64_t elapsed=now-p->first_at;
        bool resend=cubee_room_idr(p->room);
        if (!resend && elapsed<250000) return 0;
        p->first_at=0;
        // 读取游标仍在首帧，未向对端发送后继图像。重复恢复点不破坏参考链。
        // 下一帧和首批音频同步后移，避免重复解码 AAC 或追赶旧发送期限。
        struct cubee_frame first=p->frame.frame;
        int64_t shift=now+first.duration_us-p->deadline;
        if (resend && shift<(int64_t)first.duration_us) shift=first.duration_us;
        if (shift>0) {
            p->deadline+=shift;
            p->pts+=shift;
        }
        if (resend) {
            first.timestamp_us=p->pts-first.duration_us;
            if (cubee_room_frame(p->room,&first)) return cubee_end(p,NULL,"INTERNAL_ERROR");
        }
    }
    // 及时处理视频间隙中到期的音频。
    // 静音模式的音频队列始终为空。
    if (cubee_play_opus(p,now)) return cubee_end(p,NULL,"INTERNAL_ERROR");
    if (now<p->deadline) return 0;
    const char *code=cubee_recording_next(p->reader,&p->frame);
    // 文件结束和用户授权窗口截止分别报告。
    // 客户端可以据此区分是否需要请求下一段录像。
    if (code && !strcmp(code,"EOF"))
        return cubee_end(p,p->previous_end>=p->info.end_us ? "window_end":"eof",NULL);
    if (code) return cubee_end(p,NULL,code);
    // 首尾相差不足一毫秒时视为时间精度误差。
    // 只有更大的间隙才触发业务策略。
    if (p->frame.at_us-p->previous_end>=1000) {
        // 明确要求遇到间隙即停时保留下一个候选位置。
        // 后续是否跳转由播放端决定。
        if (p->selection.stop_gap) {
            p->next=p->frame.at_us;
            return cubee_end(p,"gap",NULL);
        }
        cubee_decoder_stop(&p->audio);
        // 跳过未录制的时间不插入伪造媒体。
        // 先告知间隙，再交付新覆盖段的恢复帧。
        int rc=cubee_play_emit(p,"playback.discontinuity",NULL,NULL,false,NULL);
        if (rc) return rc;
    }
    // 保存上一个已报告的覆盖区间。
    // 只在真正跨越覆盖边界时主动通知完整状态。
    struct cubee_recording_range range=p->info.range;
    code=cubee_write_frame(p);
    if (code) return cubee_end(p,NULL,code);
    if (range.start_us!=p->info.range.start_us || range.end_us!=p->info.range.end_us)
        return cubee_play_emit(p,"playback.state",NULL,NULL,false,NULL);
    // 进度只按秒更新。
    // 避免让每帧通知占满可靠控制队列。
    if (now-p->progress>=1000000) {
        p->progress=now;
        return cubee_play_emit(p,"playback.progress",NULL,NULL,false,NULL);
    }
    return 0;
}

// 已入房后向平台报告准备完成，随后等待授权观看者入场。
// 只有来自该观看者的有效控制才能刷新 30 秒保活期限。
// 会话只有一个工作者拥有设备的房间资源。
// 主控通过原子标志关联准备完成与取消状态。
int cubee_playback_run(const struct cubee_admission *auth,const struct cubee_playback_scope *scope,
                       const struct cubee_storage_options *storage,const char *device,const char *executable,
                       atomic_bool *prepared,const atomic_bool *cancel)
{
    if (!auth || !scope || !storage || !device || !prepared || !cancel) return -EINVAL;
    // 回执窗口和读取状态按实际观看周期分配。
    // 没有活动回放时不占用常驻工作集。
    struct cubee_player *p=calloc(1,sizeof(*p));
    if (!p) return -ENOMEM;
    p->scope=scope;
    p->cancel=cancel;
    p->storage=storage;
    p->device=device;
    p->session=auth->session;
    p->executable=executable;
    p->phase="idle";
    p->pts=1;
    // 初始阶段没有可用的真实视频格式。
    // 先建立纯数据连接，不能凭默认编码发布空轨。
    int rc=cubee_room_open(&p->room,auth,NULL,false);
    fprintf(stderr,"playback joined result=%d initial=%d\n",rc,*scope->id!=0);
    if (!rc) atomic_store(prepared,true);
    int64_t until=cubee_play_time(CLOCK_MONOTONIC)+30000000;
    // 观看者可能晚于设备抵达房间。
    // 等待期间仍处理授权到期和断线通知。
    while (!rc && !atomic_load(cancel) && !cubee_room_present(p->room,scope->viewer)) {
        if (cubee_play_time(CLOCK_MONOTONIC)>=until) { rc=-ETIMEDOUT; break; }
        rc=cubee_room_service(p->room,50);
    }
    fprintf(stderr,"playback viewer ready=%d result=%d\n",cubee_room_present(p->room,scope->viewer),rc);
    // JOINED 只表示对端登记过身份，浏览器可能尚未完成首次 ICE。
    // 只有平台已指定首片时才短暂等待 ACTIVE，防止过早发布真实媒体。
    // 预热会话先限制订阅者，再处理查询，不让首个控制请求卡在等待循环里。
    int64_t start=cubee_play_time(CLOCK_MONOTONIC);
    while (!rc && !atomic_load(cancel) && *scope->id && !cubee_room_active(p->room,scope->viewer) &&
           cubee_play_time(CLOCK_MONOTONIC)-start<1000000)
        rc=cubee_room_service(p->room,25);
    bool active=cubee_room_active(p->room,scope->viewer);
    fprintf(stderr,"playback viewer active=%d result=%d\n",active,rc);
    if (!rc && !atomic_load(cancel)) rc=cubee_room_restrict(p->room,scope->viewer);
    p->heartbeat=cubee_play_time(CLOCK_MONOTONIC);
    // SCTP 可靠交付只覆盖设备至 SFU 这一段。
    // 浏览器上行能发 state.get 时，房间名册和下行数据可能尚未同步。
    // 即使设备已经看见 ACTIVE，观看端也可能尚未收到发布者的身份更新。
    // 对预热空窗口保留补发机会，首次选片后立即停止这项补偿。
    bool prewarm=!*scope->id;
    int64_t retry_at=p->heartbeat+500000;
    unsigned retries=0;
    if (!rc && !atomic_load(cancel)) {
        // 初始选择来自平台已绑定的会话。
        // 普通空窗口只向观看者发送能力，不读取卡片。
        if (*scope->id) {
            struct cubee_selection target={.play=true,.at=scope->at_us};
            strcpy(target.id,scope->id);
            rc=cubee_play_select(p,"playback.open",NULL,NULL,target);
        } else rc=cubee_play_emit(p,"playback.state",NULL,NULL,true,NULL);
    }
    while (!rc && !atomic_load(cancel)) {
        // 心跳以单调时钟检查。
        // 除了合法请求外，不用其他数据包刷新会话时限。
        if (cubee_play_time(CLOCK_MONOTONIC)-p->heartbeat>30000000) { rc=-ETIMEDOUT; break; }
        // 有录像时采用较短的等待，以便调度二十毫秒音频。
        // 空闲状态降低主动唤醒频率。
        rc=cubee_room_service(p->room,(p->reader || p->pending.action) ? 5 : 30);
        if (!rc && !cubee_room_present(p->room,scope->viewer)) rc=-ENOTCONN;
        if (!rc) rc=cubee_play_control(p);
        if (!rc && !atomic_load(cancel)) rc=cubee_play_tick(p);
        // 只补发当前事实，不重复准备或定位动作，避免多次打开同一录像。
        if (!rc && !atomic_load(cancel) && retries<4 && (!p->watermark || (prewarm && !p->generation))) {
            // 名册转为 ACTIVE 时优先补发，不额外增加次数。
            // 没有 ACTIVE 更新的服务端仍沿用原有退避与总预算。
            bool became_active=!active && cubee_room_active(p->room,scope->viewer);
            if (became_active || cubee_play_time(CLOCK_MONOTONIC)>=retry_at) {
                if (became_active) active=true;
                rc=cubee_play_emit(p,"playback.state",NULL,NULL,true,NULL);
                retry_at=cubee_play_time(CLOCK_MONOTONIC)+(1000000LL<<retries++);
            }
        }
    }
    fprintf(stderr,"playback exit result=%d phase=%s cancelled=%d\n",rc,p->phase,(int)atomic_load(cancel));
    // 结束时先回收读取者和转码进程。
    // 网络连接关闭后才释放回执字节和会话快照。
    int closed=cubee_release_reader(p);
    int left=cubee_room_close(&p->room);
    // 断房后仍需等待不可抢占的文件操作退出，观看槽在完成回收前保持占用。
    int pending=cubee_prepare_close(p);
    if (!closed) closed=pending;
    for (unsigned i=0;i<62;++i) free(p->cache[i].wire);
    free(p);
    return rc ? rc : closed ? closed : left;
}
