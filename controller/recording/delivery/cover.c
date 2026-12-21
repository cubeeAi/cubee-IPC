// 封面仅缓存帧内截图。上传授权和网络逻辑归设备层，录像层不保存临时凭据。
#include "runner.h"

// 设备只有一份录像策略。锁限于隐私提交与实际有界 PUT，不持有目录锁或等待 MQTT。
// 重启时先从属性恢复代际，再开放报告线程，旧文件的缺省代际为零。
static pthread_mutex_t cubee_policy_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t cubee_privacy_epoch;

// 更新者在原子保存策略前等待旧上传结束。调用者保证不在此锁内申请上传授权。
void cubee_cover_policy_begin(void)
{
    pthread_mutex_lock(&cubee_policy_lock);
}

// 提交新代际或回滚到仍有效的代际，随后才允许下一张图片上传。
void cubee_cover_policy_end(uint64_t epoch)
{
    cubee_privacy_epoch = epoch;
    pthread_mutex_unlock(&cubee_policy_lock);
}

// 仅在配置已同步且持有策略锁时检查，防止校验与 PUT 之间变更策略。
bool cubee_cover_current(const struct cubee_cover *cover)
{
    return cover->privacy_epoch == cubee_privacy_epoch;
}

void cubee_cover_policy_release(void)
{
    pthread_mutex_unlock(&cubee_policy_lock);
}

// JPEG 的 SOF 包含真实尺寸。只接受可解析的单帧 1920×1080 以内图片。
static bool cubee_jpeg(const uint8_t *p, size_t n)
{
    // 从文件签名开始验证。
    // 上传器的五兆字节上限也适用于本地缓存。
    if (n < 12 || n > 5242880 || p[0] != 255 || p[1] != 216) return false;
    // 按标记段跳过元数据。
    // 不对压缩图像本身进行解码。
    for (size_t i = 2; i+4 <= n;) {
        if (p[i++] != 255) return false;
        // 标记前允许填充字节。
        // 至少要能读取标记和两个长度字节。
        while (i < n && p[i] == 255) ++i;
        if (n-i < 3) return false;
        unsigned marker = p[i++], size = 256u*p[i]+p[i+1];
        // 段长度包含长度字段本身。
        // 越界或不能向前推进的段均视为损坏。
        if (size < 2 || size > n-i) return false;
        if (marker >= 192 && marker <= 194) {
            // 只支持八位样本的常见帧头。
            // 组件数量必须与剩余描述符长度一致。
            if (size < 11 || p[i+2] != 8) return false;
            unsigned h = 256u*p[i+3]+p[i+4], w = 256u*p[i+5]+p[i+6];
            return w && w <= 1920 && h && h <= 1080 && size == 8u+3u*p[i+7];
        }
        i += size;
    }
    return false;
}

// 只接受落在实际提交 GOP 的帧。物理文件起止并不保证每一时刻可回放。
static bool cubee_contains(const struct cubee_index *x, uint64_t pts)
{
    // 先排除早于文件的截图，避免无符号回绕。
    // 后续比较均使用同一个采集起点。
    if (pts < x->capture) return false;
    uint64_t delta = pts-x->capture;
    // 逐片查找有效展示区间。
    // 落在断流空隙的图片不得归入任一片。
    for (unsigned i = 0; i < x->count; ++i)
        if (x->parts[i].start <= delta && delta < x->parts[i].end) return true;
    return false;
}

// 卡上持久化的结果只能为对应录像的封面上传结果，不能借该字段发送其他事件。
static bool cubee_cover_result(yyjson_val *v, const struct cubee_cover *c)
{
    // 结果将由上层直接投递，读取时必须重新核验类型。
    // 拒绝额外参数或不属于当前录像的身份。
    yyjson_val *p = GET(v,"params");
    const char *message = cubee_text(v,"messageId",100);
    uint64_t ts = yyjson_get_uint(GET(v,"timestamp"));
    // 事件时间采用协议规定的毫秒精度。
    // 封面不能冒充其他媒体上传。
    if (!FIELDS(v,"eventId","messageId","eventType","timestamp","params") ||
        !yyjson_equals_str(GET(v,"eventId"),"mediaUploadCompleted") || !message || !*message ||
        !yyjson_equals_str(GET(v,"eventType"),"info") || ts < UTC_MIN/1000 || ts > UTC_MAX/1000 ||
        !FIELDS(p,"recordingId","mediaType","status","mediaRef","reason") ||
        !yyjson_equals_str(GET(p,"recordingId"),c->recording_id) ||
        !yyjson_equals_str(GET(p,"mediaType"),"thumbnail")) return false;
    // 成功的资源引用必须与本地任务一致。
    // 拒绝带有失败原因的矛盾结果。
    if (yyjson_equals_str(GET(p,"status"),"success"))
        return *c->media_ref && yyjson_equals_str(GET(p,"mediaRef"),c->media_ref) && !GET(p,"reason");
    // 失败结果必须附原因。
    // 不能同时声明已产生可用资源。
    const char *why = cubee_text(p,"reason",256);
    return yyjson_equals_str(GET(p,"status"),"failure") && !GET(p,"mediaRef") && why && *why;
}

// 未发送的结果不能被媒体回收吞掉。状态字段和结果正文分别验证。
static int cubee_cover_read(struct cubee_directory *d, const char *id, struct cubee_cover *c)
{
    char name[80], *raw;
    size_t n;
    // 按物理成员命名，同一事件的多个成员分别可查。
    // 读取上限与保存上限一致。
    snprintf(name,sizeof(name),"%s.cover",id);
    int rc = cubee_read_file(d,name,8192,&raw,&n);
    if (rc) return rc;
    // 解析完成即释放文件缓冲。
    // 结构中只保留需要跨调用使用的副本。
    yyjson_doc *doc = yyjson_read(raw,n,0);
    free(raw);
    if (!doc) return -EBADMSG;
    yyjson_val *v = yyjson_doc_get_root(doc);
    // 可选字段缺省时不沿用前一候选。
    // 文件身份由本次受限枚举提供。
    memset(c,0,sizeof(*c));
    strcpy(c->file_id,id);
    uint64_t size = 0, request = 0, next = 0;
    // 验证版本、图片身份和大小后再恢复上传进度。
    // 卡内声明不能突破重试上限或指定网络地址。
    if (!FIELDS(v,"schemaVersion","recordingId","pts","size","sha256","requestId","requestTs","mediaRef",
        "expiresAt","attempts","nextAt","done","result","resultSent","privacyEpoch") ||
        !cubee_uint(v,"privacyEpoch",UINT64_MAX,&c->privacy_epoch,true) ||
        yyjson_get_uint(GET(v,"schemaVersion")) != 1 || !TEXT(v,"recordingId",c->recording_id) ||
        !cubee_logical(c->recording_id) || !cubee_uint(v,"pts",UINT64_MAX,&c->pts,false) || !c->pts ||
        !cubee_uint(v,"size",5242880,&size,false) || !size || !TEXT(v,"sha256",c->sha256) ||
        strspn(c->sha256,"0123456789abcdef") != 64 || !OPT(v,"requestId",c->request_id) ||
        !OPT(v,"mediaRef",c->media_ref) || strstr(c->media_ref,"://") || strpbrk(c->media_ref,"?\r\n") ||
        !OPT(v,"expiresAt",c->expires_at) || !cubee_unsigned(v,"attempts",3,&c->attempts,false) ||
        !cubee_uint(v,"requestTs",UTC_MAX/US,&request,true) || !cubee_uint(v,"nextAt",UTC_MAX/US,&next,true) ||
        (*c->request_id && (strlen(c->request_id) != 38 || strncmp(c->request_id,"cover-",6) || request < UTC_MIN/US)) ||
        !cubee_bool(v,"done",&c->done,false) || !cubee_bool(v,"resultSent",&c->result_sent,false)) rc = -EBADMSG;
    // 请求与重试按 Unix 秒存储。
    // 旧任务可能尚未发起授权请求。
    c->size = (size_t)size;
    c->request_ts = request;
    c->next_at = next;
    yyjson_val *result = GET(v,"result");
    // 结果是一个嵌套事件。
    // 序列化时单独限制可交给网络层的字节数。
    if (!rc && result) {
        char *text = yyjson_val_write(result,0,&n);
        if (!text || n > 2048 || !cubee_cover_result(result,c)) rc = -EBADMSG;
        // 包含结尾零字节地复制到固定结果缓冲。
        // 释放文档后仍可独立投递。
        else memcpy(c->result,text,n+1);
        free(text);
    }
    yyjson_doc_free(doc);
    return rc;
}

// 状态与截图按不同文件原子提交。正文只在验证为合法事件后写入。
static int cubee_cover_write(struct cubee_directory *d, const struct cubee_cover *c)
{
    // 调用者只可持久化资源引用。
    // 上传地址和查询参数不会写入 TF。
    if (!cubee_physical(c->file_id) || !cubee_logical(c->recording_id) ||
        c->attempts > 3 || strstr(c->media_ref,"://") || strpbrk(c->media_ref,"?\r\n")) return -EINVAL;
    yyjson_mut_val *v;
    yyjson_mut_doc *doc = cubee_json_object(&v);
    if (!doc) return -ENOMEM;
    // 状态和结果共享同一模式版本。
    // 可选的请求字段仅在授权流程启动后出现。
    bool ok = NUM(doc,v,"schemaVersion",1) && STR(doc,v,"recordingId",c->recording_id) &&
        (!c->privacy_epoch || NUM(doc,v,"privacyEpoch",c->privacy_epoch)) &&
        NUM(doc,v,"pts",c->pts) && NUM(doc,v,"size",c->size) && STR(doc,v,"sha256",c->sha256) &&
        (!*c->request_id || STR(doc,v,"requestId",c->request_id)) &&
        (!c->request_ts || NUM(doc,v,"requestTs",c->request_ts)) &&
        (!*c->media_ref || STR(doc,v,"mediaRef",c->media_ref)) &&
        (!*c->expires_at || STR(doc,v,"expiresAt",c->expires_at)) &&
        NUM(doc,v,"attempts",c->attempts) && (!c->next_at || NUM(doc,v,"nextAt",c->next_at)) &&
        BOOL(doc,v,"done",c->done) && BOOL(doc,v,"resultSent",c->result_sent);
    // 网络侧生成的结果也须复核业务身份。
    // 合法 JSON 作为对象嵌入，不能写成双重转义的字符串。
    if (*c->result) {
        yyjson_doc *result = yyjson_read(c->result,strlen(c->result),0);
        ok = ok && result && cubee_cover_result(yyjson_doc_get_root(result),c) &&
            yyjson_mut_obj_add_val(doc,v,"result",yyjson_mut_raw(doc,c->result));
        yyjson_doc_free(result);
    }
    size_t n = 0;
    // 生成文件前完成全部字段检查。
    // 构造失败时不替换上次可恢复状态。
    char *text = ok ? yyjson_mut_write(doc,0,&n) : NULL;
    yyjson_mut_doc_free(doc);
    if (!text) return -EINVAL;
    char file[80];
    // 状态文件允许原子替换。
    // 图片本身保持不变。
    snprintf(file,sizeof(file),"%s.cover",c->file_id);
    int rc = n <= 8192 ? cubee_save(d,file,text,n,true) : -EFBIG;
    free(text);
    return rc;
}

// 网络和录像写者均不在媒体控制回调内等待截图。
// 采集线程只写入专属缓冲，写者通过 join 接收所有权。
static void *cubee_snapshot_worker(void *arg)
{
    // 线程参数由本轮写者持有。
    // 媒体调用成功后返回独立的图片缓冲。
    struct cubee_recorder *r = arg;
    r->snapshot_result = cubee_capture_snapshot(r->capture,&r->jpeg_pts,&r->jpeg,&r->jpeg_size);
    // 先发布结果再通知写者。
    // 写者仍需 join 才可复用任务。
    atomic_store(&r->snapshot_done,true);
    return NULL;
}

// 普通写入只尝试获取已完成截图，段尾允许等待现有请求的有界期限。
// 在截图工作者退出之前，禁止复用或释放返回缓冲。
int cubee_cover_wait(struct cubee_recorder *r, bool wait)
{
    // 没有请求时不需要等待。
    // 正在抓图时区分暂不可用和采集错误。
    if (!r->snapshot_started) return 0;
    if (!wait && !atomic_load(&r->snapshot_done)) return -EAGAIN;
    // 等待失败意味着所有权尚未移交。
    // 不能把该请求误记为已结束。
    int rc = pthread_join(r->snapshot,NULL);
    if (rc) return -rc;
    r->snapshot_started = false;
    return r->snapshot_result;
}

// 窗口第一次接纳关键帧时即发起截图，不必等到第二个 GOP。
// 一个逻辑事件最多保存一张图片。每个物理段最多尝试两次。
// 若已取得候选帧，则优先等待当前媒体的实际提交范围覆盖它。
int cubee_cover_schedule(struct cubee_recorder *r, uint64_t start)
{
    // 仅用户允许并且已持有媒体租约时请求截图。
    // 已有请求或候选时禁止并发分配第二张图片。
    if (!r->opt.cover || !r->leased || r->snapshot_started || r->jpeg) return 0;
    // 事件身份尚未确定时不接受匿名封面。
    // 已成功保存的事件不能在下一物理段重复申请。
    if (r->event && (!r->w.facts || EQ(r->cover_id,r->w.facts->logical))) return 0;
    // 尝试次数按录制起点计。
    // 进入新物理段才重置预算。
    if (r->cover_epoch != start) {
        r->cover_attempts = 0;
        r->cover_epoch = start;
    }
    // 连续录像只在首选时间取图。
    // 事件模式为缺口或截图失败保留一次重试。
    if (r->cover_attempts >= (r->event ? 2u : 1u)) return 0;
    ++r->cover_attempts;
    // 必须先清除上一轮完成信号。
    // 仅当线程创建成功才登记等待义务。
    atomic_store(&r->snapshot_done,false);
    int rc = pthread_create(&r->snapshot,NULL,cubee_snapshot_worker,r);
    if (!rc) r->snapshot_started = true;
    return -rc;
}

// 录制时每个逻辑录像只取一张封面。采集可能领先写入，暂存到覆盖已经可见。
// 事件跨物理段时保留候选，直到其 PTS 属于一个真实分片。
int cubee_store_cover(struct cubee_recorder *r, const struct cubee_index *x)
{
    // 写者独占当前逻辑录像封面状态。
    // 禁用和已保存都无需访问采集服务。
    if (!r->opt.cover || EQ(r->cover_id,x->logical)) return 0;
    int wait = cubee_cover_wait(r,x->complete);
    if (wait == -EAGAIN) return wait;
    // 请求失败时可在下一次提交尝试补图。
    // 结束的文件不能再发起新请求。
    if (!r->jpeg) {
        if (x->complete) return wait;
        int rc = cubee_cover_schedule(r,x->capture);
        return rc ? rc : wait ? wait : -EAGAIN;
    }
    // 采集服务可能已经进入下一分片。
    // 尚未录到对应时间时保留候选。
    if (r->jpeg_pts >= x->capture+(uint64_t)(x->end-x->start)) return -EAGAIN;
    int rc = 0;
    // 真正落盘前同时检查时间和图像边界。
    // 过期或损坏的候选直接释放。
    if (!cubee_contains(x,r->jpeg_pts) || !cubee_jpeg(r->jpeg,r->jpeg_size)) rc = -EBADMSG;
    if (!rc) {
        struct cubee_cover c = {.size=r->jpeg_size,.pts=r->jpeg_pts,.privacy_epoch=r->opt.privacy_epoch};
        // 本地图片用物理身份定位。
        // 网络授权使用跨文件稳定的逻辑身份。
        strcpy(c.file_id,x->id);
        strcpy(c.recording_id,x->logical);
        char name[64];
        snprintf(name,sizeof(name),"%s.jpg",x->id);
        // 摘要用于验证稍后上传的仍是相同字节。
        // 先保存图片再发布可消费的状态。
        rc = cubee_digest(r->jpeg,r->jpeg_size,c.sha256);
        if (!rc) rc = cubee_save(&r->dir,name,r->jpeg,r->jpeg_size,false);
        if (!rc) rc = cubee_cover_write(&r->dir,&c);
        // 只有两个文件均成功才阻止重复截图。
        // 失败时让后续分片根据预算决定是否重试。
        if (!rc) {
            strcpy(r->cover_id,x->logical);
            cubee_cover_touch(&r->dir,x->id);
        }
    }
    // 同步保存结束后不再需要内存中的副本。
    // 指针清空后才允许下一线程接收新图片。
    free(r->jpeg);
    r->jpeg = NULL;
    return rc;
}

// 一个设备只有当前挂载的本地槽。连接切换时复用候选顺序，换卡时重新发现。
// poll 保证同时只有一个轮询者。写者只用 lock 通知新增，不在此锁内等待磁盘。
// 取出候选时先从队列移除，期间发生的回收通知会把同一身份重新加入。
static struct {
    pthread_mutex_t lock, poll;
    char identity[128];
    uint64_t mount;
    // entries 只存储文件身份，正文在真正发送前重新读取。
    // cursor 循环前进，等待重试的封面不会挡住其他任务。
    struct cubee_list entries;
    size_t cursor;
    bool loaded, dirty;
} cubee_covers = {.lock=PTHREAD_MUTEX_INITIALIZER,.poll=PTHREAD_MUTEX_INITIALIZER};

// 追加新身份或回收通知。首次扫描或换卡前由持久目录提供事实。
// 扩容失败时让下一轮从目录重建，不允许因通知丢失永远跳过一张图。
void cubee_cover_touch(const struct cubee_directory *dir, const char *id)
{
    pthread_mutex_lock(&cubee_covers.lock);
    // 旧写者的通知不能改变已经切换的新卡列表。
    // 尚未完成首次扫描时仅标记扫描失效。
    if (dir->mount_id != cubee_covers.mount || !EQ(cubee_covers.identity,dir->identity)) goto done;
    if (!cubee_covers.loaded) { cubee_covers.dirty = true; goto done; }
    struct cubee_list *l = &cubee_covers.entries;
    // 已经排队的身份会在下次消费时重读，无需重复插入。
    // 在检查中的身份已移出队列，可以安全地重新加入。
    for (size_t i = 0; i < l->size; ++i) if (EQ(l->ids[i],id)) goto done;
    if (l->size == l->capacity) {
        // 历史数量与受管封面容量使用相同上限。
        // 溢出后释放过期项的工作交给新一轮目录发现。
        if (l->size >= MAX_HISTORY) { cubee_covers.loaded = false; goto done; }
        size_t cap = l->size ? l->size*2 : 16;
        if (cap > MAX_HISTORY) cap = MAX_HISTORY;
        // 缓冲按真实积压大小增长。
        // 分配失败仍需保留旧地址以便后续统一释放。
        void *rows = realloc(l->ids,cap*sizeof(*l->ids));
        if (!rows) { cubee_covers.loaded = false; goto done; }
        l->ids = rows;
        l->capacity = cap;
    }
    strcpy(l->ids[l->size++],id);
done:
    pthread_mutex_unlock(&cubee_covers.lock);
}

// 在新挂载首次使用时一次性建立有界清单。
// 扫描期间发生新增或删除时丢弃旧扫描结果，下一轮再读稳定目录。
static int cubee_cover_scan(struct cubee_directory *dir, size_t *count)
{
    int rc = 0;
    pthread_mutex_lock(&cubee_covers.lock);
    // 比较挂载序号和存储层确认的卷身份。
    // 同一路径的新挂载不能继承旧进度。
    if (dir->mount_id != cubee_covers.mount || !EQ(cubee_covers.identity,dir->identity))
        cubee_covers.loaded = false;
    if (!cubee_covers.loaded) {
        // 扫描前释放旧列表，避免两代最大列表同时驻留。
        // 读取正文时没有借用此数组的指针。
        free(cubee_covers.entries.ids);
        cubee_covers.entries = (struct cubee_list){0};
        cubee_covers.mount = dir->mount_id;
        strcpy(cubee_covers.identity,dir->identity);
        cubee_covers.dirty = false;
        // 持有轮询锁时没有其他扫描者。写者仍可通过 dirty 标记通知变化。
        pthread_mutex_unlock(&cubee_covers.lock);
        struct cubee_list l = {.suffix=".cover"};
        rc = cubee_list_files(dir,&l);
        pthread_mutex_lock(&cubee_covers.lock);
        // 扫描期间发生新提交时目录结果可能不完整。
        // 返回可重试错误而非把半份清单永久缓存。
        if (!rc && cubee_covers.dirty) rc = -EAGAIN;
        if (!rc && l.size > MAX_HISTORY) rc = -E2BIG;
        if (rc) free(l.ids);
        else {
            cubee_covers.entries = l;
            cubee_covers.cursor = 0;
            cubee_covers.loaded = true;
        }
    }
    // 固定本轮的初始数量。
    // 后续新增任务不延长本次检查的预算。
    *count = cubee_covers.entries.size;
    pthread_mutex_unlock(&cubee_covers.lock);
    return rc;
}

// 即使视频已回收，也要重新投递未确认的冻结结果。
// 已完成或尚未到期的任务只检查索引存在性，不加载完整媒体信息。
static int cubee_cover_candidate(struct cubee_directory *d, const char *id, struct cubee_cover *out,
                                 bool *found, bool *again)
{
    int rc = cubee_cover_read(d,id,out);
    // 状态文件已被清理的候选无需再次登记。
    // 其他访问错误保留到下一轮确认。
    if (rc == -ENOENT) { *again = false; return 0; }
    if (rc) return rc;
    if (*out->result && !out->result_sent) { *found = true; return 0; }
    char name[80];
    if (out->done || out->next_at > cubee_record_now()/US) {
        struct cubee_file_stamp stamp;
        snprintf(name,sizeof(name),"%s.idx",id);
        // 退避期不能重新开始上传。
        // 已完成任务在媒体仍在时可以退出工作集。
        rc = cubee_directory_stamp(d,name,&stamp);
        if (!rc) { *again = !out->done; return 0; }
    } else {
        // 到期任务必须重新验证业务身份且媒体已经完成。
        // 暂未完成时继续排队，换卷后重新按新卡发现。
        struct cubee_index *x = NULL;
        rc = cubee_index_read(d,id,&x);
        if (!rc && !EQ(x->logical,out->recording_id)) rc = -ESTALE;
        *found = !rc && x->complete;
        cubee_index_free(x);
    }
    if (rc != -ENOENT) return rc;
    // 无正式媒体且没有待确认结果时清理旧文件。
    // 先移除图片，最后移除作为恢复入口的状态。
    snprintf(name,sizeof(name),"%s.jpg",id);
    rc = cubee_unlink(d,name);
    snprintf(name,sizeof(name),"%s.cover",id);
    if (!rc) rc = cubee_unlink(d,name);
    if (!rc) *again = false;
    return rc;
}

// 每轮最多检查八个候选，单次仅返回一个可执行任务。
// 已完成条目从工作集退出，后续回收时由写者重新通知清理。
int cubee_cover_next(const struct cubee_storage_options *o, struct cubee_cover *out)
{
    if (!out) return -EINVAL;
    struct cubee_directory d;
    int rc = cubee_storage_open(o,false,&d);
    if (rc) return rc;
    // 轮询互斥的范围覆盖获取目录清单和候选读取。
    // 返回后不跨网络请求持锁。
    pthread_mutex_lock(&cubee_covers.poll);
    size_t count = 0;
    bool found = false;
    rc = cubee_cover_scan(&d,&count);
    for (size_t i = 0; !rc && !found && i < count && i < 8; ++i) {
        char id[42];
        pthread_mutex_lock(&cubee_covers.lock);
        struct cubee_list *l = &cubee_covers.entries;
        // 首尾交换取出当前候选，轮询指针按原来的次序向前。
        // 网络处理不持有工作集的任何内存指针。
        if (cubee_covers.cursor >= l->size) cubee_covers.cursor = 0;
        size_t pos = cubee_covers.cursor++;
        strcpy(id,l->ids[pos]);
        --l->size;
        if (pos != l->size) memmove(l->ids[pos],l->ids[l->size],sizeof(*l->ids));
        pthread_mutex_unlock(&cubee_covers.lock);
        // 读取候选期间新通知可以先到达。
        // 重新入队通过身份去重，避免重复检查同一状态。
        bool again = true;
        rc = cubee_cover_candidate(&d,id,out,&found,&again);
        if (again) cubee_cover_touch(&d,id);
    }
    // 关闭目录后只移交复制后的封面状态。
    // 取不到可执行任务时明确区分正常等待和访问失败。
    pthread_mutex_unlock(&cubee_covers.poll);
    int closed = cubee_directory_close(&d);
    return rc ? rc : closed ? closed : found ? 0 : -ENOENT;
}

// 上传前重新确认原卡的实际媒体覆盖及图片摘要，绝不接受其他文件替换。
int cubee_cover_image(const struct cubee_storage_options *o, const struct cubee_cover *c, uint8_t **jpeg)
{
    // 图片读取入口不信任外部文件名。
    // 介质和任务身份在每次上传前重新核验。
    if (!c || !jpeg || !cubee_physical(c->file_id)) return -EINVAL;
    struct cubee_directory d;
    int rc = cubee_storage_open(o,false,&d);
    if (rc) return rc;
    struct cubee_index *x = NULL;
    // 只允许完成并覆盖截图时刻的媒体。
    // 拒绝通过有效图片替换另一个录像的截图。
    rc = cubee_index_read(&d,c->file_id,&x);
    if (!rc && (!x->complete || !EQ(x->logical,c->recording_id) || !cubee_contains(x,c->pts))) rc = -ESTALE;
    cubee_index_free(x);
    char name[80], *data = NULL;
    size_t n;
    // 按照原始物理身份读取受限 JPEG。
    // 声明大小和实际摘要均需一致。
    snprintf(name,sizeof(name),"%s.jpg",c->file_id);
    if (!rc) rc = cubee_read_file(&d,name,5242880,&data,&n);
    if (!rc && (n != c->size || !cubee_digest_equal(data,n,c->sha256) || !cubee_jpeg((uint8_t *)data,n))) rc = -EBADMSG;
    int closed = cubee_directory_close(&d);
    if (!rc) rc = closed;
    // 只有完整成功才移交图片所有权。
    // 验证或关闭失败时释放本次分配。
    if (rc) free(data);
    else *jpeg = (uint8_t *)data;
    return rc;
}

// 更新必须绑定同一张已保存的图片，不允许上传进度写入另一代卡。
int cubee_cover_update(const struct cubee_storage_options *o, const struct cubee_cover *c)
{
    if (!c || !cubee_physical(c->file_id)) return -EINVAL;
    struct cubee_directory d;
    int rc = cubee_storage_open(o,false,&d);
    if (rc) return rc;
    // 上次读取以后挂载可能发生变化。
    // 先比对原始身份、采集时间和摘要。
    struct cubee_cover prior;
    rc = cubee_cover_read(&d,c->file_id,&prior);
    // 上传进度不能为旧图补写新的隐私代际。
    if (!rc && (!EQ(prior.recording_id,c->recording_id) || prior.pts != c->pts ||
        prior.privacy_epoch != c->privacy_epoch || !EQ(prior.sha256,c->sha256))) rc = -ESTALE;
    // 仅覆盖状态文件，不改变原图。
    // 写入错误优先于随后关闭的错误。
    if (!rc) rc = cubee_cover_write(&d,c);
    int closed = cubee_directory_close(&d);
    return rc ? rc : closed;
}
