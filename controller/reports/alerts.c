// 首次侦测消息和通知图片独立于 TF 上的录像发件箱。
// 队列由设置协调器持有，连接替换时只重置在途状态，不重新生成报文。
#include "private.h"
#include "cubee_capture.h"
#include <inttypes.h>

// 队列容量固定。图片上限对应同一观察可能同时确认的四类目标。
// 持锁时只交接内存，不访问 MQTT、采集端或存储。
struct cubee_alerts {
    pthread_mutex_t lock; // 保护策略、队头及图片所有权转换，不能用于保护网络调用。
    pthread_cond_t changed; // 仅抓拍线程等待，条件为出现待拍槽或停止。
    struct cubee_capture *capture; // 借用自属性协调器，无权单独启动摄像头。
    // 抓拍不持有可随时销毁的连接。主循环取走唤醒标志，再通知上传线程。
    // 若同一轮有多张图片就绪，只需唤醒一次，随后按槽位有界消费。
    bool online, pending;
    pthread_t thread; // 只在配置了上传主机时存在。
    // images 表示设备具备上传配置，rich 表示当前用户选择，两者独立。
    // 相机暂时关闭时暂停接收，用户偏好仍保留在属性快照。
    bool images, stop, enabled, rich;
    // generation 隔离每次授权变更，包括同一模式先关后开。
    // privacy 对应设备遮挡配置版本，供 PUT 与录像封面共用的屏障复核。
    uint64_t generation, privacy;
    // 采集和上传并行，各自只有一个消费者。完成结果在确认前也占用原槽。
    struct cubee_picture pictures[4];
    // 仅保存可直接交给 MQTT 的 JSON。每个条目最多含一个检测和一个录像身份。
    // count 只计入已有正文的告警，reserved 计入仍在图片槽中的告警。
    // 两者之和最多为 32。预留不提前占用物理下标，避免未就绪的队头堵住纯文字。
    // 图片成功或失败的结果本身保存在图片槽中，不再占用一条告警容量。
    char wire[32][512];
    unsigned head, count, reserved, dropped; // 队头包括已发未确认的条目，丢弃数在主控恢复投递后汇总。
};

#define COUNT(a) (sizeof(a)/sizeof((a)[0]))

// 只要授权范围发生变化就撤销旧的截图任务。重复设置相同值不会影响在途工作。
void cubee_alerts_configure(struct cubee_alerts *a,const char *mode,bool camera,uint64_t privacy)
{
    if (!a) return;
    // 即使配置 rich，摄像头自检失败或许可已撤销时也不能产生新告警。
    bool enabled = camera && strcmp(mode,"off");
    bool rich = camera && !strcmp(mode,"rich");
    pthread_mutex_lock(&a->lock);
    // 更新者与首次命中的读取者共用锁，避免同时看到新模式和旧代际。
    if (enabled!=a->enabled || rich!=a->rich || privacy!=a->privacy) {
        ++a->generation;
        a->enabled = enabled;
        a->rich = rich;
        a->privacy = privacy;
    }
    pthread_mutex_unlock(&a->lock);
}

// 零表示当前没有告警许可。检测工作者在确认瞬间读取，写者交付时重验。
uint64_t cubee_alerts_policy(void *ctx)
{
    struct cubee_alerts *a = ctx;
    if (!a) return 0; // 无存储功能时不创建告警队列。
    pthread_mutex_lock(&a->lock);
    // 把模式有效性和版本压成一次读取，缩短检测时间轴临界区。
    uint64_t policy = a->enabled ? a->generation : 0; // 零值不会写入待发时间轴。
    pthread_mutex_unlock(&a->lock);
    return policy;
}

// 所有调用都持有队列锁。空槽仅能从未使用或已经确认的结果取得。
static struct cubee_picture *cubee_find_picture(struct cubee_alerts *a,enum cubee_picture_state state)
{
    for (unsigned i = 0; i < COUNT(a->pictures); ++i)
        if (a->pictures[i].state==state) return &a->pictures[i]; // 同一槽从抓拍到确认不更换身份。
    return NULL;
}

// 只在持锁且已确认有容量时调用。这里的图片标志取最终结果，申请到上传地址还不算成功。
// 告警从入队开始正文即被冻结，断线重投不能根据当前设置重新生成。
static void cubee_enqueue_alert(struct cubee_alerts *a,const struct cubee_notice *v,
                                const char *occurred,const char *recording,int64_t timestamp,bool uploaded)
{
    // 仅生产者能追加尾部，队头即使在锁外发送也不会被覆盖。
    char *wire = a->wire[(a->head+a->count)%COUNT(a->wire)]; // 环形队列无需移动已冻结正文。
    // detectionId 含本次采集的随机前缀和序号。派生消息名与索引分包命名分离。
    // 尚未分配录像身份时省略整个字段，空字符串不属于协议允许的值。
    int n = snprintf(wire,sizeof(a->wire[0]),
        "{\"eventId\":\"detectionTriggered\",\"eventType\":\"alert\",\"messageId\":\"alert-%s\","
        "\"timestamp\":%" PRId64 ",\"params\":{\"detectionId\":\"%s\",\"channel\":0,"
        "\"target\":\"%s\",\"occurredAt\":\"%s\",\"imageExpected\":%s%s%s%s}}",
        v->detection,timestamp,v->detection,v->target,occurred,
        uploaded ? "true" : "false",*recording ? ",\"recordingId\":\"" : "",recording,*recording ? "\"" : "");
    if (n<=0 || (size_t)n>=sizeof(a->wire[0])) { ++a->dropped; return; }
    ++a->count;
}

// 在结果收到 PUBACK 后，才将预留位置转为可发送告警。持锁完成交接，避免并发文字挤占容量。
// 结果本身无法编码时也必须释放预留并保留文字提醒，此时 uploaded 已置为 false。
static void cubee_release_alert(struct cubee_alerts *a,struct cubee_picture *p)
{
    // 每次创建图片任务只预留一次，断线重投同一结果时仍保留原预留。
    // 此处是图片槽归还容量的唯一入口，结果的重复 PUBACK 由连接层过滤。
    --a->reserved;
    cubee_enqueue_alert(a,&p->notice,p->occurred,p->recording,p->timestamp,p->uploaded);
    // 队列已拷贝完整报文，下一次抓拍可以安全复用这份上下文。
    p->state = CUBEE_EMPTY;
}

// 调用方持有队列锁。失败结果也需要正常投递，只有编码失败才跳过结果直接降级。
static void cubee_finish_picture(struct cubee_alerts *a,struct cubee_picture *p,int rc)
{
    // rc 只描述结果编码，HTTP 结果由 uploaded 单独保存。
    if (!rc) p->state = CUBEE_RESULT;
    else {
        ++a->dropped; // 计入丢失的图片结果，不能再把该图片标成可关联。
        cubee_release_alert(a,p);
    }
}

// 首次确认的输入只来自录像层生成的十六进制身份、固定类别和规范 UTC。
// 等待中的图片只预留容量，文字告警无需排在未完成的上传之后。
void cubee_alerts_push(void *ctx,const struct cubee_notice *v,const char *occurred,const char *recording)
{
    struct cubee_alerts *a = ctx;
    if (!a) return;
    // 外层时间戳保留首次交付时间，内层 occurredAt 由采集时钟换算。
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME,&now)) return;
    int64_t timestamp = (int64_t)now.tv_sec*1000+now.tv_nsec/1000000;
    pthread_mutex_lock(&a->lock);
    // 视频追上检测时钟前可能发生模式切换，不能以新许可处理旧命中。
    if (!a->enabled || a->generation!=v->policy) goto done;
    // 已发送未确认、可立即发送和等待图片的告警合计不得超过环形队列容量。
    if (a->count+a->reserved>=COUNT(a->wire)) { ++a->dropped; goto done; }
    struct cubee_picture *p = a->rich && a->images && a->online ?
        cubee_find_picture(a,CUBEE_EMPTY) : NULL;
    if (!p) {
        // 没有安排图片任务就不生成上传结果，直接按文字投递。
        cubee_enqueue_alert(a,v,occurred,recording,timestamp,false);
        goto done;
    }
    // 录像身份允许缺省，但禁止截断时间或身份后再与上传结果关联。
    if (strlen(occurred)>=sizeof(p->occurred) || strlen(recording)>=sizeof(p->recording)) {
        ++a->dropped;
        goto done;
    }
    // 赋值同时清除上一张图的成功标记和断线标记，失败不能继承旧图状态。
    *p = (struct cubee_picture){.state=CUBEE_CAPTURE_PENDING,.notice=*v,.privacy=a->privacy,.timestamp=timestamp};
    strcpy(p->occurred,occurred);
    strcpy(p->recording,recording);
    ++a->reserved;
    pthread_cond_signal(&a->changed);
done:
    pthread_mutex_unlock(&a->lock);
}

// 只在主控线程交接唤醒请求，不从抓拍线程嵌套获取报告锁。
// 即使普通上报正在等待套接字可写，也不会因此挡住时间轴上的策略查询。
void cubee_alerts_wake(struct cubee_reports *r)
{
    struct cubee_alerts *a = r->alerts;
    if (!a) return;
    pthread_mutex_lock(&a->lock);
    // 抓拍发生在本轮取走标志之后时，下一轮 MQTT 轮询仍会收到提示。
    bool wake = a->pending;
    a->pending = false;
    pthread_mutex_unlock(&a->lock);
    if (!wake) return; // 普通 MQTT 轮询不唤醒休眠的上传线程。
    // 若此时正在申请旧图片授权，条件唤醒只会触发授权等待的条件重验。
    // images_pending 保留到下一次工作循环，不会因过早唤醒丢失。
    pthread_mutex_lock(&r->lock);
    r->images_pending = true;
    pthread_cond_signal(&r->changed);
    pthread_mutex_unlock(&r->lock);
}

// 只用现有采集通道，拍摄失败或画面离命中超过一秒时不上传无关帧。
// 采集返回的内存由槽位持有，成功或失败都由消费方释放。
static void *cubee_snapshot_loop(void *ctx)
{
    struct cubee_alerts *a = ctx;
    pthread_mutex_lock(&a->lock);
    while (!a->stop) {
        struct cubee_picture *p = cubee_find_picture(a,CUBEE_CAPTURE_PENDING);
        // 在锁内重验条件，允许多个任务共用一次信号，也容忍虚假唤醒。
        if (!p) {
            pthread_cond_wait(&a->changed,&a->lock);
            continue;
        }
        // 标记独占后再解锁，断线处理只能标记中断，不可释放正在填充的指针。
        p->state = CUBEE_CAPTURE_BUSY; // 断线只能请求取消，不能直接回收。
        bool allowed = a->online && a->rich && p->notice.policy==a->generation; // 实际拍摄前重验。
        pthread_mutex_unlock(&a->lock);
        // 截图只通过既有 CCP 接口请求，复用媒体层的隐私遮挡输出和响应超时。
        uint64_t pts = 0;
        int rc = allowed ? cubee_capture_snapshot(a->capture,&pts,&p->jpeg,&p->size) : -ECANCELED;
        // 媒体服务可能返回最近一帧。前后两个方向都以采集微秒计，避免无符号回绕。
        uint64_t gap = pts>p->notice.pts ? pts-p->notice.pts : p->notice.pts-pts;
        // 超过时间容差时禁止退回使用录像封面，以免关联到无关的侦测过程。
        if (!rc && (gap>1000000 || !cubee_jpeg(p->jpeg,p->size))) rc = -EBADMSG;
        pthread_mutex_lock(&a->lock);
        // 等待硬件期间可能已关闭相机或撤销通知许可。
        // 断线标志能识别等待期间完成了一次完整重连的情况。
        if (!a->online || p->interrupted) rc = -ENOTCONN; // 断线和策略撤销采用不同原因码。
        else if (p->notice.policy!=a->generation) rc = -ECANCELED;
        if (rc) {
            free(p->jpeg);
            p->jpeg = NULL;
            // 失败只保留稳定原因码。未获媒体引用也必须给已承诺的图片一个终态。
            const char *reason = rc==-ENOTCONN ? "UPLOAD_INTERRUPTED" :
                                 rc==-ECANCELED ? "PRIVACY_POLICY_CHANGED" : "SNAPSHOT_FAILED";
            cubee_finish_picture(a,p,cubee_picture_result(p,reason,NULL));
        } else {
            // 在同一临界区发布指针所有权和唤醒标记，上传者只读完整图片。
            p->state = CUBEE_UPLOAD_PENDING;
            a->pending = true;
        }
    }
    pthread_mutex_unlock(&a->lock);
    return NULL;
}

// 没有白名单时不创建抓拍线程，文字队列仍可独立使用。
int cubee_alerts_open(struct cubee_alerts **out,struct cubee_capture *capture,bool images)
{
    // 零初始化对应未授权、未连接、所有图片槽可用。首次有效策略会获得非零代际。
    struct cubee_alerts *a = calloc(1,sizeof(*a));
    if (!a) return -ENOMEM;
    a->capture = capture;
    a->images = images;
    // 尚未向写者公布上下文，初始化失败仅清理已建好的同步对象。
    int rc = pthread_mutex_init(&a->lock,NULL);
    if (rc) { free(a); return -rc; }
    rc = pthread_cond_init(&a->changed,NULL);
    if (!rc) {
        // 只启动一个长驻消费者，连续多目标命中不会创建多条采集线程。
        if (images) rc = pthread_create(&a->thread,NULL,cubee_snapshot_loop,a); // 纯文字设备无需这笔线程开销。
        if (!rc) { *out = a; return 0; } // 所有权只在完整初始化成功后转交。
        pthread_cond_destroy(&a->changed);
    }
    pthread_mutex_destroy(&a->lock);
    free(a);
    return -rc;
}

// 此时 MQTT 和录像器都已停止，仅可能剩一次有界截图。
void cubee_alerts_close(struct cubee_alerts *a)
{
    if (!a) return;
    pthread_mutex_lock(&a->lock);
    // 停止优先于等待下一批图片，避免退出时继续发出硬件请求。
    a->stop = true;
    pthread_cond_signal(&a->changed);
    pthread_mutex_unlock(&a->lock);
    // 等待时不占用队列锁，正在执行的控制请求完成后仍需回到队列中交还缓冲。
    if (a->images) pthread_join(a->thread,NULL); // 此后才能释放相机上下文。
    // 未上传的数据只存在于内存，不产生待清理的卡上明文文件。
    for (unsigned i = 0; i < COUNT(a->pictures); ++i) free(a->pictures[i].jpeg);
    pthread_cond_destroy(&a->changed);
    pthread_mutex_destroy(&a->lock);
    free(a);
}

// 连接拥有唯一上传消费者。发布线程始终由主控串行驱动。
void cubee_alerts_attach(struct cubee_reports *r)
{
    struct cubee_alerts *a = r->alerts;
    if (!a) return;
    pthread_mutex_lock(&a->lock);
    // 离线期间已冻结的文字消息保持原样，连上后不补拍过去的场景。
    a->online = true;
    pthread_mutex_unlock(&a->lock);
}

// 断线后不持有未授权图片。已冻结的告警和结果仍可在下个会话重投。
void cubee_alerts_detach(struct cubee_reports *r)
{
    struct cubee_alerts *a = r->alerts;
    if (!a) return;
    pthread_mutex_lock(&a->lock);
    // 上传工作者已结束，本次连接的授权请求也不再有效。
    a->online = false;
    a->pending = false;
    for (unsigned i = 0; i < COUNT(a->pictures); ++i) {
        struct cubee_picture *p = &a->pictures[i];
        // 截图返回前槽内指针由采集线程独占。即便立刻重连也要拒绝本次旧图。
        if (p->state==CUBEE_CAPTURE_BUSY) p->interrupted = true; // 返回路径负责销毁原图。
        // 只取消尚未完成的任务。等待确认的成功或失败消息都保留原始结果。
        if (p->state!=CUBEE_UPLOAD_PENDING && p->state!=CUBEE_CAPTURE_PENDING) continue;
        free(p->jpeg);
        p->jpeg = NULL;
        cubee_finish_picture(a,p,cubee_picture_result(p,"UPLOAD_INTERRUPTED",NULL));
    }
    pthread_mutex_unlock(&a->lock);
}

// 单次最多消费四张，避免持续命中使历史录像发件箱饥饿。
// 传输期间不持有队列锁，控制线程可以继续发送告警和撤销授权。
void cubee_alerts_upload(struct cubee_reports *r)
{
    struct cubee_alerts *a = r->alerts;
    if (!a) return;
    for (unsigned i = 0; i < COUNT(a->pictures) && !atomic_load(&r->stop); ++i) {
        pthread_mutex_lock(&a->lock);
        struct cubee_picture *p = cubee_find_picture(a,CUBEE_UPLOAD_PENDING);
        // 转移到上传阶段后，抓拍线程即使有新命中也不能借用这个槽。
        if (p) p->state = CUBEE_UPLOAD_BUSY;
        pthread_mutex_unlock(&a->lock);
        if (!p) break; // 等待新任务时由条件变量重新调度。
        // 完成函数只写结果缓冲，上传请求及签名在函数返回前全部释放。
        int rc = cubee_picture_upload(r,p);
        free(p->jpeg);
        p->jpeg = NULL;
        pthread_mutex_lock(&a->lock);
        // 上传失败仍有结果报文，确认后交付文字告警。
        cubee_finish_picture(a,p,rc);
        pthread_mutex_unlock(&a->lock);
    }
}

// 发送期间槽位不会被生产者复用。网络调用不持有检测线程所需的互斥锁。
// 传输超时由 MQTT 会话重连，下一次从相同队头再次提交。
int cubee_alerts_poll(struct cubee_reports *r,struct cubee_mqtt *client,unsigned tag)
{
    // 在途状态属于连接，断线后由新的报告对象从同一队头开始。
    if (!r || !r->alerts || r->alert_sent || r->result_sent || !cubee_mqtt_room(client)) return 0;
    struct cubee_alerts *a = r->alerts;
    pthread_mutex_lock(&a->lock);
    // 在主控线程汇总过载，避免在检测线程刷日志或泄露目标和图像。
    unsigned dropped = a->dropped; // 离线期间累计至下一次可发送时。
    a->dropped = 0;
    // 优先交付就绪结果，避免连续文字消息令已完成的图片一直占槽。
    // 尚在抓拍或申请授权的槽位不会阻塞文字告警。
    struct cubee_picture *p = cubee_find_picture(a,CUBEE_RESULT);
    // 只读借用的两种正文都由确认路径回收，断线不会把缓冲转交给生产者。
    const char *wire = p ? p->result : a->count ? a->wire[a->head] : NULL;
    pthread_mutex_unlock(&a->lock);
    if (dropped) fprintf(stderr,"notification queue dropped=%u\n",dropped);
    if (!wire) return 0; // 没有业务消息时不消耗发送窗口。
    // 写失败时不标记为已发送，交由现有连接循环处理恢复。
    int rc = cubee_mqtt_send(client,CUBEE_EVENT,wire,strlen(wire),tag);
    if (!rc) {
        r->alert_sent = !p; // 两种在途状态互斥，同一个发送标签只确认其中之一。
        r->result_sent = p;
    }
    return rc;
}

// 每个连接最多一条告警或图片结果在途，PUBACK 只释放对应消息。
void cubee_alerts_confirm(struct cubee_reports *r)
{
    if (!r || !r->alerts) return;
    struct cubee_alerts *a = r->alerts;
    pthread_mutex_lock(&a->lock);
    // 只在收到传输确认后推进，业务授权的响应不会进入本入口。
    if (r->alert_sent) { // 确认范围限于当前连接。
        --a->count;
        a->head = (a->head+1)%COUNT(a->wire);
        r->alert_sent = false;
    } else if (r->result_sent) {
        // 确认只代表 MQTT 收到结果，不能用它代替 HTTP 上传成功判定。
        cubee_release_alert(a,r->result_sent);
        r->result_sent = NULL; // 清除借用，下一轮才可接收新的结果。
    }
    pthread_mutex_unlock(&a->lock);
}
