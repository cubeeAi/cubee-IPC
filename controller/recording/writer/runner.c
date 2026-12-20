// 单个录像任务从媒体执行器取得主码流，独立于直播订阅和房间生命周期。
// 先申请目录写锁并恢复，再占用真实采集通道。失败时按反向顺序归还。
#include "runner.h"

// 允许在采集失败后重用任务控制对象。旧目录、队列和时钟不会带入新介质。
static void cubee_reset_writer(struct cubee_recorder *r)
{
    // 三个描述符分别持有目录、媒体和进程间锁。
    // 零也是有效描述符，不能靠 calloc 表示未打开。
    r->dir.fd = r->fd = r->lock = -1;
    r->history = NULL;
    // 退役计数属于当前卡的活动事件。
    // 历史由恢复过程按目录重建。
    r->changes = r->retired = 0;
    r->retired_bytes = 0;
    r->cap = r->size = r->used = 0;
    // 重置前由清理函数释放索引和帧缓存。
    // 此处不持有旧线程的引用。
    r->x = NULL;
    r->g = NULL;
    r->init = r->jpeg = NULL;
    r->init_len = r->jpeg_size = 0;
    // 截图线程已经由前一写者回收。
    // 换卷后旧图不能关联到新事件。
    r->snapshot_started = false;
    r->cover_attempts = r->cover_epoch = 0;
    r->cover_id[0] = 0;
    // 重新锚定采集时间，允许重启后的编码器从低时间戳开始。
    // 音频位置不能从上一个文件延续。
    r->anchor = r->previous = r->sequence = r->audio_last = r->audio_n = 0;
    r->w = (struct cubee_window){0};
    // 策略线程和检测观察共享此锁。
    // 清空窗口不能改动仍然有效的用户策略。
    pthread_mutex_lock(&r->timeline_mutex);
    memset(&r->timeline,0,sizeof(r->timeline));
    pthread_mutex_unlock(&r->timeline_mutex);
}

// 存储恢复期间不启动 MPP，卡不存在时不争抢直播的内存预算。
// 自动挂载必须有完整卡身份，已有挂载仍由 storage 模块重新核验。
static int cubee_acquire_writer(struct cubee_recorder *r)
{
    cubee_reset_writer(r);
    // 随机前缀的生命周期与本次写者租约一致。
    // 同一时钟重新开始时也不会和上一轮检测身份重号。
    int rc = cubee_random_hex(r->timeline.prefix,8);
    if (rc) return rc;
    // 仅自动挂载配置可调用设备的准备入口。
    // 设备控制和录像重试共用一次启动期文件系统检查。
    if (r->opt.auto_mount) {
        bool mounted = false;
        rc = r->opt.prepare ? r->opt.prepare(r->opt.prepare_context)
                            : cubee_storage_prepare(&r->opt.storage,r->opt.auto_mount,&mounted);
        if (rc) return rc;
    }
    // 挂载成功不代表目录可写。
    // 按业务配置打开并取得当前卷身份。
    rc = cubee_storage_open(&r->opt.storage,false,&r->dir);
    if (rc) { r->dir.fd = -1; return rc; }
    // 进程间锁覆盖恢复、写入及清理。
    // 其他写者不能同时提升临时文件。
    r->lock = cubee_directory_lock(&r->dir);
    if (r->lock < 0) return r->lock;
    uint64_t total, available;
    if ((rc = cubee_directory_capacity(&r->dir,&total,&available))) return rc;
    // 百分比相对总容量计算，预留空间在实际写入前单独检查。
    // 先除后乘避免大容量卷溢出。
    r->quota = total/100*r->opt.usage_percent;
    if (r->opt.max_bytes && r->opt.max_bytes < r->quota) r->quota = r->opt.max_bytes;
    if (r->quota < 4194304) return -ENOSPC;
    // 恢复可能涉及较慢的卡读取。
    // 退出请求在恢复后生效，避免重新拉起媒体。
    if ((rc = cubee_store_recover(r))) return rc;
    if (atomic_load(&r->stop)) return -ECANCELED;
    if ((rc = cubee_capture_acquire(r->capture,CUBEE_RECORDER))) return rc;
    // 租约一经取得即记录所有权。
    // 检测线程创建失败也必须释放采集。
    r->leased = true;
    cubee_capture_idr(r->capture);
    atomic_store(&r->stop_detector,false);
    // 策略热更新依赖此线程处理回执。
    // 当前关闭检测也保留接收能力。
    rc = pthread_create(&r->detector,NULL,cubee_detector_run,r);
    if (rc) return -rc;
    r->detecting = true;
    return 0;
}

// 停止时先让分析和音频退出，避免与下一个租约并发占用通道。
// 只有干净退出才提交未完成 GOP。介质失败则保留上次有效检查点。
static int cubee_release_writer(struct cubee_recorder *r, bool finish)
{
    int rc = 0;
    // 重启失败可能仅创建了部分资源。
    // 只等待确实启动的检测线程。
    if (r->detecting) {
        pthread_mutex_lock(&r->timeline_mutex);
        atomic_store(&r->stop_detector,true);
        // 唤醒等待新配置的检测线程和请求方。
        // 等待线程退出前先释放其需要的互斥锁。
        pthread_cond_broadcast(&r->policy_ready);
        pthread_mutex_unlock(&r->timeline_mutex);
        rc = -pthread_join(r->detector,NULL);
    }
    // 截图也借用当前媒体租约，必须在释放前等待其有界结束。
    // 调用失败只影响封面，不妨碍已经采集的视频完成提交。
    int cover = cubee_cover_wait(r,true);
    if (cover) fprintf(stderr,"recording snapshot ended (%d)\n",cover);
    // 停录不能解除直播方持有的引用。
    // 音频先于主录像租约释放。
    if (r->leased) {
        if (r->opt.audio) {
            int e = cubee_capture_record_audio(r->capture,false);
            // 采集端已退出时音频也已停止。
            // 其余错误保留首个失败原因。
            if (!rc && e != -ENODEV) rc = e;
        }
        int e = cubee_capture_release(r->capture,CUBEE_RECORDER);
        if (!rc) rc = e;
        r->leased = false;
    }
    // 正常退出要生成最后一个可播放范围。
    // 历史快照只能引用已提交的正式索引。
    if (finish) {
        int e = cubee_engine_finish(r,"stop");
        if (!e) cubee_history_sync(r,true);
        if (!rc) rc = e;
    }
    r->detecting = false;
    // 持锁直到最后一次媒体关闭。
    // 即使关闭失败也继续释放其余句柄。
    if (r->fd >= 0 && close(r->fd) && !rc) rc = -errno;
    if (r->lock >= 0 && close(r->lock) && !rc) rc = -errno;
    if (r->dir.fd >= 0) {
        int e = cubee_directory_close(&r->dir);
        if (!rc) rc = e;
    }
    // 工作区只有写者线程持有。
    // 下次恢复前不保留旧卡媒体。
    cubee_engine_clear(r);
    return rc;
}

// 只有写者线程发布首次就绪结果，调用期间持有 store_mutex。
// 事件必须已接收完整关键帧，启用检测时还需首个有效观察。
// 全时录像则等待首个真正写入检查点的分片。
static void cubee_notify_ready(struct cubee_recorder *r, int rc)
{
    if (atomic_load(&r->ready)) return;
    pthread_mutex_lock(&r->timeline_mutex);
    bool armed = !r->opt.policy.present || !r->opt.policy.enabled || r->timeline.observed;
    if (rc || (r->event ? r->g && r->g->count && armed : r->x && r->x->count)) {
        r->ready_result = rc;
        atomic_store(&r->ready,true);
        pthread_cond_broadcast(&r->policy_ready);
    }
    pthread_mutex_unlock(&r->timeline_mutex);
}

// 启动配置在二十秒内获得确定结果，同一代读者共享首次结果。
// 失败候选继续由调用方负责完整停止，不能在等待期间自行释放。
int cubee_recorder_ready(struct cubee_recorder *r)
{
    if (!r) return -EINVAL;
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC,&deadline)) return -errno;
    deadline.tv_sec += 20;
    pthread_mutex_lock(&r->timeline_mutex);
    int rc = 0;
    while (!rc && !atomic_load(&r->ready))
        rc = -pthread_cond_timedwait(&r->policy_ready,&r->timeline_mutex,&deadline);
    if (!rc && atomic_load(&r->ready)) rc = r->ready_result;
    pthread_mutex_unlock(&r->timeline_mutex);
    return rc;
}

// 音频暂时不可用时保留视频，每五秒在新 GOP 尝试恢复。
// 采集端读取允许短时超时，持续无有效帧则重新获取媒体租约。
static int cubee_record_loop(struct cubee_recorder *r)
{
    // 记录最近一次视频到达时间。
    // 音频活动不能单独证明视频编码器健康。
    int64_t last = cubee_record_now(), retry_audio = 0;
    while (!atomic_load(&r->stop)) {
        struct cubee_capture_frame frame;
        // 用有限等待响应停录。
        // 成功后负载所有权转给录像线程。
        int rc = cubee_capture_read(r->capture,&frame,300);
        int64_t now = cubee_record_now();
        if (rc == -ETIMEDOUT && now-last < 5*US) continue;
        if (rc) return rc;
        if (frame.frame.kind != 9) last = now;
        // 关键帧处请求音频，避免同一 GOP 中临时改变轨道。
        // 权限拒绝是可预期的静音状态。
        if (r->opt.audio && frame.frame.flags && now >= retry_audio) {
            int audio = cubee_capture_record_audio(r->capture,true);
            if (audio && audio != -EACCES) fprintf(stderr,"recording audio unavailable (%d)\n",audio);
            retry_audio = now+5*US;
        }
        // 写入与外部删除互斥。
        // 等待媒体时不持有目录锁对应的进程内互斥量。
        pthread_mutex_lock(&r->store_mutex);
        rc = cubee_engine_push(r,&frame);
        cubee_notify_ready(r,rc);
        pthread_mutex_unlock(&r->store_mutex);
        // 引擎只在调用期借用输入。
        // 出错路径同样归还缓冲。
        free((void *)frame.frame.payload);
        if (rc) return rc;
    }
    return 0;
}

// 失去介质后释放硬件，按有限退避持续等待重新插卡。
// 外部删除在重建期间看到失效状态，不会借用未准备好的目录。
static void *cubee_record_worker(void *arg)
{
    struct cubee_recorder *r = arg;
    unsigned delay = 2;
    int rc = 0;
    for (;;) {
        // 首次获取由启动线程完成。
        // 重新获取失败时直接走本轮清理。
        if (!rc) rc = cubee_record_loop(r);
        pthread_mutex_lock(&r->store_mutex);
        // 先关闭外部操作入口，再销毁存储对象。
        // 正常退出时也禁止新的删除进入。
        r->status = rc ? rc : -ECANCELED;
        cubee_notify_ready(r,r->status);
        int cleanup = cubee_release_writer(r,!rc);
        pthread_mutex_unlock(&r->store_mutex);
        if (atomic_load(&r->stop)) { r->status = cleanup; return NULL; }
        fprintf(stderr,"recording worker interrupted (%d, cleanup %d)\n",rc,cleanup);
        // 等待期间不持锁，每个短片检查停录。
        // 长期无卡时降低重试频率。
        for (unsigned i = 0; i < delay*10 && !atomic_load(&r->stop); ++i) usleep(100000);
        if (atomic_load(&r->stop)) { r->status = cleanup; return NULL; }
        delay = delay >= 30 ? 60 : delay*2;
        pthread_mutex_lock(&r->store_mutex);
        // 锁保护新目录和状态同时生效。
        // 失败状态留给本轮清理及后续查询。
        r->status = rc = cubee_acquire_writer(r);
        pthread_mutex_unlock(&r->store_mutex);
    }
}

// 启动成功代表目录和采集租约均已取得，尚不代表首片已写入。
// 配置字符串借用至 stop 返回，任务内部复制所有可变属性。
int cubee_recorder_start(struct cubee_capture *capture, const struct cubee_recording_options *o,
                         struct cubee_recorder **out)
{
    // 返回失败时不交付半初始化的写者。
    // 配置校验在触碰设备之前完成。
    if (!capture || !out || cubee_recording_validate(o)) return -EINVAL;
    struct cubee_recorder *r = calloc(1,sizeof(*r));
    if (!r) return -ENOMEM;
    r->capture = capture;
    r->opt = *o;
    r->event = EQ(o->mode,"events");
    // 分别控制整项任务和单轮检测的停止。
    // 前者跨介质重试有效。
    atomic_init(&r->stop,false);
    atomic_init(&r->ready,false);
    atomic_init(&r->stop_detector,false);
    atomic_init(&r->snapshot_done,false);
    // 文件操作与检测时间轴分别同步。
    // 检测采样无需等待常规磁盘写入。
    int rc = pthread_mutex_init(&r->store_mutex,NULL);
    if (rc) { free(r); return -rc; }
    rc = pthread_mutex_init(&r->timeline_mutex,NULL);
    if (rc) { pthread_mutex_destroy(&r->store_mutex); free(r); return -rc; }
    // 条件变量承载策略请求和结果通知。
    // 所有初始化失败按逆序销毁。
    // 摄像头启动时可能发生网络校时，属性等待不能受墙钟回拨影响。
    // 就绪和检测请求共用该条件变量，所有期限也使用单调时钟。
    pthread_condattr_t attr;
    rc = pthread_condattr_init(&attr);
    if (!rc) {
        rc = pthread_condattr_setclock(&attr,CLOCK_MONOTONIC);
        if (!rc) rc = pthread_cond_init(&r->policy_ready,&attr);
        pthread_condattr_destroy(&attr);
    }
    if (rc) {
        pthread_mutex_destroy(&r->store_mutex);
        pthread_mutex_destroy(&r->timeline_mutex);
        free(r);
        return -rc;
    }
    // 未获得有效挂载和媒体之前不能向调用者承诺启动成功。
    // 线程创建失败也要退出已启动的检测线程。
    rc = cubee_acquire_writer(r);
    if (!rc) rc = -pthread_create(&r->writer,NULL,cubee_record_worker,r);
    if (rc) {
        cubee_release_writer(r,false);
        pthread_cond_destroy(&r->policy_ready);
        pthread_mutex_destroy(&r->store_mutex);
        pthread_mutex_destroy(&r->timeline_mutex);
        free(r);
        return rc;
    }
    *out = r;
    return 0;
}

// 停止后调用者不能继续使用该指针。工作线程完成最后同步再释放锁对象。
int cubee_recorder_stop(struct cubee_recorder *r)
{
    if (!r) return 0;
    // 工作线程负责关闭媒体和目录。
    // 调用者只发出停止请求并等待结果。
    atomic_store(&r->stop,true);
    // 等待失败时任务可能仍在使用对象。
    // 此时不能释放内存或同步原语。
    int rc = pthread_join(r->writer,NULL);
    if (rc) return -rc;
    rc = r->status;
    pthread_cond_destroy(&r->policy_ready);
    pthread_mutex_destroy(&r->store_mutex);
    pthread_mutex_destroy(&r->timeline_mutex);
    free(r);
    return rc;
}
