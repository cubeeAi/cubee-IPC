// 只替换采集、MQTT 发包和 HTTP 执行边界。使用真实队列、工作线程、授权解析和结果编码。
// 人工图像仅含尺寸和边界标记，不将任何内容送出本机。
#define _POSIX_C_SOURCE 200809L
#include "../private.h"
#include "cubee_capture.h"
#include <assert.h>
#include <curl/curl.h>
#include <stdarg.h>

// 白名单和虚构签名必须命中同一 authority，保证成功路径不会被目标校验提前拦下。
#define HOST "test-0.cos.test-region.myqcloud.com"
static atomic_uint captures, uploads; // 分别由截图和上传工作者递增，主线程在收到终态后检查。
// 在 HTTP 调用中间停住上传工作者，确认主体发送完成前没有发出告警。
static atomic_bool hold_put, entered_put;
static atomic_bool fail_capture, fail_upload; // 仅注入设备和服务端错误，策略变更通过正式入口执行。
// 故障注入选择授权等待期间的真实状态切换，不在包装函数里伪造校验结论。
enum cubee_change_test { KEEP, SWITCH_MODE, COVER_CHANGED, DISABLE_CAMERA };
// 两个发送入口均由主线程调用，回调里不反向取得报告锁。
static char wire[4096]; // 只保存最后一次发送，跨消息比较须先取副本。
static unsigned sender; // 零表示本轮尚无发送，防止断言误读上一包。

// 返回可辨识的测试时钟和最小 JPEG 帧头，生产采集接口移交所有权。
int __wrap_cubee_capture_snapshot(struct cubee_capture *c,uint64_t *pts,uint8_t **jpeg,size_t *size)
{
    (void)c;
    // 把失败的尝试也计入，便于发现文字模式意外触发截图。
    atomic_fetch_add(&captures,1);
    if (atomic_load(&fail_capture)) return -EIO; // 失败路径不能要求调用者释放图像。
    // SOF 声明单分量、八位样本和 64×64 尺寸，供真实头部校验读取。
    // 这些字节没有完整压缩数据，测试不涉及 JPEG 解码。
    const uint8_t frame[] = {255,216,255,192,0,11,8,0,64,0,64,1,1,17,0,255,217};
    *pts = 123000; // 距合成检测时钟仅三毫秒，必须落在截图允许范围内。
    *size = sizeof(frame);
    *jpeg = malloc(*size); // 按生产所有权转移，泄漏和重复释放可由 ASan 检出。
    assert(*jpeg);
    memcpy(*jpeg,frame,*size);
    return 0;
}

// TLS 端点已由真实逻辑完成检查，这里截断最终网络操作。
CURLcode __wrap_curl_easy_perform(CURL *curl)
{
    assert(curl);
    // 在真正会发送字节的位置计数，避免仅按最终错误码判断是否泄露旧图。
    atomic_fetch_add(&uploads,1);
    atomic_store(&entered_put,true); // 只有到达真实 PUT 边界后，主线程才开始检查告警队列。
    // 仅测试线程能放行。设置等待上限，断言失败也不会永久阻塞测试。
    for (int i=0; i<2000 && atomic_load(&hold_put); ++i)
        nanosleep(&(struct timespec){.tv_nsec=1000000},NULL);
    assert(!atomic_load(&hold_put));
    return CURLE_OK;
}

// 只有真实 HTTP 2xx 才允许进入成功分支，模拟服务端错误验证失败报文。
CURLcode __wrap_curl_easy_getinfo(CURL *curl,CURLINFO info,...)
{
    // 限制包装范围。如果生产实现新增其他查询，不能把不同类型的指针当作状态码。
    assert(curl && info==CURLINFO_RESPONSE_CODE);
    va_list ap;
    va_start(ap,info);
    *va_arg(ap,long *) = atomic_load(&fail_upload) ? 403 : 200; // 传输成功也可能收到业务拒绝。
    va_end(ap);
    return CURLE_OK;
}

// 以不同传输标记区分申请通道和告警通道，不生成虚假的响应或确认。
unsigned __wrap_cubee_mqtt_room(const struct cubee_mqtt *client)
{
    (void)client;
    return 1; // 固定留一个窗口位置，不依赖真实客户端对象。
}

// 复制发送时的完整字节串，支持断线前后逐字节比对。
int __wrap_cubee_mqtt_send(struct cubee_mqtt *client,enum cubee_topic topic,const void *data,size_t n,unsigned tag)
{
    (void)client;
    // 未确认前若同一轮重复提交，第二次不能覆盖首次发送证据。
    assert(n<sizeof(wire) && !sender);
    assert((tag==1 && topic==CUBEE_EVENT) || (tag==2 && topic==CUBEE_REQUEST)); // 验证发出的 Topic 与确认路径配套。
    sender = tag;
    memcpy(wire,data,n);
    wire[n] = 0; // MQTT 长度不含字符串结尾。
    return 0;
}

// 主线程只等选定通道，避免模拟授权响应早于正式申请。
static void cubee_wait_wire(struct cubee_reports *r,unsigned tag)
{
    sender = 0;
    // 轮询给抓拍和上传工作者留出调度时间，超时作为失败，避免测试无限等待。
    for (int i=0; i<2000 && !sender; ++i) {
        if (tag==1) assert(!cubee_alerts_poll(r,NULL,1)); // 告警消费者不能依赖封面申请完成。
        else assert(!cubee_reports_poll(r,NULL,2)); // 申请路径也负责交接新图唤醒。
        if (!sender) nanosleep(&(struct timespec){.tv_nsec=1000000},NULL);
    }
    // 先解析完整正文，避免仅匹配关键字时漏掉截断、非法转义或多余逗号。
    assert(sender==tag);
    yyjson_doc *d = yyjson_read(wire,strlen(wire),0);
    assert(d);
    yyjson_doc_free(d);
}

// 只授权与请求中同一侦测关联的通知图。用业务响应先于 PUBACK 验证双重等待。
// 使用静态测试域名和虚构资源身份，不接触生产存储。
static void cubee_grant(struct cubee_reports *r,const char *detection)
{
    // 申请里只允许检测身份。检测号与录像号即使碰巧相同也不能混用字段。
    assert(strstr(wire,"notificationImage") && strstr(wire,detection) && !strstr(wire,"recordingId"));
    assert(strstr(wire,"\"size\":17") && strstr(wire,"image/jpeg")); // 不把本地 PTS 前缀计入上传长度。
    yyjson_doc *d = yyjson_read(wire,strlen(wire),0);
    // 从收到的正文提取真实随机请求号，不假定生成器格式或全局种子。
    const char *id = cubee_text(yyjson_doc_get_root(d),"reqId",64);
    assert(id);
    // 业务响应与真实请求号配对。远期过期时间与主机当前时区无关。
    char json[768];
    int n = snprintf(json,sizeof(json),"{\"schemaVersion\":1,\"type\":\"getMediaUploadUrl\","
        "\"reqId\":\"%s\",\"ts\":1,\"ok\":true,\"code\":\"DONE\",\"payload\":{"
        "\"mediaRef\":\"item\",\"method\":\"PUT\",\"uploadUrl\":\"https://" HOST "/notice.jpg\","
        "\"headers\":[{\"name\":\"Content-Type\",\"value\":\"image/jpeg\"}],"
        "\"expiresAt\":\"2099-01-01T00:00:00Z\"}}",id);
    assert(n>0 && (size_t)n<sizeof(json)); // 先检查响应长度，避免解析未初始化的尾部。
    yyjson_doc_free(d);
    struct cubee_message msg = {CUBEE_RESPONSE,(uint8_t *)json,(size_t)n,1}; // 模拟已获得 MQTT 包号的下行发布。
    cubee_reports_response(r,&msg); // 响应文档的副本归后台线程所有。
    cubee_reports_confirm(r); // 只有专属可靠回执才能释放申请等待。
}

// 模拟已经通过跨帧确认的首次命中，验证没有录像号也能创建告警。
static void cubee_trigger(struct cubee_alerts *a,const char *id)
{
    // 每次命中冻结当时的代际，后续测试仅切换配置，不回写该副本。
    struct cubee_notice v = {.policy=cubee_alerts_policy(a),.target="person",.pts=120000};
    strcpy(v.detection,id);
    // 事件录像的第一帧允许没有 recordingId，空字符串必须在编码时省略。
    cubee_alerts_push(a,&v,"2026-12-27T08:00:00.123Z","");
}

// 只有当前检测的上传结果收到传输确认后，才能出现这一条告警。
// 失败路径也要核对原始时间、身份和图片标志，避免把失败结果当成新的触发。
static void cubee_check_alert(struct cubee_reports *r,const char *id,bool image)
{
    cubee_wait_wire(r,1);
    assert(strstr(wire,"detectionTriggered") && strstr(wire,id));
    assert(strstr(wire,"2026-12-27T08:00:00.123Z") && !strstr(wire,"recordingId"));
    // 两个分支都要求布尔字段明确出现，缺失字段会掩盖错误的降级路径。
    assert(strstr(wire,image ? "\"imageExpected\":true" : "\"imageExpected\":false"));
    cubee_alerts_confirm(r);
    // 每次侦测只提醒一次，后续轮询不能残留第二个告警或结果。
    sender = 0;
    assert(!cubee_alerts_poll(r,NULL,1) && !sender);
}

// 覆盖成功、HTTP 拒绝、授权期间策略变化和未获得 JPEG 四种时序。
static void cubee_test_image(struct cubee_reports *r,const char *id,const char *failure,enum cubee_change_test change)
{
    cubee_alerts_configure(r->alerts,"rich",true,0);
    cubee_trigger(r->alerts,id); // 每一项都经真实策略代际和容量检查。
    // 抓拍失败直接产生失败结果，不能再申请地址。
    if (!atomic_load(&fail_capture)) {
        cubee_wait_wire(r,2);
        // 申请已经发出，尚无授权时必须保持告警通道空闲。
        sender = 0;
        assert(!cubee_alerts_poll(r,NULL,1) && !sender);
        // 模拟在等待授权时撤销后立即恢复许可，旧图片仍不得继续上传。
        if (change==SWITCH_MODE) {
            cubee_alerts_configure(r->alerts,"off",true,0);
            cubee_alerts_configure(r->alerts,"rich",true,0);
        } else if (change==COVER_CHANGED) {
            // 只推进遮挡代际，验证共享封面策略锁内的最后一次校验。
            cubee_cover_policy_begin();
            cubee_cover_policy_end(1);
        } else if (change==DISABLE_CAMERA) {
            // 相机撤销即时生效，图文偏好仍保留，不能仅按 rich 字符串判定。
            cubee_alerts_configure(r->alerts,"rich",false,0);
        }
        // 不复用上一个用例的到达信号，避免本次授权还没送达就放行。
        atomic_store(&entered_put,false);
        atomic_store(&hold_put,change==KEEP);
        cubee_grant(r,id); // 所有撤销场景都故意返回有效授权。
        if (change==KEEP) {
            // 授权到手和 HTTP 真正成功是两个独立阶段，不能提前发出图文告警。
            for (int i=0; i<2000 && !atomic_load(&entered_put); ++i)
                nanosleep(&(struct timespec){.tv_nsec=1000000},NULL);
            assert(atomic_load(&entered_put));
            assert(!cubee_alerts_poll(r,NULL,1) && !sender);
            atomic_store(&hold_put,false); // 放行后才允许读取最终 HTTP 状态。
        }
    }
    cubee_wait_wire(r,1);
    if (change==COVER_CHANGED) {
        // 结果已经生成，再恢复测试进程的全局策略不会改变本条报告。
        cubee_cover_policy_begin();
        cubee_cover_policy_end(0);
    }
    // 只接收一条结果，不能把图片完成当作同一目标再次出现。
    assert(strstr(wire,"mediaUploadCompleted") && strstr(wire,"notificationImage"));
    // 确保通知图片没有污染录像封面语义，也没有携带上传凭据。
    assert(strstr(wire,id) && !strstr(wire,"recordingId") && !strstr(wire,"uploadUrl"));
    if (failure) assert(strstr(wire,failure) && strstr(wire,"failure") && !strstr(wire,"mediaRef")); // 失败不能泄露预留资源身份。
    else assert(strstr(wire,"\"mediaRef\":\"item\"") && !strstr(wire,"reason")); // 只有已上传成功时才交付可核验的身份。
    // 在确认结果前，再次轮询也不能抢发关联告警。
    sender = 0;
    assert(!cubee_alerts_poll(r,NULL,1) && !sender);
    cubee_alerts_confirm(r);
    // 预期值来自用例的故障注入，不能根据设备实际返回的状态反推。
    cubee_check_alert(r,id,!failure);
}

// 在一个授权未返回时产生第二条告警。告警必须能越过等待中的申请独立投递。
// 断线后仅允许重发已冻结的结果，不能重拍、回放签名地址或重复发起 PUT。
static void cubee_test_pending(struct cubee_reports **session,const struct cubee_config *cfg)
{
    struct cubee_reports *r = *session; // 关闭后必须从调用方取得新的连接对象。
    struct cubee_alerts *a = r->alerts;
    cubee_alerts_configure(a,"rich",true,0);
    cubee_trigger(a,"det-pending");
    cubee_wait_wire(r,2);
    // 发送缓冲稍后要被第二条告警复用，先保留待授权的完整申请。
    char request[sizeof(wire)];
    strcpy(request,wire);
    // 切到文字后第二条消息包含已经分配的录像号，等待中的第一张图必须取消。
    cubee_alerts_configure(a,"textOnly",true,0);
    struct cubee_notice v = {.policy=cubee_alerts_policy(a),.target="motion",.detection="det-next",.pts=123000};
    cubee_alerts_push(a,&v,"2026-12-27T08:00:01.123Z","rec-test"); // 已知录像号与检测号同时出现在 alert 中合法。
    cubee_wait_wire(r,1);
    assert(strstr(wire,"det-next") && strstr(wire,"\"recordingId\":\"rec-test\""));
    cubee_alerts_confirm(r);
    // 刻意迟交授权。晚到的报文不能绕过代际校验，也不能关联到第二次侦测。
    strcpy(wire,request);
    cubee_grant(r,"det-pending");
    cubee_wait_wire(r,1);
    assert(strstr(wire,"PRIVACY_POLICY_CHANGED") && strstr(wire,"det-pending"));
    // 模拟服务端已收到结果但 PUBACK 丢失。结果正文只在确认时才可回收。
    strcpy(request,wire);
    cubee_reports_close(session); // 回收当前连接，保留跨会话队列。
    assert(!cubee_reports_open(session,cfg,NULL,a));
    cubee_wait_wire(*session,1);
    assert(!strcmp(request,wire)); // 结果的 messageId 与时间戳也必须完全相同。
    cubee_alerts_confirm(*session);
    // 旧授权被撤销时已出现的检测仍保留文字，重投结果不应产生两次提醒。
    cubee_check_alert(*session,"det-pending",false);
}

// 已知录像号时故意拒绝上传授权。图文转文字不能改变命中的原始身份。
// 同时模拟录像写者交付后复用缓冲区，检查队列保存的是副本。
static void cubee_test_denied(struct cubee_reports *r)
{
    cubee_alerts_configure(r->alerts,"rich",true,0);
    struct cubee_notice v = {.policy=cubee_alerts_policy(r->alerts),.target="pet",.detection="det-denied",.pts=120000};
    // 使用可写数组模拟录像窗口及临时 UTC 缓冲，避免常量字符串掩盖悬空引用。
    char recording[] = "rec-denied", occurred[] = "2026-12-27T08:00:02.123Z";
    cubee_alerts_push(r->alerts,&v,occurred,recording);
    // 告警要等授权返回才编码。此时原始字符串已不可再借用。
    recording[0] = occurred[0] = 0;
    cubee_wait_wire(r,2);
    // 即使已知录像号，图片授权仍只绑定本次检测。
    assert(strstr(wire,"det-denied") && !strstr(wire,"recordingId"));
    yyjson_doc *d = yyjson_read(wire,strlen(wire),0);
    const char *id = cubee_text(yyjson_doc_get_root(d),"reqId",64);
    assert(id);
    // 先给请求 PUBACK，确认传输成功不能提前解除告警等待。
    cubee_reports_confirm(r);
    sender = 0;
    assert(!cubee_alerts_poll(r,NULL,1) && !sender);
    // 否定响应沿用申请的 reqId。若误用检测号，真实等待线程会继续等到超时。
    char json[256];
    int n = snprintf(json,sizeof(json),"{\"schemaVersion\":1,\"type\":\"getMediaUploadUrl\","
        "\"reqId\":\"%s\",\"ts\":1,\"ok\":false,\"code\":\"DENIED\"}",id);
    assert(n>0 && (size_t)n<sizeof(json));
    yyjson_doc_free(d);
    // 业务拒绝无需等待重试或发出 PUT，即可明确进入文字分支。
    struct cubee_message msg = {CUBEE_RESPONSE,(uint8_t *)json,(size_t)n,1};
    cubee_reports_response(r,&msg);
    cubee_wait_wire(r,1);
    // 上报明确的业务拒绝原因，不能将无授权误判为 HTTP 失败或抓拍失败。
    assert(strstr(wire,"UPLOAD_URL_UNAVAILABLE") && strstr(wire,"det-denied"));
    cubee_alerts_confirm(r);
    // 恢复最初的采集时间和录像身份，不能拿上一条告警的状态或当前墙钟填充。
    cubee_wait_wire(r,1);
    assert(strstr(wire,"detectionTriggered") && strstr(wire,"\"imageExpected\":false"));
    assert(strstr(wire,"det-denied") && strstr(wire,"\"recordingId\":\"rec-denied\""));
    assert(strstr(wire,"2026-12-27T08:00:02.123Z") && strstr(wire,"\"target\":\"pet\""));
    cubee_alerts_confirm(r);
}

// 断线发生在申请期间，重连后只投递一次中断结果和一次文字告警。
// 剩余容量全部交给文字任务，确保延迟的那一条不会被挤掉。
static void cubee_test_disconnect(struct cubee_reports **session,const struct cubee_config *cfg)
{
    struct cubee_reports *r = *session;
    struct cubee_alerts *a = r->alerts;
    cubee_alerts_configure(a,"rich",true,0);
    cubee_trigger(a,"det-interrupted");
    cubee_wait_wire(r,2);
    cubee_reports_close(session); // 主动收口待授权请求，让旧连接的响应不再有效。
    // 离线时 rich 自动转文字。队列最多还能接纳 31 次新命中。
    for (unsigned i=0; i<32; ++i) {
        char id[32];
        snprintf(id,sizeof(id),"queued-%u",i);
        cubee_trigger(a,id);
    }
    assert(!cubee_reports_open(session,cfg,NULL,a));
    r = *session;
    cubee_wait_wire(r,1);
    // 断线时授权未完成，结果已经冻结，重连不能为这张图重新申请地址。
    assert(strstr(wire,"UPLOAD_INTERRUPTED") && strstr(wire,"det-interrupted"));
    cubee_alerts_confirm(r);
    // 结果确认后原告警排在已经就绪的文字之后，满队列也不会丢失。
    // 消费全部已就绪消息，同时验证中断结果没有改变它们之间的发送次序。
    for (unsigned i=0; i<31; ++i) {
        char id[32];
        snprintf(id,sizeof(id),"\"queued-%u\"",i);
        cubee_wait_wire(r,1);
        // 这些命中产生在离线期，恢复连接后也不能再补拍。
        assert(strstr(wire,id) && strstr(wire,"\"imageExpected\":false"));
        cubee_alerts_confirm(r);
    }
    // 这一条必须仍然存在，且后面不能再跟上超出容量的 queued-31。
    cubee_check_alert(r,"det-interrupted",false);
}

// 模拟尚未收到第一条 PUBACK 时的突发告警。队头必须固定，满时拒绝新消息。
// 同时检查无上传白名单的 rich 降级，整个过程不依赖截图线程。
static void cubee_test_backlog(void)
{
    struct cubee_alerts *a = NULL;
    assert(!cubee_alerts_open(&a,NULL,false));
    // 本场景没有图片任务，直接借用会话的在途状态，不创建历史扫描线程。
    // 模拟的是可用的 MQTT 连接，降级必须由空白名单触发。
    struct cubee_reports r = {.alerts=a};
    cubee_alerts_attach(&r);
    cubee_alerts_configure(a,"rich",true,0);
    // 先占用传输位置，再尝试压入超过剩余容量的命中。
    cubee_trigger(a,"det-first");
    cubee_wait_wire(&r,1);
    assert(strstr(wire,"det-first") && strstr(wire,"\"imageExpected\":false"));
    for (unsigned i=1; i<=32; ++i) {
        char id[32];
        snprintf(id,sizeof(id),"det-%u",i);
        cubee_trigger(a,id);
    }
    // 即使窗口还有空间，也不能重复提交一条在途告警。
    sender = 0;
    assert(!cubee_alerts_poll(&r,NULL,1) && !sender);
    cubee_alerts_confirm(&r);
    for (unsigned i=1; i<32; ++i) {
        // 按带引号的完整 ID 核对 FIFO 次序，避免 det-1 匹配 det-10。
        char id[32];
        snprintf(id,sizeof(id),"\"det-%u\"",i);
        cubee_wait_wire(&r,1);
        assert(strstr(wire,id));
        cubee_alerts_confirm(&r);
    }
    // 首条在途消息也计入容量，第三十三条不得覆盖其他位置。
    sender = 0;
    assert(!cubee_alerts_poll(&r,NULL,1) && !sender);
    // 出队结束后恢复同一个环形队列的写入能力，防止满标志永久阻塞后续消息。
    cubee_trigger(a,"det-resume");
    cubee_wait_wire(&r,1);
    assert(strstr(wire,"det-resume"));
    cubee_alerts_confirm(&r);
    // 连接只借用队列，不应销毁由协调器管理的对象。
    cubee_alerts_detach(&r);
    cubee_alerts_close(a);
}

// 空闲扫描为五秒一次，测试使用无效介质配置且不启动硬件。
int main(void)
{
    // 在其他场景启动截图线程前，单独确认队列饱和不会把图文降级误当成抓拍。
    cubee_test_backlog();
    assert(!atomic_load(&captures) && !atomic_load(&uploads));
    // 生产配置将缺省 CA 路径归一为空串，走固件内置证书集合。
    struct cubee_config cfg = {.host_count=1,.allowed_hosts={HOST},.livekit.ca_cert_file=""};
    struct cubee_alerts *a = NULL;
    struct cubee_reports *r = NULL;
    // 先开放抓拍能力再验证模式约束，避免因白名单缺失造成文字测试假通过。
    assert(!cubee_alerts_open(&a,NULL,true));
    assert(!cubee_reports_open(&r,&cfg,NULL,a));
    // 第一个队头必须属于后续 textOnly 命中，关闭期间不能产生隐藏积压。
    cubee_trigger(a,"det-off");
    cubee_alerts_configure(a,"textOnly",true,0);
    cubee_trigger(a,"det-text");
    cubee_wait_wire(r,1);
    assert(strstr(wire,"det-text") && strstr(wire,"\"imageExpected\":false"));
    // 未确认即断线，下一次连接必须沿用原时间、正文和消息身份。
    char frozen[sizeof(wire)]; // 保存原始序列化结果，不能只比较业务字段。
    strcpy(frozen,wire);
    cubee_reports_close(&r);
    assert(!cubee_reports_open(&r,&cfg,NULL,a));
    cubee_wait_wire(r,1);
    assert(!strcmp(frozen,wire));
    cubee_alerts_confirm(r);
    assert(!atomic_load(&captures)); // 断线前后均不允许为纯文字补拍。
    // 上传失败保留告警，撤销许可和截图失败均不得触发网络 PUT。
    cubee_test_image(r,"det-yes",NULL,KEEP);
    // 保留授权成功和传输成功，只让最终 HTTP 状态失败。
    atomic_store(&fail_upload,true);
    cubee_test_image(r,"det-http","UPLOAD_HTTP_ERROR",KEEP);
    atomic_store(&fail_upload,false);
    cubee_test_image(r,"det-change","PRIVACY_POLICY_CHANGED",SWITCH_MODE);
    cubee_test_image(r,"det-mask","PRIVACY_POLICY_CHANGED",COVER_CHANGED);
    cubee_test_image(r,"det-stop","PRIVACY_POLICY_CHANGED",DISABLE_CAMERA);
    // 此测试内部会更换连接，后续场景必须使用回传的新会话。
    cubee_test_pending(&r,&cfg);
    // 区分结果已生成时的断线与授权尚未到达时的断线。
    cubee_test_disconnect(&r,&cfg);
    // 验证有录像号且拿不到授权时仍能收到携带录像号的告警。
    cubee_test_denied(r);
    // 最后一项从采集接口直接返回错误，确保没有依赖之前任务留下的图像缓冲。
    atomic_store(&fail_capture,true);
    cubee_test_image(r,"det-capture","SNAPSHOT_FAILED",KEEP);
    // 正常上传和服务端返回 403 各到达一次 PUT，其余场景必须提前结束。
    assert(atomic_load(&captures)==9 && atomic_load(&uploads)==2);
    cubee_reports_close(&r);
    cubee_alerts_close(a); // 最后等待抓拍退出，防止线程在测试结束后继续持有队列。
    return 0;
}
