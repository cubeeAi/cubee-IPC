// 临时 COS 授权只驻留在当前工作线程内存，校验在任何外部网络请求之前完成。
// 录像封面和通知图片共用授权校验与 PUT 实现。
// 签名信息随授权文档一起释放，持久状态只记录资源引用和重试事实。
// 调用方不会向此处交付未校验长度的图片。
#include "private.h"
#include <curl/curl.h>
#include <strings.h>
#include <sys/random.h>

#define GET(v,k) yyjson_obj_get(v,k)

// 只允许本机白名单精确匹配的 HTTPS 桶端点。
// 限定 authority 为原始域名及可选的 443，拒绝用户信息、反斜杠及重定向。
// 不解析跳转后的新域名。
// 桶名来自已经通过格式检查的本地配置。
// 比较原始字节，拒绝依赖额外解析规则的地址。
static bool cubee_host(const char *url, const struct cubee_config *cfg, char host[258])
{
    // 片段、反斜杠和空白会造成不同 URL 解析器理解不一致。
    // 先拒绝这些形式再提取目标。
    if (!url || strncmp(url,"https://",8) || strpbrk(url,"#\\\r\n\t ")) return false;
    url += 8;
    // 查询参数属于签名的一部分，不参与桶名匹配。
    // 路径中的斜杠也不属于 authority。
    size_t n = strcspn(url,"/?");
    if (!n || n>257) return false;
    // 输出保留显式端口。
    // 后续若存在签名 Host 头，需要和此值完全一致。
    memcpy(host,url,n);
    host[n] = 0;
    for (unsigned i = 0; i < cfg->host_count; ++i) {
        const char *allowed = cfg->allowed_hosts[i];
        // 域名比较后只允许结尾或标准 HTTPS 端口。
        // 不能把相同前缀的其他后缀域名视为同一个桶。
        size_t len = strlen(allowed);
        if (n >= len && !memcmp(host,allowed,len) && (!host[len] || !strcmp(host+len,":443")))
            return true;
    }
    return false;
}

// 平台签名头必须唯一，且不得改变对象大小、类型、目标主机及 HTTP 传输语义。
// 校验所使用的 JPEG 长度来自经过本地完整性检查的文件。
// 所有字段在网络操作前完成校验。
// 返回已过期和结构错误两类结果，供上层决定是否更换请求身份。
int cubee_grant_check(yyjson_val *g,const struct cubee_config *cfg,size_t size)
{
    // mediaRef 会持久化到卡上，不能接受带查询参数的地址。
    // 上传 URL 只借用当前响应文档中的字符串。
    const char *ref = cubee_text(g,"mediaRef",256);
    const char *url = cubee_text(g,"uploadUrl",16384);
    const char *expires = cubee_text(g,"expiresAt",64);
    char host[258], length[32];
    int64_t expiry;
    yyjson_val *headers = GET(g,"headers");
    // 只支持固定 PUT 方法。
    // 响应中不能额外声明传输目标或其他执行动作。
    // 过期时刻按带时区的绝对时间解析。
    if (!CUBEE_KEYS(g,"mediaRef","uploadUrl","method","headers","expiresAt") ||
        !ref || !*ref || strstr(ref,"://") || strpbrk(ref,"?\r\n") ||
        !yyjson_equals_str(GET(g,"method"),"PUT") || !cubee_host(url,cfg,host) ||
        !yyjson_is_arr(headers) || yyjson_arr_size(headers)>16 || cubee_timestamp(expires,&expiry))
        return -EINVAL;
    struct timespec now;
    // 授权有效性需要比较真实 UTC，不能使用开机单调时间。
    // 无法确认当前时间时不执行上传。
    if (clock_gettime(CLOCK_REALTIME,&now)) return -errno;
    if (expiry <= (int64_t)now.tv_sec*1000000 + now.tv_nsec/1000) return -ETIME;
    // 以实际图片长度构造唯一十进制文本。
    // 拒绝与签名值不一致的大小。
    snprintf(length,sizeof(length),"%zu",size);
    const char *names[16];
    size_t i,n;
    yyjson_val *h;
    // 进入循环前已拒绝超出上限的头部数量。
    // 每次只保存名称指针，文档仍持有原始值。
    yyjson_arr_foreach(headers,i,n,h) {
        const char *k = cubee_text(h,"name",128), *v = cubee_text(h,"value",8192);
        // 名称限定为单个 HTTP 字段名。
        // 头部值中的换行可能注入额外字段，必须在拼接前拒绝。
        if (!CUBEE_KEYS(h,"name","value") || !k || !*k || !v || strpbrk(v,"\r\n")) return -EINVAL;
        for (const unsigned char *p=(const unsigned char *)k; *p; ++p)
            if (*p<33 || *p>126 || strchr("()<>@,;:\\\"/[]?={}",*p)) return -EINVAL;
        // 同名头不允许通过大小写变体重复出现。
        // 上限只有十六项，直接逐一比较即可。
        for (size_t j = 0; j < i; ++j) if (!strcasecmp(names[j],k)) return -EINVAL;
        names[i] = k;
        // 类型和长度由本机决定。
        // Host 不允许把验过的目标改为另一个虚拟主机。
        // 逐跳传输头由 HTTP 实现负责。
        if ((!strcasecmp(k,"Content-Length") && strcmp(v,length)) ||
            (!strcasecmp(k,"Content-Type") && strcmp(v,"image/jpeg")) ||
            (!strcasecmp(k,"Host") && strcmp(v,host)) ||
            !strcasecmp(k,"Connection") || !strcasecmp(k,"Transfer-Encoding")) return -EINVAL;
    }
    return 0;
}

// 只需要 HTTP 状态，响应正文不写控制台或磁盘。
// 若对端持续发送无关信息，在四 KiB 预算用完时主动中止。
// 上传成功只需状态码。
// 响应内容没有业务消费方，不进入持久文件。
static size_t cubee_discard(char *p,size_t size,size_t n,void *ctx)
{
    (void)p;
    size_t *remaining = ctx;
    // 先除再比较防止乘法溢出。
    // 返回零会让传输库停止继续接收。
    if (size && n > *remaining/size) return 0;
    *remaining -= size*n;
    return size*n;
}

// 连接撤销和格式化期间不继续发送封面。
// 进度回调只读取任务停止和维护状态。
// 不得在这里等待卡操作或执行 MQTT 请求。
static int cubee_cancel(void *ctx,curl_off_t a,curl_off_t b,curl_off_t c,curl_off_t d)
{
    (void)a; (void)b; (void)c; (void)d;
    struct cubee_reports *r = ctx;
    // 授权等待和实际上传期间都可能撤销通知，不能继续发送旧图。
    return atomic_load(&r->stop) || cubee_maintenance_formatting(r->jobs) ||
        (r->uploading && r->uploading->notice.policy!=cubee_alerts_policy(r->alerts));
}

// 直接通过 TLS 上传一次，禁止代理和跳转。上传地址不能作为错误文本输出。
// 请求使用现有 JPEG 缓冲，整个 curl 调用结束后才由调用者释放。
// 返回值只包含预定义的稳定错误码。
// 不能将带签名的地址或 HTTP 正文写入设备日志。
static const char *cubee_put(struct cubee_reports *r,yyjson_val *g,const uint8_t *jpeg,size_t size)
{
    // 授权可能在写入本地状态期间过期。
    // 实际请求之前需要再次确认期限。
    if (cubee_grant_check(g,r->cfg,size)) return "UPLOAD_URL_INVALID";
    CURL *c = curl_easy_init();
    if (!c) return "UPLOAD_REQUEST_FAILED";
    // JPEG 类型始终固定。
    // 即使签名未包含类型字段，仍要设置请求内容类型。
    struct curl_slist *headers = curl_slist_append(NULL,"Content-Type: image/jpeg");
    const char *reason = "UPLOAD_REQUEST_FAILED";
    if (!headers) goto done;
    size_t i,n,remaining = 4096;
    yyjson_val *h;
    yyjson_arr_foreach(GET(g,"headers"),i,n,h) {
        const char *k = yyjson_get_str(GET(h,"name")), *v = yyjson_get_str(GET(h,"value"));
        // 内容长度由 curl 根据明确的字节数生成。
        // 重复添加同名签名头会使不同服务端产生歧义。
        if (!strcasecmp(k,"Content-Type") || !strcasecmp(k,"Content-Length")) continue;
        char *line = NULL;
        // 空值采用 curl 的显式空头语法。
        // 普通头使用标准名称和值形式。
        if (asprintf(&line,*v ? "%s: %s" : "%s;%s",k,v)<0) goto done;
        // 追加成功后列表持有副本。
        // 分配失败时保留旧列表地址供统一释放。
        struct curl_slist *next = curl_slist_append(headers,line);
        free(line);
        if (!next) goto done;
        headers = next;
    }
    // 任一关键选项无法设置都终止本次申请。
    // 保持 TLS 证书与主机名的默认强校验。
    if (curl_easy_setopt(c,CURLOPT_URL,yyjson_get_str(GET(g,"uploadUrl"))) ||
        // 固件构建已关闭代理支持，设置 CURLOPT_PROXY 会被裁剪版 curl 拒绝。
        // 板端公有根证书由现有系统配置提供，不能用 MQTT 私有根代替。
        curl_easy_setopt(c,CURLOPT_CAINFO,*r->cfg->livekit.ca_cert_file ?
            r->cfg->livekit.ca_cert_file : CUBEE_CA_BUNDLE) ||
        // 签名只覆盖原始目标。
        // 禁止跟随响应中的新地址或切换到其他协议。
        curl_easy_setopt(c,CURLOPT_FOLLOWLOCATION,0L) ||
        curl_easy_setopt(c,CURLOPT_PROTOCOLS_STR,"https") || curl_easy_setopt(c,CURLOPT_NOSIGNAL,1L) ||
        // 建连和总传输各自设定最长时间。
        // 工作线程退出不会无限等待远端。
        curl_easy_setopt(c,CURLOPT_CONNECTTIMEOUT,5L) || curl_easy_setopt(c,CURLOPT_TIMEOUT,20L) ||
        curl_easy_setopt(c,CURLOPT_HTTPHEADER,headers) || curl_easy_setopt(c,CURLOPT_CUSTOMREQUEST,"PUT") ||
        // 图片可能含有零字节，必须显式指定整个载荷长度。
        // curl 只借用缓冲区，不接管其生命周期。
        curl_easy_setopt(c,CURLOPT_POSTFIELDS,jpeg) || curl_easy_setopt(c,CURLOPT_POSTFIELDSIZE,(long)size) ||
        curl_easy_setopt(c,CURLOPT_WRITEFUNCTION,cubee_discard) || curl_easy_setopt(c,CURLOPT_WRITEDATA,&remaining) ||
        curl_easy_setopt(c,CURLOPT_NOPROGRESS,0L) || curl_easy_setopt(c,CURLOPT_XFERINFOFUNCTION,cubee_cancel) ||
        curl_easy_setopt(c,CURLOPT_XFERINFODATA,r)) goto done;
    // 网络库成功只说明完成 HTTP 交换。
    // 仅最终的成功状态码表示对象已经接收。
    CURLcode err = curl_easy_perform(c);
    long code = 0;
    if (err == CURLE_OPERATION_TIMEDOUT) reason = "UPLOAD_TIMEOUT";
    else if (err || curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&code)) reason = "UPLOAD_FAILED";
    else reason = code>=200 && code<300 ? "" : "UPLOAD_HTTP_ERROR";
// 不论哪一步失败，释放头列表和本次独立句柄。
// 不能跨任务复用包含旧授权的传输状态。
done:
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    return reason;
}

// 任务与结果是两个不同的业务消息，各自使用独立随机 ID。
// 同一上传请求重试时保留旧身份，明确过期后才重新生成。
// 随机源返回短读时直接失败。
// 不能用不完整随机字节生成操作身份。
static int cubee_cover_id(char id[65])
{
    unsigned char raw[16];
    if (getrandom(raw,sizeof(raw),0)!=sizeof(raw)) return -EIO;
    strcpy(id,"cover-");
    for (size_t i=0; i<16; ++i) snprintf(id+6+2*i,3,"%02x",raw[i]);
    return 0;
}

// 两种图片共用同一结果信封。用途决定唯一关联字段，绝不传输签名或临时请求头。
// 冻结后仅按原字节重投。外部资源引用交给 JSON 写入器转义。
static int cubee_image_result(char *wire,size_t capacity,bool notice,const char *identity,
                              const char *reason,const char *ref)
{
    char id[65];
    struct timespec now;
    // 业务事件采用独立随机消息身份。
    // 时间戳使用平台要求的毫秒 UTC。
    if (cubee_cover_id(id) || clock_gettime(CLOCK_REALTIME,&now)) return -EIO;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    if (!d) return -ENOMEM;
    yyjson_mut_val *o = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d,o);
    yyjson_mut_val *p = yyjson_mut_obj_add_obj(d,o,"params");
    // 成功只携带媒体引用，失败只携带原因。
    // 临时签名和上传请求头不能进入结果。
    bool ok = yyjson_mut_obj_add_str(d,o,"eventId","mediaUploadCompleted") &&
        yyjson_mut_obj_add_str(d,o,"messageId",id) && yyjson_mut_obj_add_str(d,o,"eventType","info") &&
        yyjson_mut_obj_add_sint(d,o,"timestamp",(int64_t)now.tv_sec*1000+now.tv_nsec/1000000) &&
        yyjson_mut_obj_add_str(d,p,notice ? "detectionId" : "recordingId",identity) &&
        yyjson_mut_obj_add_str(d,p,"mediaType",notice ? "notificationImage" : "thumbnail") &&
        yyjson_mut_obj_add_str(d,p,"status",*reason ? "failure" : "success") &&
        yyjson_mut_obj_add_str(d,p,*reason ? "reason" : "mediaRef",*reason ? reason : ref);
    size_t len;
    char *result = ok ? yyjson_mut_write(d,0,&len) : NULL;
    yyjson_mut_doc_free(d);
    if (!result) return -ENOMEM;
    // 先核对持久状态字段容量再整体替换。
    // 过大正文不能截断为不可重放的 JSON。
    if (len>=capacity) { free(result); return -EMSGSIZE; }
    memcpy(wire,result,len+1);
    free(result);
    return 0;
}

// 返回值表示结果能否编码。上传失败也有合法的失败报文，此时告警降级为文字。
int cubee_picture_result(struct cubee_picture *p,const char *reason,const char *ref)
{
    int rc = cubee_image_result(p->result,sizeof(p->result),true,p->notice.detection,reason,ref);
    p->uploaded = !rc && !*reason;
    return rc;
}

// 录像封面沿用原有持久化结果与退避规则。
int cubee_cover_result(struct cubee_cover *c,const char *reason)
{
    int rc = cubee_image_result(c->result,sizeof(c->result),false,c->recording_id,reason,c->media_ref);
    if (rc) return rc;
    time_t now = time(NULL);
    if (now==(time_t)-1) return -EIO;
    // 新生成的结果尚未经过 MQTT 确认。
    // 失败最多尝试三次，后续按次数退避。
    c->result_sent = false;
    c->attempts++;
    c->done = !*reason || c->attempts>=3 || !strcmp(reason,"PRIVACY_POLICY_CHANGED");
    c->next_at = now + c->attempts*30;
    return 0;
}

// 每张通知图片只绑定当前检测。超时复用申请身份，过期后才重新申请。
// 申请和 PUT 合计最多三轮，旧许可、无效目的地和明确拒绝均不重试。
int cubee_picture_upload(struct cubee_reports *r,struct cubee_picture *p)
{
    const char *reason = "UPLOAD_URL_UNAVAILABLE";
    char body[512], id[65] = "", ref[257] = "";
    for (unsigned i = 0; i < 3; ++i) {
        // 已经关闭的通知不能因重连或再次设置 rich 而复活。
        if (atomic_load(&r->stop)) { reason = "UPLOAD_INTERRUPTED"; break; }
        if (p->notice.policy!=cubee_alerts_policy(r->alerts)) { reason = "PRIVACY_POLICY_CHANGED"; break; }
        if (!*id) {
            // 检测标识只来自本机生成器，不能借申请把外部字段拼进 JSON。
            if (cubee_cover_id(id)) { reason = "UPLOAD_REQUEST_FAILED"; break; }
            int n = snprintf(body,sizeof(body),"{\"schemaVersion\":1,\"type\":\"getMediaUploadUrl\","
                "\"reqId\":\"%s\",\"ts\":%lld,\"payload\":{\"detectionId\":\"%s\","
                "\"mediaType\":\"notificationImage\",\"fileName\":\"notification.jpg\","
                "\"contentType\":\"image/jpeg\",\"size\":%zu}}",
                id,(long long)time(NULL),p->notice.detection,p->size);
            if (n<=0 || (size_t)n>=sizeof(body)) { reason = "UPLOAD_REQUEST_FAILED"; break; }
        }
        yyjson_doc *doc = NULL;
        int rc = cubee_submit(r,body,id,&doc);
        if (rc==-ETIMEDOUT) { reason = "UPLOAD_TIMEOUT"; continue; }
        if (rc) { reason = "UPLOAD_INTERRUPTED"; break; }
        yyjson_val *obj = yyjson_doc_get_root(doc), *g = GET(obj,"payload");
        bool retry = false;
        // 未获得业务授权绝不发起 PUT。地址和请求头只在当前文档存活期间使用。
        if (!yyjson_is_true(GET(obj,"ok")) || !yyjson_equals_str(GET(obj,"code"),"DONE")) {
            reason = "UPLOAD_URL_UNAVAILABLE";
        } else if ((rc=cubee_grant_check(g,r->cfg,p->size))==-ETIME) {
            *id = *ref = 0;
            reason = "UPLOAD_URL_EXPIRED";
            retry = true;
        } else if (rc) reason = "UPLOAD_URL_INVALID";
        else if (*ref && strcmp(ref,yyjson_get_str(GET(g,"mediaRef")))) reason = "UPLOAD_RESOURCE_CONFLICT";
        else {
            strcpy(ref,yyjson_get_str(GET(g,"mediaRef")));
            // 与遮挡配置提交互斥。等待锁和等待授权都可能跨越一次策略切换。
            struct cubee_cover policy = {.privacy_epoch=p->privacy};
            cubee_cover_policy_begin();
            if (!cubee_cover_current(&policy) || p->notice.policy!=cubee_alerts_policy(r->alerts))
                reason = "PRIVACY_POLICY_CHANGED";
            else {
                r->uploading = p;
                reason = cubee_put(r,g,p->jpeg,p->size);
                r->uploading = NULL;
                retry = !strcmp(reason,"UPLOAD_TIMEOUT") || !strcmp(reason,"UPLOAD_FAILED");
            }
            cubee_cover_policy_release();
        }
        yyjson_doc_free(doc);
        if (!retry) break;
    }
    return cubee_picture_result(p,reason,ref);
}

// 申请、保存引用、上传、保存结果依次执行。只有持久化成功后才向桶发送数据。
// 已授权的资源引用不可被重试响应静默替换。
// 更新请求身份之前先判断旧授权是否已明确过期。
// 重试期间保留同一录像关联。
int cubee_upload(struct cubee_reports *r, struct cubee_cover *c, uint8_t *jpeg)
{
    const struct cubee_storage_options *o = &r->cfg->recording.storage;
    int64_t us;
    // 新身份必须在申请授权前持久化。
    // 设备重启后仍能复用同一次申请的请求时间。
    if (!*c->request_id || (!cubee_timestamp(c->expires_at,&us) && us/1000000<=time(NULL))) {
        if (cubee_cover_id(c->request_id)) return -EIO;
        c->request_ts = time(NULL);
        *c->media_ref = *c->expires_at = 0;
        if (cubee_cover_update(o,c)) return -EIO;
    }
    // 两个 ID 限制为录像文件标识和由本机生成的随机标识。
    // 固定模板中只允许可信字符集。
    // 卡上的历史标识不能改变 JSON 结构。
    const char *safe = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.";
    if (c->recording_id[strspn(c->recording_id,safe)] || c->request_id[strspn(c->request_id,safe)])
        return -EINVAL;
    char body[512];
    int n = snprintf(body,sizeof(body),"{\"schemaVersion\":1,\"type\":\"getMediaUploadUrl\","
        "\"reqId\":\"%s\",\"ts\":%lld,\"payload\":{\"recordingId\":\"%s\",\"mediaType\":\"thumbnail\","
        "\"fileName\":\"cover.jpg\",\"contentType\":\"image/jpeg\",\"size\":%zu}}",
        c->request_id,(long long)c->request_ts,c->recording_id,c->size);
    if (n<=0 || (size_t)n>=sizeof(body)) return -EMSGSIZE;
    yyjson_doc *doc = NULL;
    // 只有等待超时才沿用相同正文重投。
    // 不能将上传请求的传输确认当作业务授权。
    for (unsigned attempt=0; attempt<3; ++attempt)
        if (cubee_submit(r,body,c->request_id,&doc)!=-ETIMEDOUT) break;
    yyjson_val *obj = yyjson_doc_get_root(doc), *g = GET(obj,"payload");
    const char *reason = "UPLOAD_URL_UNAVAILABLE";
    // 平台成功才允许继续检查目标地址和凭据。
    // 拒绝授权时不尝试访问桶。
    if (yyjson_is_true(GET(obj,"ok")) && yyjson_equals_str(GET(obj,"code"),"DONE")) {
        int rc = cubee_grant_check(g,r->cfg,c->size);
        const char *ref = yyjson_get_str(GET(g,"mediaRef"));
        // 已过期回复仅保留时间用于下次申请。
        // 若平台返回另一个资源引用必须中止原任务。
        if (rc==-ETIME) {
            strcpy(c->expires_at,yyjson_get_str(GET(g,"expiresAt")));
            reason = "UPLOAD_URL_EXPIRED";
        } else if (!rc && *c->media_ref && strcmp(c->media_ref,ref)) reason = "UPLOAD_RESOURCE_CONFLICT";
        else if (!rc) {
            strcpy(c->media_ref,ref);
            strcpy(c->expires_at,yyjson_get_str(GET(g,"expiresAt")));
            // 持久状态必须先绑定本次授权，再向远端发送图片。
            // 写入失败时不能在未知状态下继续上传。
            if (!cubee_cover_update(o,c)) {
                // 授权等待期间可能已切换策略，在发送首字节前再验证并与提交互斥。
                cubee_cover_policy_begin();
                reason = cubee_cover_current(c) ? cubee_put(r,g,jpeg,c->size) : "PRIVACY_POLICY_CHANGED";
                cubee_cover_policy_release();
            }
        }
    }
    // 在工作线程结束前释放含签名的临时文档。
    // 会话取消时保留原进度供下次恢复。
    yyjson_doc_free(doc);
    if (atomic_load(&r->stop)) return -ECANCELED;
    return cubee_cover_result(c,reason);
}
