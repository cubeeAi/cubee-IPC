// 录像报告与封面共用单个控制连接。工作者既不读 MQTT 套接字也不占用采集回调。
// 连接循环负责投递和确认。
// 独立工作者负责读取卡上状态、发起授权和提交进度。
// 断线后从已有进度恢复，不重新生成已提交的消息正文。
#include "private.h"
#include <time.h>

// 使用单调时钟限制单次传输及业务等待，不被设备校时延长。
// 截止时间在进入等待前只计算一次。
// 提前唤醒或重复检查不会延长原预算。
// 读取时钟失败时使用已经过期的期限。
static struct timespec cubee_end(unsigned sec)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now)) return (struct timespec){0};
    now.tv_sec += sec;
    return now;
}

// 可靠回执和授权响应可能乱序到达。只有两者齐备才能执行上传。
// 超过业务期限后允许沿用相同请求重投，传输未确认时等连接自行失效。
// 正文始终归工作者持有，发送方只在受锁保护期间借用。
// id 为空时只等待可靠传输确认。
// 申请上传地址还需独立的业务响应。
int cubee_submit(struct cubee_reports *r,const char *wire,const char *id,yyjson_doc **reply)
{
    struct timespec end = cubee_end(5);
    pthread_mutex_lock(&r->lock);
    // 上次请求已进入 MQTT 窗口但仍无确认。
    // 不能在同一标记上挂入新业务，避免旧回执提前释放新任务。
    if (r->sent && !r->confirmed) {
        pthread_mutex_unlock(&r->lock);
        return -EBUSY;
    }
    // 正文和关联身份一起发布。
    // 重试沿用调用方持有的请求编号。
    r->wire = wire;
    strcpy(r->id,id ? id : "");
    r->sent = r->confirmed = false;
    int rc = 0;
    // 条件等待会暂时释放互斥量。
    // 每次唤醒都重查完整条件，允许响应早于确认到达。
    while (!rc && !atomic_load(&r->stop) && (!r->confirmed || (id && !r->grant)))
        rc = pthread_cond_timedwait(&r->changed,&r->lock,&end);
    if (atomic_load(&r->stop)) rc = ECANCELED;
    // 成功时完整 DOM 转交给申请者。
    // 取消、超时或不需要响应的场景立即销毁临时授权。
    if (!rc && reply) *reply = r->grant;
    else yyjson_doc_free(r->grant);
    r->grant = NULL;
    // 离开临界区前撤销所有正文引用。
    // 过期响应无法再依据旧编号被接收。
    r->wire = NULL;
    *r->id = 0;
    pthread_mutex_unlock(&r->lock);
    return -rc;
}

// MQTT 线程仅在发送窗口有空位时取件，单条在途即形成背压。
// 发送期间锁住正文借用期，防止超时线程提前释放。
// 调用者持有 MQTT 会话，连接流量由它统一安排。
// 传输窗口已满时直接让出本轮。
// 后台工作者不会主动创建第二个连接。
int cubee_reports_poll(struct cubee_reports *r,struct cubee_mqtt *client,unsigned tag)
{
    if (!r) return 0;
    cubee_alerts_wake(r);
    if (!cubee_mqtt_room(client)) return 0;
    int rc = 0;
    pthread_mutex_lock(&r->lock);
    // 在途消息只能发送一次。
    // 身份是否为空决定业务主题，调用方不能指定外部主题。
    if (r->wire && !r->sent) {
        rc = cubee_mqtt_send(client,*r->id ? CUBEE_REQUEST : CUBEE_EVENT,r->wire,strlen(r->wire),tag);
        // 发送错误交给连接层处理。
        // 不能在这里提前认定平台已经收到消息。
        if (!rc) r->sent = true;
    }
    pthread_mutex_unlock(&r->lock);
    return rc;
}

// 只有本模块专属的传输标记才能进入此处，不能由任意业务成功替代。
// 交接状态由同一把锁保护。
// 每次最多只有一条记录在等待确认，因此只需唤醒一个工作者。
void cubee_reports_confirm(struct cubee_reports *r)
{
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->confirmed = true;
    pthread_cond_signal(&r->changed);
    pthread_mutex_unlock(&r->lock);
}

// 只接受与当前申请身份匹配的响应。签名地址不得出现在持久文件或日志。
// 普通设备指令或其他业务响应不能改变当前授权。
// 消息缓冲只在控制线程调用期间有效。
void cubee_reports_response(struct cubee_reports *r,const struct cubee_message *m)
{
    if (!r || m->topic!=CUBEE_RESPONSE) return;
    pthread_mutex_lock(&r->lock);
    // 先核实有匹配资格的在途请求，再分配 JSON 文档。
    // 重复响应不能替换已经接收的候选凭据。
    if (*r->id && r->sent && !r->grant) {
        yyjson_doc *doc = yyjson_read((const char *)m->payload,m->size,0);
        yyjson_val *obj = yyjson_doc_get_root(doc);
        // 外层响应遵循平台版本、时间和请求身份约定。
        // 上传目标和签名头仍需在工作线程单独校验。
        if (CUBEE_KEYS(obj,"schemaVersion","type","reqId","ts","ok","code","message","payload") &&
            yyjson_get_uint(yyjson_obj_get(obj,"schemaVersion"))==1 && cubee_seconds(obj) &&
            yyjson_equals_str(yyjson_obj_get(obj,"reqId"),r->id) &&
            yyjson_equals_str(yyjson_obj_get(obj,"type"),"getMediaUploadUrl")) {
            // 此处只接收响应。
            // 平台拒绝授权也应及时交给工作者处理，避免白等到超时。
            r->grant = doc;
            pthread_cond_signal(&r->changed);
        } else yyjson_doc_free(doc);
    }
    pthread_mutex_unlock(&r->lock);
}

// 上传结果与录像报告一样，必须等传输确认后才推进磁盘游标。
// 同一请求的结果重投沿用上次完整正文和 messageId。
// 每轮最多持有一张图片。
// 已完成上传和已发送结果是两个可独立恢复的阶段。
static int cubee_next_cover(struct cubee_reports *r)
{
    const struct cubee_storage_options *o = &r->cfg->recording.storage;
    struct cubee_cover c = {0};
    int rc = cubee_cover_next(o,&c);
    if (rc) return rc;
    // 先重发已冻结结果。
    // 成功发送之前不发起下一次图片上传。
    if (*c.result && !c.result_sent) {
        rc = cubee_submit(r,c.result,NULL,NULL);
        if (!rc) c.result_sent = true;
    } else {
        // 读取层重新核对本地媒体覆盖和图片摘要。
        // 文件已失效时生成可识别的本地失败结果。
        uint8_t *jpeg = NULL;
        // 历史封面保留在卡上，待上传的旧图片终止重试，不再申请上传凭证。
        cubee_cover_policy_begin();
        bool current = cubee_cover_current(&c);
        cubee_cover_policy_release();
        if (!current) {
            rc = cubee_cover_result(&c,"PRIVACY_POLICY_CHANGED");
        } else if (cubee_cover_image(o,&c,&jpeg)) rc = cubee_cover_result(&c,"LOCAL_COVER_UNAVAILABLE");
        else rc = cubee_upload(r,&c,jpeg);
        free(jpeg);
    }
    // 提交失败时沿用磁盘旧状态。
    // 后续循环可重复发送相同业务身份。
    return rc ? rc : cubee_cover_update(o,&c);
}

// 每五秒唤醒一次，按原始分片顺序发送。单批上限保护离线积压时的公平性。
// 格式化接单后不再打开下一项文件，跨卡的后续提交由存储层复核。
// 一次连接只拥有一个上传工作者。通知图片可提前唤醒，不能加快历史扫描频率。
// 每次处理完有限批量后让出时间，避免积压状态下持续占用磁盘。
static void *cubee_report_loop(void *ctx)
{
    struct cubee_reports *r = ctx;
    const struct cubee_storage_options *o = &r->cfg->recording.storage;
    struct timespec end = cubee_end(5);
    while (!atomic_load(&r->stop)) {
        // 通知图片复用原有请求槽，传输确认与业务授权仍由 cubee_submit 串行处理。
        pthread_mutex_lock(&r->lock);
        int wait = 0;
        while (!atomic_load(&r->stop) && !r->images_pending && !wait)
            wait = pthread_cond_timedwait(&r->changed,&r->lock,&end);
        bool images = r->images_pending;
        r->images_pending = false;
        pthread_mutex_unlock(&r->lock);
        if (atomic_load(&r->stop)) break;
        if (images) cubee_alerts_upload(r);
        // 连续新图也要让已到期的索引获得处理机会。
        struct timespec now = cubee_end(0);
        if (now.tv_sec < end.tv_sec || (now.tv_sec==end.tv_sec && now.tv_nsec<end.tv_nsec)) continue;
        // 先恢复录像索引，再处理关联封面。
        // 两类任务共用同一传输槽，不能并发抢占确认。
        for (int count = 0; count < 16 && !atomic_load(&r->stop); ++count) {
            // 每个历史包之间处理已抓好的图片，避免等待整个离线批次。
            cubee_alerts_upload(r);
            if (cubee_maintenance_formatting(r->jobs)) break;
            // file 和 part 始终来自同一份已经验证的待发状态。
            // 未收到确认的包不会推进磁盘计数。
            char file[65], *json = NULL;
            unsigned part;
            int rc = cubee_recording_report(o,file,&part,&json);
            if (rc) break;
            rc = cubee_submit(r,json,NULL,NULL);
            free(json);
            if (rc || cubee_maintenance_formatting(r->jobs) || cubee_recording_report_mark(o,file,part)) break;
        }
        // 白名单为空时不读取封面图片。
        // 即使卡上残留旧任务也不能主动连接云存储。
        if (r->cfg->host_count) {
            for (int i = 0; i < 4 && !atomic_load(&r->stop); ++i) {
                cubee_alerts_upload(r);
                if (cubee_maintenance_formatting(r->jobs) || cubee_next_cover(r)) break;
            }
        }
        // 批次结束后再计时，慢速封面上传不能令后台无间隔扫描。
        end = cubee_end(5);
    }
    return NULL;
}

// 一个网络会话只创建一个报告工作者，初始化失败按相反顺序释放。
// 调用方保证配置和维护对象在工作者生命周期内有效。
// 构造完成之前不对外暴露内部对象。
int cubee_reports_open(struct cubee_reports **out,const struct cubee_config *cfg,struct cubee_maintenance *jobs,
                       struct cubee_alerts *alerts)
{
    struct cubee_reports *r = calloc(1,sizeof(*r));
    if (!r) return -ENOMEM;
    atomic_init(&r->stop,false);
    r->cfg = cfg;
    r->jobs = jobs;
    r->alerts = alerts;
    // 条件变量的时间基准必须与截止时间一致。
    // 设置失败时不降级为受校时影响的系统时间。
    pthread_condattr_t attr;
    int rc = pthread_condattr_init(&attr);
    if (rc) { free(r); return -rc; }
    rc = pthread_condattr_setclock(&attr,CLOCK_MONOTONIC);
    if (!rc) rc = pthread_cond_init(&r->changed,&attr);
    pthread_condattr_destroy(&attr);
    if (!rc) {
        rc = pthread_mutex_init(&r->lock,NULL);
        if (!rc) {
            // 互斥量和条件变量全部成功后再启动线程。
            // 只有工作者已创建才向上层返回句柄。
            rc = pthread_create(&r->thread,NULL,cubee_report_loop,r);
            if (!rc) { cubee_alerts_attach(r); *out = r; return 0; }
            pthread_mutex_destroy(&r->lock);
        }
        pthread_cond_destroy(&r->changed);
    }
    free(r);
    return -rc;
}

// 唤醒等待授权或传输确认的线程，上传中由进度回调感知取消。
// 调用方在销毁 MQTT 连接前停用报告入口。
// 已经进入条件等待的工作者需要显式唤醒。
void cubee_reports_close(struct cubee_reports **out)
{
    if (!out || !*out) return;
    struct cubee_reports *r = *out;
    pthread_mutex_lock(&r->lock);
    atomic_store(&r->stop,true);
    pthread_cond_broadcast(&r->changed);
    pthread_mutex_unlock(&r->lock);
    // 等待退出时不能占用交接互斥量。
    // 线程退出后才允许销毁同步对象和回收存储。
    pthread_join(r->thread,NULL);
    cubee_alerts_detach(r);
    pthread_cond_destroy(&r->changed);
    pthread_mutex_destroy(&r->lock);
    free(r);
    *out = NULL;
}
