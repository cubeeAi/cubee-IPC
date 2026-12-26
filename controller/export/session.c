// MQTT 命令只负责准入和回执。每个导出实例独占一间纯数据房间。
// WebRTC 提交的选片须在读盘前与可信 MQTT 命令中的摘要一致。
// 它给设备的只是授权承诺和条目数，录像 ID 与保存记录随后由指定浏览器提交。
// 仅有可入房的 Token 仍不能从设备读取授权清单以外的录像。
// Viewer 来自 Core，实际控制包仍须由该 SDK 参与者发出。
// 入房到期和会话到期采用文档固定的 UTC 毫秒精度，避免不同端产生不同边界。
// 设备身份以本机配置为准，浏览器 JWT 及提交的 JSON 都不参与重新推定身份。
#include "export_internal.h"
#include <mbedtls/platform_util.h>

// 内部时钟统一使用微秒，转换控制报文时再依协议选择秒或毫秒。
int64_t cubee_export_time(clockid_t clock)
{
    // 本地传输超时和外部授权截止使用不同的时钟。
    // 调用者必须把读取失败视为无效时间。
    struct timespec now;
    if (clock_gettime(clock,&now)) return -1;
    return (int64_t)now.tv_sec*1000000 + now.tv_nsec/1000;
}

// 平台导出时间要求恰好三位毫秒、UTC 结尾，不接受归一化后的无效日期。
bool cubee_export_parse(const char *s, int64_t *us)
{
    if (!s || strlen(s) != 24 || s[19] != '.' || strspn(s+20,"0123456789") != 3 || s[23] != 'Z')
        return false;
    // UTC 格式不受录像机本地时区影响。
    // 不能让无效的月末日期被 timegm 自动进位后通过。
    struct tm tm = {0};
    if (strptime(s,"%Y-%m-%dT%H:%M:%S",&tm) != s+19) return false;
    char roundtrip[20];
    time_t sec = timegm(&tm);
    if (strftime(roundtrip,sizeof(roundtrip),"%Y-%m-%dT%H:%M:%S",&tm) != 19 ||
        memcmp(s,roundtrip,19)) return false;
    *us = (int64_t)sec*1000000 + (int64_t)atoi(s+20)*1000;
    return true;
}

// 始终清空短期授权，失败退出也不保留令牌和媒体数据。
static void cubee_release_export(struct cubee_export *x)
{
    if (!x) return;
    // 缓存的请求与 ACK 各有独立分配。
    // 只有在房间线程结束后才释放这些内存。
    for (unsigned i = 0; i < x->cached; ++i) {
        free(x->replies[i].ack);
        free(x->replies[i].request);
    }
    free(x->replies);
    free(x->items);
    // 实例内含授权和一个工作块，释放前清除可能残留的敏感数据。
    // 不在错误日志中打印原始命令。
    mbedtls_platform_zeroize(x,sizeof(*x));
    free(x);
}

// 实际接收者必须符合 viewer:<数字>:<完整会话>。
// 避免同一用户的其他房间直接请求读取本地录像。
static bool cubee_viewer(const char *viewer, const char *session)
{
    // 授权主体必须完整匹配，不允许协商通配接收范围。
    // 十进制 ID 按文本比较，不需要转换为本地整型。
    if (!viewer || strncmp(viewer,"viewer:",7)) return false;
    size_t digits = strspn(viewer+7,"0123456789");
    return digits && viewer[7+digits] == ':' && !strcmp(viewer+8+digits,session);
}

// 入房 Token 有独立的短时有效期，activeUntil 约束已经建立的导出工作。
// 凭据由平台签发，设备只验证承载范围与基本语法，签名由 SFU 校验。
static const char *cubee_credentials(struct cubee_export *x, yyjson_val *conn, const char *ca)
{
    // 拒绝无效连接优先于分配后台容量。当前 IPC 只把受控的 sd0 映射到本地配置。
    // 展平标准连接字段，专用用途和有效期仍需显式声明。
    // 旧逐文件请求会被严格命令解码器拒绝，没有第二条接入路径。
    // 媒体凭据从可信启动信封单独读取，不接受实时控制内重新授权。
    static const char *const keys[] = {"sessionId","room","identity","livekitUrl","token","expiresAt",
                                       "purpose","viewerIdentity","activeUntil"};
    const char *viewer = cubee_text(conn,"viewerIdentity",512);
    const char *url = cubee_text(conn,"livekitUrl",2048), *token = cubee_text(conn,"token",8192);
    int64_t expires;
    if (!cubee_fields(conn,keys,9) || !cubee_viewer(viewer,x->session) ||
        !yyjson_equals_str(yyjson_obj_get(conn,"purpose"),"recordingExport") ||
        !yyjson_equals_str(yyjson_obj_get(conn,"sessionId"),x->session) ||
        !yyjson_equals_str(yyjson_obj_get(conn,"identity"),x->identity) ||
        !yyjson_equals_str(yyjson_obj_get(conn,"room"),x->room_name) || !url || !token ||
        !cubee_export_parse(cubee_text(conn,"expiresAt",24),&expires) ||
        !cubee_export_parse(cubee_text(conn,"activeUntil",24),&x->active_us)) return "BAD_PAYLOAD";
    // 仅接受三段非空紧凑 JWS。
    // 语法检查不会将本地 Token 当作已认证的身份。
    const char *dot = strchr(token,'.'), *end = dot ? strchr(dot+1,'.') : NULL;
    if (!end || dot == token || end == dot+1 || !end[1] || strchr(end+1,'.')) return "BAD_PAYLOAD";
    // 已连入房间后 JWT 过期不会自动退房，整个任务另受 activeUntil 约束。
    // 使用一个墙钟快照判断两条绝对边界，过期和报文不合法使用不同错误码。
    // 到期判断受本机 UTC 时钟约束，已接单后的取消由原子标志传递。
    // 通用凭据验证还检查 WSS、可用主机和 JWT 字节边界。
    int64_t now = cubee_export_time(CLOCK_REALTIME);
    if (now <= 0 || expires <= now || x->active_us <= now) return "EXPIRED";
    if (cubee_rtc_validate(url,token,(time_t)(expires/1000000),ca)) return "BAD_PAYLOAD";
    // 回调都异步使用这些值，不能借用 MQTT 正文或 JSON 文档。
    // 只有 CA 路径来自生命周期更长的设备配置。
    memcpy(x->viewer,viewer,strlen(viewer)+1);
    memcpy(x->url,url,strlen(url)+1);
    memcpy(x->token,token,strlen(token)+1);
    x->auth = (struct cubee_admission){
        .url=x->url,.token=x->token,.room=x->room_name,.identity=x->identity,
        .session=x->session,.ca=ca,.expires=(time_t)(expires/1000000),
        .active_until=(time_t)(x->active_us/1000000)};
    return NULL;
}

// 冻结的清单只由条数和摘要代表；浏览器通过授权房间分页提交具体范围。
// 卷号必须为大写十六进制，摘要必须为小写十六进制。
static const char *cubee_admission_read(struct cubee_export *x, yyjson_val *root, const char *device,
                                        const char *ca)
{
    // 卡卷及文件实际存在与否由发送工作者在读盘时复核。
    // 卷序列用 Core 规范化后的大写串，摘要计算过程不再尝试容错归一化。
    // 清单摘要固定十六进制表示，非标准大小写不做隐式归一化。
    // 哈希比对只代表与可信命令中的承诺一致，房间身份仍由调用者独立校验。
    static const char *const keys[] = {"sessionId","storageId","volumeId","itemCount","manifestHash"};
    yyjson_val *p = yyjson_obj_get(root,"payload");
    const char *session = cubee_text(p,"sessionId",128), *volume = cubee_text(p,"volumeId",8);
    const char *digest = cubee_text(p,"manifestHash",64);
    // Device、Storage 和 Volume 都来自可信 MQTT 命令及本机匹配结果。
    // ManifestHash 承诺已经授权的完整清单，进入房间不代表可以绕过它直接请求文件。
    // 限制清单条数先于分配，避免外部声明决定无界内存使用。
    uint64_t count = yyjson_get_uint(yyjson_obj_get(p,"itemCount"));
    if (!cubee_fields(p,keys,5) || !session || !session[strspn(session," ")] ||
        !yyjson_equals_str(yyjson_obj_get(p,"storageId"),"sd0") ||
        !volume || strspn(volume,"0123456789ABCDEF") != 8 || !digest ||
        strspn(digest,"0123456789abcdef") != 64 || !count || count > CUBEE_EXPORT_ITEMS) return "BAD_PAYLOAD";
    // 会话字符串可以包含 UTF-8，但不可含原始控制符。
    // 拼接后的房间名仅用于精确匹配平台授权。
    for (const unsigned char *s = (const unsigned char *)session; *s; ++s)
        if (*s < 32 || *s == 127) return "BAD_PAYLOAD";
    memcpy(x->session,session,strlen(session)+1);
    memcpy(x->device,device,strlen(device)+1);
    memcpy(x->volume,volume,9);
    memcpy(x->digest,digest,65);
    x->limit = (unsigned)count;
    // 专用房间固定使用 ipc/export 前缀。
    // 拒绝借用相机直播或回放房间的授权。
    if (snprintf(x->identity,sizeof(x->identity),"device:%s",device) < 0 ||
        snprintf(x->room_name,sizeof(x->room_name),"ipc/export/%s",session) < 0) return "BAD_PAYLOAD";
    return cubee_credentials(x,yyjson_obj_get(root,"mediaConnection"),ca);
}

// 建立专用导出槽。重复请求重放上一次业务结果，其他身份不能复用已用会话。
int cubee_export_command(struct cubee_export **slot, struct cubee_journal *j,
                         const struct cubee_message *msg, const char *device, const char *ca,
                         const struct cubee_storage_options *storage, bool busy)
{
    if (!slot || !j || !device || !*device || strlen(device)>128) return -EINVAL;
    // 公共命令入口负责按 MQTT reqId 重放回执，重投不会创建第二个工作者。
    // 导出命令必须经过与其他动作相同的指纹检查。
    struct cubee_command cmd;
    int rc = cubee_command_read(&cmd,msg);
    if (rc) return rc;
    if (strcmp(cmd.kind,"startRecordingExport")) return -ENOMSG;
    rc = cubee_journal_replay(j,&cmd);
    if (rc) return rc > 0 ? 0 : rc;
    // 只有本地录像存储配置完整时才接收导出命令。
    // 格式化使用同一物理介质，控制循环拥有双方的接单顺序。
    // 拒绝另一个任务不能取消正在发送的房间，重新导出须等原读取者退出。
    if (!storage) return cubee_journal_record(j,&cmd,NULL,false,"UNSUPPORTED");
    struct cubee_export *x = calloc(1,sizeof(*x));
    if (!x) return -ENOMEM;
    yyjson_doc *doc = yyjson_read((const char *)msg->payload,msg->size,0);
    const char *code = cubee_admission_read(x,yyjson_doc_get_root(doc),device,ca);
    yyjson_doc_free(doc);
    if (!code && (busy || *slot)) code = "BUSY";
    // 同一房间只接受一次逻辑启动。相同 reqId 已由公共入口重放，另一 reqId 不恢复旧会话。
    // Session 关联也存在卡外日志中，正常退房不会立即丢失这一证据。
    if (!code && cubee_export_used(j,x->session)) code = "SESSION_ENDED";
    if (code) {
        cubee_release_export(x);
        return cubee_journal_record(j,&cmd,NULL,false,code);
    }
    // 后台收到独立的命令身份及凭据副本，不访问可替换的导出槽位。
    // 控制消息的存储参数只可用于授权范围校验。
    // 设备节点和目录路径始终由设备本地配置提供。
    x->storage = *storage;
    memcpy(x->request,cmd.id,strlen(cmd.id)+1);
    atomic_init(&x->stop,false);
    atomic_init(&x->joined,false);
    atomic_init(&x->ended,false);
    // 清单只按冻结条数建立空槽。
    // 重放缓存最多 512 项，正文和回执在实际处理时单独复制。
    x->items = calloc(x->limit,sizeof(*x->items));
    x->replies = calloc(CUBEE_EXPORT_CACHE,sizeof(*x->replies));
    if (!x->items || !x->replies) rc = -ENOMEM;
    // 记录 ACCEPTED 同时为最终回执预留持久空间。日志中仅保留授权信封的摘要。
    // 可靠回执发送失败时没有后台启动，断线收口会完成已登记的未启动命令。
    else rc = cubee_journal_record(j,&cmd,x->session,true,"ACCEPTED");
    if (rc) cubee_release_export(x);
    else *slot = x;
    return rc;
}

// 已经完成入房的授权接收者退出时立刻结束。仅授权身份和主题可以进入状态机。
// 房间端负责实际参与者和消息来源的绑定。单次最多处理 32 包后交还发送机会。
static int cubee_dispatch(struct cubee_export *x)
{
    // 只有被授权的查看者离开才使文件保存确认不再可得。
    // 连接恢复必须新建会话，暂时重连也不继续依赖旧窗口和控制序号。
    // 任何重新协商的数据通道都不继承原授权会话的确认缓存。
    bool present = cubee_room_present(x->room,x->viewer);
    if (x->present && !present) return -ECONNRESET;
    if (present) x->present = true;
    for (unsigned i = 0; i < 32; ++i) {
        // 标准文件包和其它协议包不进入导出请求队列。
        // 使用房间层交付的参与者身份核对授权，忽略负载里自报的身份。
        // 房间提供的身份优先于请求体里的角色，未授权发送者不会进入控制状态机。
        struct cubee_user_data *m = &x->incoming;
        int rc = cubee_room_receive(x->room,m);
        if (rc <= 0) return rc;
        if (!present || strcmp(m->topic,CUBEE_EXPORT_TOPIC) || strcmp(m->sender,x->viewer)) continue;
        rc = cubee_export_control(x,m->body,m->size);
        if (rc) return rc;
    }
    return 0;
}

// 一个工作线程拥有房间和导出读取者。完成后先回收文件再释放房间。
// 发送只处理单块，窗口耗尽期间仍可接收取消消息和失联通知。
static void *cubee_export_worker(void *ctx)
{
    struct cubee_export *x = ctx;
    // 专房不注册音视频轨道，导出与观看、对讲的资源管理独立。
    // 避免 SDK 返回的鉴权文本含有完整连接请求。
    // SDK 返回身份作为房间事实，再和可信命令比对。
    // 端侧控制的 ACK、进度与文件不经 MQTT 或 Core 转发。
    int rc = cubee_room_open(&x->room,&x->auth,NULL,false);
    mbedtls_platform_zeroize(x->token,sizeof(x->token));
    // 握手以设备完成入房为起点。滚动提交页面不会拉长这项等待预算。
    // 待保存与终态分别使用固定的绝对时间，不能用收到控制包的频率续期。
    x->deadline = cubee_export_time(CLOCK_MONOTONIC) + 60000000;
    // 入房成功即可结算 MQTT 启动命令，后续文件结果只经定向 WebRTC 消息交付。
    // 完成入房后源文件、额度和保存结果才有独立的 WebRTC 回执。
    // 终态仍允许一定时间内重投保存确认。
    while (!rc && !atomic_load(&x->stop)) {
        int64_t now = cubee_export_time(CLOCK_REALTIME);
        if (now <= 0 || now >= x->active_us) {
            rc = -ETIMEDOUT;
            break;
        }
        // 主控收到此事件才对 MQTT 回 DONE，文件结果留在工作者里。
        // 原子发布入房结果后不会因为文件在后续被覆盖而撤销。
        atomic_store(&x->joined,true);
        rc = cubee_room_service(x->room,5);
        if (!rc) rc = cubee_dispatch(x);
        if (rc) break;
        // 终态时限只为控制结果的交付提供时间，超过即退出房间。
        // 准备或等待保存超时属于设备真实观察到的失败，告诉原浏览器结束当前进度。
        if (cubee_export_time(CLOCK_MONOTONIC) >= x->deadline) {
            if (x->terminal) break;
            rc = cubee_export_fail(x,"TIMEOUT");
        }
        if (!rc && !x->terminal && *x->stream) rc = cubee_export_step(x);
    }
    // 不能把取消信号当成已释放的证据，否则格式化可能和读盘重叠。
    // 已停止信令交互后，先等待仍在准备的文件，再释放房间句柄。
    int closed = cubee_export_release(x);
    if (x->room && cubee_room_close(&x->room)) closed = -EIO;
    // 控制线程通过 ended 观察最终结果。
    // 先写错误码，再以原子标志完成发布。
    x->error = rc ? rc : closed;
    atomic_store(&x->ended,true);
    return NULL;
}

// 取消不会在 MQTT 线程关闭网络描述符，等待后台安全退出。
void cubee_export_cancel(struct cubee_export *x)
{
    if (x) atomic_store(&x->stop,true);
}

// 用户开始导出和真正保存录像是不同阶段。入房成功后 DONE 不再被后续下载错误改写。
int cubee_export_poll(struct cubee_export **slot, struct cubee_journal *j)
{
    if (!slot || !j) return -EINVAL;
    struct cubee_export *x = *slot;
    if (!x) return 0;
    // 若在接单后断线，旧凭据与命令不能在下一个 MQTT 连接恢复入房。
    // 仅结算启动命令。已确认入房的原回执不因下载之后断开而改写。
    if (!x->running && !atomic_load(&x->stop) && !atomic_load(&x->ended)) {
        if (cubee_journal_waiting(j,x->request)) return 0;
        // 只有 ACK 实际确认后才能使用短期凭据。
        // 线程创建失败不会留下等待无工作者完成的操作。
        int rc = pthread_create(&x->thread,NULL,cubee_export_worker,x);
        if (!rc) {
            x->running = true;
            return 0;
        }
        x->error = -rc;
        atomic_store(&x->ended,true);
    }
    if (x->running && !atomic_load(&x->ended) && !atomic_load(&x->joined)) return 0;
    // 房间阶段错误没有可信远端收件人，仍由原 MQTT 请求通知 Core。
    // 未能通知就绪的任务最终经同一个原始请求结算启动失败。
    // 收到已入房通知或明确知道未入房就退出时才结算。
    if (!x->acknowledged) {
        bool joined = atomic_load(&x->joined);
        const char *code = joined ? "DONE" : atomic_load(&x->stop) ? "SESSION_ENDED" :
                           x->error == -ETIMEDOUT ? "TIMEOUT" : "MEDIA_ERROR";
        int rc = cubee_journal_finish(j,x->request,joined,code);
        if (rc) {
            // 日志故障时禁止继续发布。即使无法持久化 SESSION_ENDED，也必须释放槽位。
            // 已持久化的 ACCEPTED 留给下次启动恢复，断线清理不再重试失败事务。
            cubee_export_cancel(x);
            // 清理连接时即使日志不可写也不能遗留网络线程。
            // 当前持久化错误交给上层决定是否退出主控。
            if (x->running) {
                int stopped = pthread_join(x->thread,NULL);
                if (stopped) return -stopped;
            }
            cubee_release_export(x);
            *slot = NULL;
            return rc;
        }
        x->acknowledged = true;
    }
    if (x->running) {
        // 正常运行期间控制循环不等待后台文件 I/O。
        // 只有工作者已经宣布归还所有资源时才进行同步回收。
        if (!atomic_load(&x->ended)) return 0;
        int rc = pthread_join(x->thread,NULL);
        if (rc) return -rc;
    }
    cubee_release_export(x);
    *slot = NULL;
    return 0;
}
