// 独立于 MQTT 套接字的观看生命周期。持久接单、实际首帧和完全停止分别产生状态变化。
// 调用端每次只在一个控制线程上操作 slot。RTC 工作者不碰日志、不持有 MQTT 消息。
#define _POSIX_C_SOURCE 200809L
#include "cubee_view.h"
#include "cubee_live.h"
#include "cubee_admission.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

// 与原控制器一致，同一会话最多各保留八个等待启动和停止的请求。
// 两组分别计数，避免启动重试耗尽终止会话所需的位置。
struct cubee_view {
    // 选项在接单时复制。
    // 字符串和服务上下文仍由应用持有，直到槽位归还。
    struct cubee_view_options options;
    // 只记录参与本次操作的 reqId，不保存历史请求正文。
    // 重投由控制日志先行过滤。
    char session[129], starts[8][257], stops[8][257];
    unsigned starting, stopping;
    // 仅控制线程维护工作者是否已经创建以及是否已经对外报告首帧。
    bool running, prepared, playback;
    struct cubee_playback_scope scope;
    pthread_t thread;
    // 创建成功后，凭据所有权随线程转移。
    // 线程退出并完成 join 之后控制侧才能检查剩余对象。
    // 即使创建中途失败，媒体服务仍有可能返回待清理句柄。
    // 只有在工作者退出后控制线程才能接手清理。
    struct cubee_watch *watch;
    struct cubee_live *live;
    // 清理错误与发布错误分别维护。
    // 停止命令的结果取决于资源释放能否完成。
    int error, cleanup;
    // 首帧、撤销和退出分别同步。停止中的晚到首帧不得改变命令结果。
    atomic_bool first, cancel, ended;
    // 控制线程请求暂停，观看线程独占房间并在资源全部归还后响应。
    atomic_bool hold, paused;
};

// cubee_view_cancel 仅通知工作者，不在控制线程直接销毁连接。
// 允许失联和主动关播同时发生。
bool cubee_view_playback(struct cubee_view *v)
{
    return v && v->playback;
}

// 只设置停止标志，由持有媒体资源的线程执行退出清理。
void cubee_view_cancel(struct cubee_view *v)
{
    if (v) atomic_store(&v->cancel,true);
}

// 仅实时会话参加隐私切换。恢复指令发出后仍视作占用，不能与关机并行。
bool cubee_view_hold(struct cubee_view *v, bool hold)
{
    if (!v || v->playback) return false;
    atomic_store(&v->hold,hold); // 控制线程只更新意图，不能跨线程操作房间。
    return !hold || !atomic_load(&v->paused); // 短暂恢复期也计为占用。
}

// cubee_view_worker 负责一次发布，任何错误都必须先回收取流和房间。
// 即使首帧发布失败，控制侧也能得到单独的结束通知。
static void *cubee_view_worker(void *arg)
{
    struct cubee_view *v = arg;
    const struct cubee_view_options *o = &v->options;
    // 等待传输确认期间授权可能过期，底层在首次打开副路之前重新检查。
    // 取消后即使后台协商刚刚完成也不允许提交第一帧。
    if (v->playback) {
        // 回放不持有相机租约，即使摄像头关闭也能读取历史录像。
        if (!atomic_load(&v->cancel))
            v->error=cubee_playback_run(&v->watch->auth,&v->scope,o->storage,o->device,
                                        o->executable,&v->first,&v->cancel);
        cubee_watch_release(&v->watch);
        atomic_store(&v->ended,true);
        return NULL;
    }
    if (!atomic_load(&v->cancel))
        v->error = cubee_live_start(&v->live,&v->watch->auth,o,v->watch->kind,v->session);
    // 后续循环只复用已加入的连接，不允许凭旧授权自动重连。
    // 异步 SFU 握手只借用这一次凭据，归还后立即擦除，取消时等待线程回收。
    if (!cubee_live_pending(v->live)) cubee_watch_release(&v->watch);
    while (!v->error && !atomic_load(&v->cancel)) {
        // 暂停后只推进心跳和授权时限。断线、超时或取消不允许自动重连。
        if (atomic_load(&v->hold)) {
            v->error = cubee_live_pause(v->live);
            if (v->error) break;
            // 两次隐私写入可能在一次心跳间隔内交接。
            // 先撤销已暂停状态，再检查新请求。若主线程已经看到旧的暂停确认，
            // 必须留在等待循环，避免在第二份策略尚未提交时重新取得租约。
            do {
                atomic_store(&v->paused,true);
                while (!v->error && atomic_load(&v->hold) && !atomic_load(&v->cancel))
                    v->error = cubee_room_service_live(cubee_live_room(v->live),20);
                atomic_store(&v->paused,false);
            } while (!v->error && atomic_load(&v->hold) && !atomic_load(&v->cancel));
            if (v->error || atomic_load(&v->cancel)) break;
            // 暂停期间若观看授权已撤销，上面的退出路径会直接回收会话。
            v->error = cubee_live_resume(v->live);
            if (v->error) break;
        }
        bool sent = false;
        // 工作线程独占所有信令和视频提交操作。
        // 媒体生产者通过有界队列供帧。
        v->error = cubee_live_step(v->live,&sent);
        if (v->watch && !cubee_live_pending(v->live)) cubee_watch_release(&v->watch);
        if (v->error || atomic_load(&v->cancel)) break;
        // 不能把收到 SDP Answer 当作发布成功。
        // 只有成功交付第一帧之后才允许控制线程提交 DONE。
        if (sent && !atomic_load(&v->first)) atomic_store(&v->first,true);
        // 音频和控制与已建好的视频共用房间。
        // 首帧之前不对外开放数据处理。
        if (o->service && cubee_live_room(v->live) && atomic_load(&v->first))
            v->error = o->service(o->context,cubee_live_room(v->live),sent);
    }
    // 在底层读取线程和所有 WebRTC 回调都停止之后才报告资源释放。
    v->cleanup = cubee_live_stop(&v->live);
    cubee_watch_release(&v->watch);
    // 先完成所有同步清理和结果写入，再发布退出标志。
    atomic_store(&v->ended,true);
    return NULL;
}

// 持久化失败时不能继续 poll 同一命令，也不能将其虚报为成功。
// 退出路径只回收运行资源，已持久化的接单由重启恢复处理。
int cubee_view_discard(struct cubee_view **slot)
{
    if (!slot || !*slot) return 0;
    struct cubee_view *v=*slot;
    cubee_view_cancel(v);
    if (v->running) {
        int err=pthread_join(v->thread,NULL);
        if (err) return -err;
        v->running=false;
    }
    cubee_watch_release(&v->watch);
    int rc=cubee_live_stop(&v->live);
    if (!rc) rc=v->cleanup;
    if (v->live) return rc ? rc : -EIO;
    free(v);
    *slot=NULL;
    return rc;
}

// cubee_accept 将一项请求持久化后加入当前等待组。
// 容量判断先于写入，失败时不改变当前观看。
static int cubee_accept(struct cubee_view *v, struct cubee_journal *j,
                        const struct cubee_command *cmd, bool stop)
{
    // 启动与停止都有独立的请求序列。
    // 并发投递的多个请求可以共享一次硬件动作。
    unsigned *n = stop ? &v->stopping : &v->starting;
    char (*ids)[257] = stop ? v->stops : v->starts;
    // 容量已满时只生成新操作的拒绝结果。
    // 先前已接受请求的执行不受影响。
    if (*n >= 8) return cubee_journal_record(j,cmd,v->session,false,"BUSY");
    int rc = cubee_journal_record(j,cmd,v->session,true,"ACCEPTED");
    if (!rc) {
        // 消息缓冲在本次回调之后可以覆盖，因此等待列表必须保存身份副本。
        memcpy(ids[*n],cmd->id,strlen(cmd->id)+1);
        ++*n;
        // 持久接单失败时不会因发出取消而丢失正在执行的会话。
        if (stop) cubee_view_cancel(v);
    }
    return rc;
}

// cubee_start_view 同会话合并准备请求，不跨会话复用任何凭据。
// 本次已验证的短期凭据只有在新建槽位时才移交，其他路径均由调用者释放。
static int cubee_start_view(struct cubee_view **slot, struct cubee_journal *j,
                            const struct cubee_view_options *o, const struct cubee_command *cmd,
                            struct cubee_watch **watch)
{
    const char *id = (*watch)->session;
    // 退役的会话始终拒绝，即使请求使用新的 reqId 和新凭据。
    if (cubee_session_closed(j,id)) return cubee_journal_record(j,cmd,id,false,"SESSION_ENDED");
    // 开启配置已持久化但实际自检失败时，不能接受新的实时取流请求。
    // 历史录像不依赖摄像头在线。
    if (!(*watch)->playback && (o->camera_unavailable || !cubee_camera_allowed(j)))
        return cubee_journal_record(j,cmd,id,false,"CAMERA_DISABLED");
    struct cubee_view *v = *slot;
    // 忙碌判断同时覆盖外部占用和内部观看。
    // 处于准备中的直播也占用唯一观看槽。
    if (o->busy || (v && strcmp(v->session,id))) return cubee_journal_record(j,cmd,id,false,"BUSY");
    if (v) {
        // 不允许跨用途复用同一会话或用重发命令更换回放目标。
        if (v->playback!=(*watch)->playback || (v->playback &&
            (strcmp(v->scope.id,(*watch)->scope.id) || v->scope.at_us!=(*watch)->scope.at_us ||
             strcmp(v->scope.viewer,(*watch)->scope.viewer) || v->scope.audio!=(*watch)->scope.audio)))
            return cubee_journal_record(j,cmd,id,false,"BAD_PAYLOAD");
        // 不能因再次收到 startLive 就撤销已经接受的停止请求。
        if (atomic_load(&v->cancel) || atomic_load(&v->ended))
            return cubee_journal_record(j,cmd,id,false,"SESSION_ENDED");
        // 已经成功发出首帧时直接返回该请求的终态。
        // 不再分配工作者、不重新订阅副路。
        if (v->prepared) return cubee_journal_record(j,cmd,id,true,"DONE");
        return cubee_accept(v,j,cmd,false);
    }
    // 在申请持久接单前完成本地资源分配。
    // 内存不足不能遗留一个永远无法执行的异步请求。
    v = calloc(1,sizeof(*v));
    if (!v) return -ENOMEM;
    v->options = *o;
    v->playback=(*watch)->playback;
    v->scope=(*watch)->scope;
    memcpy(v->session,id,strlen(id)+1);
    atomic_init(&v->hold,false);
    atomic_init(&v->paused,false);
    atomic_init(&v->cancel,false);
    atomic_init(&v->first,false);
    atomic_init(&v->ended,false);
    // 如果持久化失败，凭据仍属于调用者。
    // 此处只需要归还尚未移交的槽位。
    int rc = cubee_accept(v,j,cmd,false);
    if (rc) {
        free(v);
        return rc;
    }
    // 新的观看仍未接触媒体。发送接单回执期间可由 stopLive 取消。
    v->watch = *watch;
    *watch = NULL;
    *slot = v;
    return 0;
}

// cubee_view_command 不允许把收到的响应或持久会话中的重复命令当作新请求。
// 所有分支都在下一次读取 MQTT 之前结束对消息正文的借用。
int cubee_view_command(struct cubee_view **slot, struct cubee_journal *j,
                        const struct cubee_view_options *o, const struct cubee_message *msg)
{
    // 发布麦克风轨道之前必须有对应的服务函数。
    // 没有音频许可时，视频仍然可以独立工作。
    if (!slot || !j || !o || !o->device || !o->socket_path ||
        (o->audio && !o->service && !o->capture)) return -EINVAL;
    struct cubee_command cmd;
    int rc = cubee_command_read(&cmd,msg);
    if (rc) return rc;
    // 消息类型决定命令的所属模块。
    // 回放等其他业务要交给各自的控制器处理。
    bool stop_play=!strcmp(cmd.kind,"stopPlayback");
    bool stop = !strcmp(cmd.kind,"stopLive") || stop_play;
    if (!stop && strcmp(cmd.kind,"startLive") && strcmp(cmd.kind,"startPlayback")) return -ENOMSG;
    // 重复请求的结果只由原接单记录决定。
    // 缓存命中不会因短期凭据已过期而改变历史事实。
    rc = cubee_journal_replay(j,&cmd);
    if (rc) return rc == 1 ? 0 : rc;
    if (stop) {
        // 停止消息不允许附带可用于新建连接的授权。
        char id[129];
        rc = cubee_stop_decode(id,msg);
        if (rc) return rc == -EPROTO ? cubee_journal_record(j,&cmd,NULL,false,"BAD_PAYLOAD") : rc;
        // 不匹配的停止命令按幂等成功处理。
        // 它不能取消当前正在准备或发布的其他会话。
        if (!*slot || strcmp((*slot)->session,id))
            return cubee_journal_record(j,&cmd,id,true,"DONE");
        if ((*slot)->playback!=stop_play) return cubee_journal_record(j,&cmd,id,false,"BAD_PAYLOAD");
        return cubee_accept(*slot,j,&cmd,true);
    }
    struct cubee_watch *watch = NULL;
    // 入房地址、用途、设备和房间身份均在消费凭据前检查。
    // 失败不会启动取流线程。
    rc = cubee_watch_decode(&watch,msg,o->device,o->ca);
    if (!rc) rc = cubee_start_view(slot,j,o,&cmd,&watch);
    else if (rc==-ENODEV || rc==-ENOTSUP)
        rc=cubee_journal_record(j,&cmd,NULL,false,rc==-ENODEV ? "STORAGE_ABSENT" : "UNSUPPORTED");
    else if (rc == -EPROTO || rc == -EACCES || rc == -ETIMEDOUT)
        rc = cubee_journal_record(j,&cmd,NULL,false,rc == -ETIMEDOUT ? "TIMEOUT" : "BAD_PAYLOAD");
    // 只有首次成功创建观看会转移凭据。
    // 合并请求、拒绝和写盘失败时均在这里清理。
    cubee_watch_release(&watch);
    return rc;
}

// cubee_complete 只提交仍然等待终态的关联请求。
// 部分成功后如遇写盘错误，下次重试只会命中未完成的记录。
static int cubee_complete(struct cubee_journal *j, char ids[][257], unsigned *n,
                          bool ok, const char *code)
{
    // 按请求到达顺序提交结果。
    // 操作共享同一次执行，但各自拥有独立的确认身份。
    for (unsigned i = 0; i < *n; ++i) {
        int rc = cubee_journal_finish(j,ids[i],ok,code);
        if (rc) return rc;
    }
    // 只有全部终态都已经落盘才允许清空本批身份。
    *n = 0;
    return 0;
}

// cubee_view_poll 是控制线程和工作者的唯一汇合点。
// 主线程在等待首个 ACCEPTED 的 PUBACK 时仍能继续处理其他下行。
int cubee_view_poll(struct cubee_view **slot, struct cubee_journal *j)
{
    if (!slot || !j) return -EINVAL;
    struct cubee_view *v = *slot;
    if (!v) return 0;
    // 控制线程发现相机权限被撤销后停止当前观看。
    // 等待启动阶段也必须遵守这个约束。
    if (!v->playback && !cubee_camera_allowed(j)) cubee_view_cancel(v);
    if (!v->running && v->watch && !atomic_load(&v->cancel)) {
        // 日志中仍有该身份的回执时禁止打开媒体。
        // 断线后由上层取消，不能自动续用上一次授权。
        if (cubee_journal_waiting(j,v->starts[0])) return 0;
        // 只有成功创建线程后才能把凭据清理权移交出去。
        int err = pthread_create(&v->thread,NULL,cubee_view_worker,v);
        if (!err) {
            v->running = true;
            return 0;
        }
        v->error = -err;
    }
    if (v->running) {
        // 不在工作者仍然持有凭据或房间时读取普通字段。
        if (!v->prepared && atomic_load(&v->first) && !atomic_load(&v->cancel)) {
            int rc = cubee_complete(j,v->starts,&v->starting,true,"DONE");
            if (v->playback) fprintf(stderr,"playback journal DONE result=%d\n",rc);
            if (rc) return rc;
            v->prepared = true;
        }
        // 尚未收到退出标志时立即返回主循环，避免阻塞其他控制命令。
        if (!atomic_load(&v->ended)) return 0;
        // 退出标志之后仍需进行 join。
        // 完成同步后才能读取普通字段并回收线程资源。
        int err = pthread_join(v->thread,NULL);
        if (err) return -err;
        v->running = false;
    }
    // 尚未启动即被撤销时，由本线程销毁凭据。
    // 工作线程退出时指针已经清空，重复调用安全。
    cubee_watch_release(&v->watch);
    // 清理未完成时不能把同一物理通道交给另一次观看。
    if (v->live) v->cleanup = cubee_live_stop(&v->live);
    if (v->live) return v->cleanup ? v->cleanup : -EIO;
    const char *code = atomic_load(&v->cancel) ? "SESSION_ENDED" :
                       v->error == -ETIMEDOUT ? "TIMEOUT" : "MEDIA_ERROR";
    // 如果 SDK 清理已经失败，不能向平台报告停止成功。
    int rc = cubee_complete(j,v->starts,&v->starting,false,code);
    if (!rc) rc = cubee_complete(j,v->stops,&v->stopping,!v->cleanup,
                                  v->cleanup ? "MEDIA_ERROR" : "DONE");
    // 关闭标记与终态共同保护后续会话。
    // 提交失败时保留槽位，不能误报容量可用。
    if (!rc) rc = cubee_journal_end(j,v->session);
    if (rc) return rc;
    int cleanup = v->cleanup;
    free(v);
    *slot = NULL;
    return cleanup;
}
