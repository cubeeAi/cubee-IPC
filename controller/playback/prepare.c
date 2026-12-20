// 回放控制与阻塞读卡分离。每次观看只有一个文件任务和一个待处理目标。
// 会话线程独占房间、状态及 ACK 缓存，文件线程只访问已经复制的选择。
#define _POSIX_C_SOURCE 200809L
#include "player.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>

// 对于不可中断的底层读卡，取消只撤销发布权，不抢占文件句柄。
// 缓冲区和句柄在 join 后一起转交，调用者必须最终关闭任务返回的读者。
struct cubee_prepare_job {
    // 线程号仅用于一次性等待退出。
    // 不能通过取消线程强行中断存储层内部的锁与清理。
    pthread_t thread;
    // done 由文件线程发布，revoked 由控制线程设置。
    // 后者使已作废的打开操作无需再发起一次首帧读取。
    atomic_bool done,revoked;
    // 目录配置由外层持有，整个观看槽退出后才能释放。
    const struct cubee_storage_options *storage;
    // 此副本拥有完整录像编号，不借用解析文档的字符串。
    // generation 与目标同时确定，此后不随用户拖动改变。
    struct cubee_selection target;
    uint64_t generation;
    // 以下结果只在文件线程退出后读取。
    // 帧的音视频负载借用自 reader，不能独立释放。
    struct cubee_playback_reader *reader;
    struct cubee_playback_info info;
    struct cubee_playback_frame first;
    // 存储接口返回静态错误码。
    // 成功时为空，仍需通过代次和期限检查。
    const char *code;
};

// 只有从存储层取得正式读者后才允许访问首个恢复点。
// 若音轨缺失，保留已验证的文件事实供界面显示。
static void *cubee_open_reader(void *arg)
{
    struct cubee_prepare_job *j=arg;
    const struct cubee_selection *s=&j->target;
    // 打开动作包含索引校验和关键帧定位。
    // 两者耗时随卡片状态变化，不能占住控制通道。
    j->code=cubee_recording_open_playback(j->storage,s->id,s->at,s->end,&j->reader,&j->info);
    if (!j->code && !atomic_load(&j->revoked)) {
        // 静音请求可直接使用纯视频录像。
        // 显式要求声音时不可静默降级。
        if (s->audio && !j->info.has_audio) j->code="NO_AUDIO_TRACK";
        else j->code=cubee_recording_next(j->reader,&j->first);
    }
    // 发布结果后不再引用任务内存。控制线程还必须 join 才能交接句柄。
    atomic_store(&j->done,true);
    return NULL;
}

// 服务退出时不派生新任务。即使操作已过期，资源仍必须真实收回。
// 开始过的每个文件线程都只有一个 join 调用者。
int cubee_prepare_close(struct cubee_player *p)
{
    struct cubee_prepare_job *j=p->job;
    if (!j) return 0;
    atomic_store(&j->revoked,true);
    // 即使 done 尚未置位也必须等待，目录配置只保证在会话存活期间有效。
    // 这里属于最终清理，不处在网络回调内。
    int err=pthread_join(j->thread,NULL);
    if (err) return -err;
    int closed=j->reader ? cubee_recording_close_playback(j->reader) : 0;
    free(j);
    p->job=NULL;
    return closed;
}

// 只接收通过协议层授权、有效期、重放和前一代校验的请求。
// 不保留传入的 JSON 字符串引用，旧请求的 ID 保存在不可淘汰的 ACCEPTED 缓存里。
int cubee_play_select(struct cubee_player *p,const char *kind,const char *id,
                      struct cubee_saved *save,struct cubee_selection target)
{
    // 把外部名称转为本地状态机动作。
    // 未知命令不会撤销正在准备的读者。
    enum cubee_play_action action;
    if (!strcmp(kind,"playback.open")) action=CUBEE_PLAY_OPEN;
    else if (!strcmp(kind,"playback.seek")) action=CUBEE_PLAY_SEEK;
    else if (!strcmp(kind,"playback.pause")) action=CUBEE_PLAY_PAUSE;
    else if (!strcmp(kind,"playback.resume")) action=CUBEE_PLAY_RESUME;
    else if (!strcmp(kind,"playback.stop")) action=CUBEE_PLAY_STOP;
    else return -EINVAL;
    // 接受新意图即撤销原代次的发布权限。准备状态不会输出旧轨道 SID。
    // 旧任务可能仍在运行，但它的结果已经失去提交资格。
    if (p->job) atomic_store(&p->job->revoked,true);
    struct cubee_saved *old=p->pending.reply;
    // 从接单时开始计时，等待上一个文件句柄也计入用户可见延迟。
    // 不能在慢卡返回后再重新获得完整预算。
    p->pending=(struct cubee_pending){.action=action,.reply=save,
        .until=cubee_play_time(CLOCK_MONOTONIC)+5000000};
    ++p->generation;
    // 外层 ACK 关联接单时的代次，内层快照总是反映当前选择。
    // 初始选择只有快照，不需要保存历史回执。
    if (save) save->generation=p->generation;
    p->selection=target;
    p->phase="preparing";
    // 结束原因和间隙起点都只属于刚刚离开的窗口。
    // 旧错误不能随新操作的准备通知一起发出。
    p->reason=p->error=NULL;
    p->next=0;
    // 打开新片之前不得回显旧文件的播放位置和音轨。
    // 拖动时保留先前已确认的窗口，仅变更本次请求位置。
    if (action==CUBEE_PLAY_OPEN || action==CUBEE_PLAY_STOP) {
        p->info=(struct cubee_playback_info){0};
        p->known=false;
        p->position=0;
        p->requested=target.at;
    } else if (action==CUBEE_PLAY_SEEK) p->requested=target.at;
    // 原未决请求先收到唯一终态，随后新请求收到 ACCEPTED 和准备快照。
    // 既已完成的请求不会留在 pending 中，初始选片也没有对应业务请求号。
    int rc=old ? cubee_play_emit(p,"ack",old->id,"SUPERSEDED",false,old) : 0;
    if (!rc && id) rc=cubee_play_emit(p,"ack",id,"ACCEPTED",false,save);
    if (!rc) rc=cubee_play_emit(p,"playback.state",NULL,NULL,!id,NULL);
    return rc;
}

// 这里是当前一代唯一的完成入口。先移走等待项再发送最终结果。
// 发生清理故障时不能允许下一次操作继续复用未知状态的媒体。
static int cubee_finish_action(struct cubee_player *p,const char *code)
{
    struct cubee_saved *reply=p->pending.reply;
    // 保留回执指针直到编码完成。
    // 对应的缓存项在最终编码成功后才可按过期规则淘汰。
    p->pending=(struct cubee_pending){0};
    // 定位失败仍可重试其他录像。
    // 清理失败意味着本次会话无法确保单读者约束。
    bool closing=code && !strcmp(code,"CLEANUP_TIMEOUT");
    if (code) {
        p->phase=closing ? "closing" : "error";
        p->error=code;
    }
    int rc=reply ? cubee_play_emit(p,"ack",reply->id,code ? code : "COMPLETED",false,reply) : 0;
    if (!rc) rc=cubee_play_emit(p,"playback.state",NULL,NULL,false,NULL);
    // 尝试最后一次状态通知后，让主循环统一断开连接。
    // 传输错误不能掩盖更早的清理故障。
    return closing ? -EIO : rc;
}

// 尚未交付首帧的操作可以被下一代取代。
// 建轨期间新到的请求先经过原授权和缓存检查，再决定哪一代可以发布。
static int cubee_ready(struct cubee_player *p,const char *code)
{
    struct cubee_selection *s=&p->selection;
    if (!code && s->play) {
        uint64_t generation=p->generation;
        // 只有真正需要播放时才建轨。
        // 视频编码取自实际恢复帧，音频由当前请求决定。
        int track=cubee_room_tracks(p->room,&p->frame.frame,s->audio);
        fprintf(stderr,"playback publish tracks result=%d audio=%d\n",track,s->audio);
        if (track) code="INTERNAL_ERROR";
        else {
            // 信令等待不会阻塞底层控制入队。过期的轨道在下一次推进时释放。
            // 失败或取消时由观看槽统一回收，不允许写入旧代首帧。
            if (atomic_load(p->cancel) || !cubee_room_present(p->room,p->scope->viewer))
                return -ECANCELED;
            // 状态查询和重放不会推进 generation。
            // 通过授权的新选择则接管清理责任，不得在这里终结新请求。
            int rc=cubee_play_control(p);
            if (rc || generation!=p->generation) return rc;
            // 首次发送按当前单调时间起步，避免把读卡耗时补成突发流量。
            // 建轨超时的请求没有发布权。
            p->deadline=cubee_play_time(CLOCK_MONOTONIC);
            if (p->deadline>=p->pending.until) code="PREPARE_TIMEOUT";
            else {
                p->phase="playing";
                code=cubee_write_frame(p);
                // 仅首个播放窗口等待新订阅者，不给拖动或恢复播放增加延迟。
                // 状态与终态回执仍在首帧提交后立即返回。
                if (!code && p->generation==1 && p->frame.frame.flags==CUBEE_FRAME_FLAG_KEYFRAME)
                    p->first_at=cubee_play_time(CLOCK_MONOTONIC);
            }
        }
    } else if (!code) p->phase="paused";
    // 暂停定位无需持有卡片文件。失败后还需撤销已成功建立的轨道。
    if ((code || !s->play) && cubee_release_reader(p)) code="CLEANUP_TIMEOUT";
    if (code && cubee_room_pause(p->room)) code="CLEANUP_TIMEOUT";
    return cubee_finish_action(p,code);
}

// 接回完整的文件结果。旧代即使成功也只能释放，不能更新当前窗口事实。
// 先判断是否仍为最新一代，避免迟到的 EOF 或索引异常覆盖新选择。
static int cubee_collect(struct cubee_player *p)
{
    struct cubee_prepare_job *j=p->job;
    int err=pthread_join(j->thread,NULL);
    if (err) return -err;
    p->job=NULL;
    // 即使代次一致，也可能已经回复准备超时。
    // 此时 pending 已清空，迟到的任务不能重启播放。
    bool current=p->pending.action && p->generation==j->generation;
    const char *code=j->code;
    if (current && j->reader) {
        // 仅接收有效代次的句柄，下一次读取之前首帧载荷保持可用。
        p->reader=j->reader;
        // 将任务内的句柄清空，后面的统一清理仅关闭未转交的对象。
        // 第一帧引用的缓冲区由转交后的读者继续持有。
        j->reader=NULL;
        p->frame=j->first;
        p->info=j->info;
        p->known=true;
    }
    int closed=j->reader ? cubee_recording_close_playback(j->reader) : 0;
    free(j);
    // 迟到结果本身可忽略，释放资源的错误不能忽略。
    // 新目标需要确定旧文件确已归还才能开始。
    if (closed) return cubee_finish_action(p,"CLEANUP_TIMEOUT");
    if (!current) return 0;
    if (code) {
        // 暂停后恢复不能依赖已经被循环删除的缓存。
        if (!strcmp(code,"RECORDING_NOT_FOUND") && p->pending.action!=CUBEE_PLAY_OPEN)
            code="RECORDING_REMOVED";
        else if (!strcmp(code,"EOF")) code="RECORDING_NOT_FOUND";
    } else {
        // 实际恢复点可能早于请求时间，窗口终点由真实覆盖范围确定。
        p->position=p->info.position_us;
        p->selection.end=p->info.end_us;
    }
    return cubee_ready(p,code);
}

// 每轮先判断准备期限，再接回文件结果或启动唯一的最新目标。
// 在信令工作者里不等待仍在阻塞中的文件线程。
int cubee_prepare_next(struct cubee_player *p)
{
    struct cubee_pending *next=&p->pending;
    if (next->action && cubee_play_time(CLOCK_MONOTONIC)>=next->until) {
        // 等待旧读者释放超时必须结束会话，当前操作自身超时则保留查询能力。
        bool stale=p->job && p->job->generation!=p->generation;
        if (p->job) atomic_store(&p->job->revoked,true);
        else {
            // 新意图可能在上一代仍持有播放器时就已耗尽期限。
            // 清除旧句柄，以免下一轮恢复发送先前录像。
            int stopped=cubee_room_pause(p->room);
            if (cubee_release_reader(p) || stopped) stale=true;
        }
        return cubee_finish_action(p,stale ? "CLEANUP_TIMEOUT" : "PREPARE_TIMEOUT");
    }
    if (p->job) {
        // 当前轮次只检查一次完成标记。
        // 下一轮由房间服务继续等待消息，避免无界自旋。
        if (!atomic_load(&p->job->done)) return 0;
        return cubee_collect(p);
    }
    // 上一代完成播放后只留下读取者和音视频资源，先撤销再启动下一代。
    // 即使远端没能确认撤销，也要归还本地文件。
    int stopped=cubee_room_pause(p->room);
    if (cubee_release_reader(p) || stopped) return cubee_finish_action(p,"CLEANUP_TIMEOUT");
    // 暂停保留选择和最近一次有效位置，停止回到空闲状态。
    // 二者都无需为已经取消的中间目标打开文件。
    if (next->action==CUBEE_PLAY_STOP || next->action==CUBEE_PLAY_PAUSE) {
        p->phase=next->action==CUBEE_PLAY_STOP ? "idle" : "paused";
        return cubee_finish_action(p,NULL);
    }
    // 文件线程只持有私有目标副本，不会借用下一条命令可能改写的字段。
    struct cubee_prepare_job *j=calloc(1,sizeof(*j));
    if (!j) return cubee_finish_action(p,"INTERNAL_ERROR");
    j->target=p->selection;
    j->storage=p->storage;
    j->generation=p->generation;
    atomic_init(&j->done,false);
    atomic_init(&j->revoked,false);
    // 只有创建成功才将任务登记到会话里。
    // 创建失败时没有可等待的线程，直接归还任务内存。
    int err=pthread_create(&j->thread,NULL,cubee_open_reader,j);
    if (err) {
        free(j);
        return cubee_finish_action(p,"INTERNAL_ERROR");
    }
    p->job=j;
    return 0;
}
