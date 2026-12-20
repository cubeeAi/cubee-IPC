// 授权接收者通过 LiveKit 先提交冻结的清单，然后按浏览器保存进度发放发送额度。
// 导出控制主题与回放、直播隔离，由独立的房间及消息类型限定允许操作。
// 阶段和消息名不进入本机持久日志。恢复必须使用 Core 签发的新会话。
// 文件大小在准备阶段才确定。清单和已保存记录先在固定内存预算内暂存。
#include "export_internal.h"
#include <mbedtls/sha256.h>
#include <inttypes.h>
#include <math.h>

// 请求正文只在本次调用中借用。缓存复制原始字节，不能对 JSON 重新排序后比较。
// 缓存使用原始字节判定重试，JSON 键顺序、有效期、payload 或时间变化均是另一份内容。
// 单一会话只有一个实际浏览器身份，SDK 入口验证之后可按该会话的 reqId 直接索引。
// 原包只在可关联请求路径生成缓存键，事实消息不保存全文。
struct cubee_request {
    const char *id, *kind;
    const uint8_t *body;
    size_t length;
    yyjson_val *payload;
};

// 使用平台规定的紧凑元组序列。ID 只允许字母、数字、下划线和短横。
// 起止时间在接收时已经规范化，因此无需对自由文本进行额外 JSON 转义。
// 按项计算摘要，避免在 ARM 上同时持有全量元组和序列化副本。
bool cubee_manifest(struct cubee_export *x)
{
    // 本协议固定域名和数组顺序，对 FAT 卷序列按可信命令中的标准形式编码。
    // 字符串约束排除了可能导致跨语言转义差异的业务 ID。
    // 使用时间格式显式编码 UTC 毫秒，不能依赖 本地时间函数默认输出的小数位。
    // 会话、接收窗口与浏览器保存记录不进入摘要，重新建会仍可核对原授权。
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    int rc = mbedtls_sha256_starts(&sha,0);
    char line[192];
    int n = snprintf(line,sizeof(line),"[\"" CUBEE_EXPORT_TOPIC "\",\"sd0\",\"%s\",[",x->volume);
    if (!rc && n > 0 && (size_t)n < sizeof(line)) rc = mbedtls_sha256_update(&sha,(unsigned char *)line,n);
    else rc = -EIO;
    // 每个清单元组都按接收顺序进入摘要。
    // savedBytes 只描述浏览器已经保存了多少，不可修改授权范围。
    for (unsigned i = 0; !rc && i < x->count; ++i) {
        struct cubee_selection *v = &x->items[i];
        n = snprintf(line,sizeof(line),"%s[\"%s\",\"%s\",\"%s\",%" PRIu64 "]",
                     i ? "," : "",v->id,v->start,v->end,v->revision);
        if (n <= 0 || (size_t)n >= sizeof(line)) rc = -EIO;
        else rc = mbedtls_sha256_update(&sha,(unsigned char *)line,n);
    }
    // 关闭元组列表和外层数组后才得到最终摘要。
    // 密码库资源必须在任一编码错误后释放。
    uint8_t bytes[32];
    if (!rc) rc = mbedtls_sha256_update(&sha,(unsigned char *)"]]",2);
    if (!rc) rc = mbedtls_sha256_finish(&sha,bytes);
    mbedtls_sha256_free(&sha);
    if (rc) return false;
    // 清单摘要固定十六进制表示，非标准大小写不做隐式归一化。
    // 哈希比对只代表与可信命令中的承诺一致，房间身份仍由调用者独立校验。
    for (unsigned i = 0; i < 32; ++i)
        if (snprintf(line+2*i,3,"%02x",(unsigned)bytes[i]) != 2) return false;
    return !strcmp(line,x->digest);
}

// 请求结果和设备事件共用独立的输出序号。序号不跨会话复用。
static yyjson_mut_val *cubee_envelope(struct cubee_export *x, yyjson_mut_doc *doc,
                                      const char *kind, const char *ack)
{
    // ACK 及事实共用设备发包序号，客户端可独立使用 ackOf 结算旧请求。
    // 重放直接返回已序列化的结果，不能用当前时间伪装成新的执行证据。
    // 真实对端与当前会话已在收取控制时绑定，正文中的角色只是协议字段。
    if (!doc || x->output >= CUBEE_EXPORT_MAX_SEQ) return NULL;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    char id[40];
    // 时间使用带小数的 Unix 秒。
    // 出站序号和请求的 ACK 关联字段不可互换。
    int64_t now = cubee_export_time(CLOCK_REALTIME);
    if (!root || now <= 0 || snprintf(id,sizeof(id),"export-%" PRIu64,++x->output) <= 0 ||
        !yyjson_mut_obj_add_uint(doc,root,"schemaVersion",1) ||
        !yyjson_mut_obj_add_str(doc,root,"topic",CUBEE_EXPORT_TOPIC) ||
        !yyjson_mut_obj_add_str(doc,root,"type",kind) ||
        !yyjson_mut_obj_add_strcpy(doc,root,"reqId",id) ||
        (ack && !yyjson_mut_obj_add_str(doc,root,"ackOf",ack)) ||
        !yyjson_mut_obj_add_str(doc,root,"sessionId",x->session) ||
        !yyjson_mut_obj_add_str(doc,root,"deviceId",x->device) ||
        !yyjson_mut_obj_add_str(doc,root,"source","device") ||
        !yyjson_mut_obj_add_str(doc,root,"target","viewer") ||
        !yyjson_mut_obj_add_uint(doc,root,"seq",x->output) ||
        !yyjson_mut_obj_add_real(doc,root,"ts",(double)now/1000000.0)) return NULL;
    // payload 永远是独立对象。
    // 调用方只填充本类业务所定义的字段，不会覆盖角色和目的身份。
    yyjson_mut_doc_set_root(doc,root);
    return yyjson_mut_obj_add_obj(doc,root,"payload");
}

// 请求缓存只保留短控制信封，不得包含实际文件内容。
// 重放必须使用完全相同的 ACK，包括原时间和序号。
static int cubee_emit(struct cubee_export *x, yyjson_mut_doc *doc, bool valid,
                       const struct cubee_request *remember)
{
    size_t n;
    // 出站也检查整个 UTF-8 JSON 的字节数，避免自己的 ACK 被浏览器当作超长包丢弃。
    // 错误原因只留固定文本，不在序列化失败中回显授权或内部文件信息。
    char *wire = valid ? yyjson_mut_write(doc,0,&n) : NULL;
    yyjson_mut_doc_free(doc);
    if (!wire) return -ENOMEM;
    // 业务结果只有交付给对端解析才生效，SDK 发布成功只表示交给数据通道。
    // 内层 topic 也写入 SDK 发布参数，浏览器必须同时校验这两个值。
    int rc = n > 1024 ? -EMSGSIZE :
             cubee_room_data(x->room,x->viewer,CUBEE_EXPORT_TOPIC,(const uint8_t *)wire,n);
    if (!rc && remember) {
        // 请求和响应对象都来自短时缓冲，缓存必须各自持有。
        // 只有复制成功后才将新条目置为可见。
        struct cubee_reply *reply = &x->replies[x->cached];
        reply->request = strndup((const char *)remember->body,remember->length);
        if (!reply->request) rc = -ENOMEM;
        else {
            memcpy(reply->id,remember->id,strlen(remember->id)+1);
            // 一分钟内禁止淘汰已处理的请求。
            // 采用单调时间，设备校时不影响缓存寿命。
            reply->completed = cubee_export_time(CLOCK_MONOTONIC);
            reply->ack = wire;
            ++x->cached;
            return 0;
        }
    }
    free(wire);
    return rc;
}

// 进度单调递增。失败时关联正在发送的项，清单准备阶段没有流身份。
int cubee_export_event(struct cubee_export *x, const char *reason, unsigned progress)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    // 事实不等待对端另发确认，避免 credit、进度和出错产生相互循环的 ACK。
    // 包发送成功不能驱动新的读取，真正需要因果关系的阶段使用已匹配的业务请求。
    const char *kind = reason ? "recording.export.failed" : "recording.export.progress";
    yyjson_mut_val *p = cubee_envelope(x,doc,kind,NULL);
    bool ok = p && (reason ? yyjson_mut_obj_add_str(doc,p,"code",reason) :
                    yyjson_mut_obj_add_uint(doc,p,"progressPercent",progress));
    // 如果源未打开，仍可能知道当前清单条目和预计流 ID，供 浏览器 定位错误。
    // 只有当前文件索引允许附在失败事实里，已结算项保持原结果。
    if (ok && reason && *x->stream)
        ok = yyjson_mut_obj_add_uint(doc,p,"item",x->next) && yyjson_mut_obj_add_str(doc,p,"streamId",x->stream);
    return cubee_emit(x,doc,ok,NULL);
}

// 成功回执携带当前状态，拒绝请求只携带稳定的原因码。
static int cubee_reply(struct cubee_export *x, const struct cubee_request *r, const char *code, bool cache)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *p = cubee_envelope(x,doc,"ack",r->id);
    // ok 必须是真实 JSON 布尔值，接单和平常完成均用标准 code 细分。
    // 请求身份和 ACK 身份分别记录，命令协议的同 reqId ACK 规则不能用于这里。
    bool success = !strcmp(code,"COMPLETED");
    bool ok = p && yyjson_mut_obj_add_bool(doc,p,"ok",success) && yyjson_mut_obj_add_str(doc,p,"code",code);
    // 准备确认只给出下一项序号，开始确认回显整个冻结范围。
    // 保存确认绑定当前文件，不能被用于跳过后续条目。
    if (ok && success) {
        if (!strcmp(r->kind,"recording.export.prepare"))
            ok = yyjson_mut_obj_add_uint(doc,p,"nextItem",x->count+1);
        if (!strcmp(r->kind,"recording.export.start"))
            ok = yyjson_mut_obj_add_uint(doc,p,"itemCount",x->count) &&
                 yyjson_mut_obj_add_str(doc,p,"manifestHash",x->digest) &&
                 yyjson_mut_obj_add_uint(doc,p,"savedCount",x->saved_count) &&
                 yyjson_mut_obj_add_uint(doc,p,"windowBytes",x->window);
        if (!strcmp(r->kind,"recording.export.saved"))
            ok = yyjson_mut_obj_add_uint(doc,p,"item",x->next) && yyjson_mut_obj_add_str(doc,p,"streamId",x->stream);
    }
    // 未接单或冲突回执可直接发送，不能覆盖老请求的幂等记录。
    // 已缓存的成功确认要逐字节重发，不能产生一份更新的时间戳。
    return cubee_emit(x,doc,ok,cache ? r : NULL);
}

// 清单项必须有显式修订号，允许零；已保存的文件大小必须大于零。
static bool cubee_item(struct cubee_selection *item, yyjson_val *v)
{
    // 将线字段与已校验的内部结构分离，明确处理缺少版本字段而非把缺省当作版本 0。
    // 范围边界统一解析成 UTC 时间，后续重新编码摘要仍采用固定三个毫秒位。
    // 准备页只能提供已声明的小字段，故验证失败没有磁盘或 SDK 副作用。
    // 文件名由逻辑 ID 派生。此处排除路径字符，即使内部源查询另有校验。
    static const char *const keys[] = {"recordingId","startAt","endAt","availabilityRevision","savedBytes"};
    const char *id = cubee_text(v,"recordingId",64), *start = cubee_text(v,"startAt",24), *end = cubee_text(v,"endAt",24);
    // Core 的半开区间必须有正时长。协议整数范围保留 JavaScript 可以精确表示的值。
    // 这里不根据录像 ID 或用户时区推断缺失的日期，固件的本地读取层另验索引范围。
    // 缺少 savedBytes 需要实际发送。存在时必须有正长度，并计入本次总预算。
    // 浏览器负责本地文件事实，设备仍不允许因跳过记录放大申请清单。
    yyjson_val *rev = yyjson_obj_get(v,"availabilityRevision"), *saved = yyjson_obj_get(v,"savedBytes");
    if (!cubee_fields(v,keys,5) || !id || !*id ||
        id[strspn(id,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")] ||
        !cubee_export_parse(start,&item->start_us) || !cubee_export_parse(end,&item->end_us) ||
        item->end_us <= item->start_us || !yyjson_is_uint(rev) || yyjson_get_uint(rev) > CUBEE_EXPORT_MAX_SEQ ||
        (saved && !yyjson_is_null(saved) && (!yyjson_get_uint(saved) || yyjson_get_uint(saved) > CUBEE_EXPORT_MAX_SEQ)))
        return false;
    // 只在全部字段合法时提交身份和时间文本。
    // 时间范围使用左闭右开语义，录像层再次核对可读片段。
    memcpy(item->id,id,strlen(id)+1);
    memcpy(item->start,start,25);
    memcpy(item->end,end,25);
    item->revision = yyjson_get_uint(rev);
    item->saved = yyjson_get_uint(saved);
    return true;
}

// 验证整页后才推进计数器。失败页面在下次重试时直接覆盖，不能污染已接受范围。
static const char *cubee_prepare_page(struct cubee_export *x, yyjson_val *p)
{
    // 只有连续页才能安全地把数组位置绑定到 Core 的有序清单。
    // 在追加前限制本页与总长度，防止客户端利用有效 Token 申请超过授权数量的条目。
    // 单次业务录像只能出现一次。这个检查横跨已接收页面和当前页。
    // 先在临时状态进行全部校验，若页中间失败，新请求可以继续使用原来期望的 firstItem。
    // 摘要仍在最终 start 时验证，通过 prepare ACK 只说明本页已合法暂存。
    static const char *const keys[] = {"firstItem","items"};
    yyjson_val *items = yyjson_obj_get(p,"items");
    if (x->window || !cubee_fields(p,keys,2) || yyjson_get_uint(yyjson_obj_get(p,"firstItem")) != x->count+1 ||
        !yyjson_arr_size(items) || yyjson_arr_size(items) > x->limit-x->count) return "BAD_PAYLOAD";
    unsigned count = x->count, saved = x->saved_count;
    uint64_t sum = x->saved_bytes;
    size_t i, n;
    yyjson_val *v;
    yyjson_arr_foreach(items,i,n,v) {
        // 任何页内无效项都会拒绝整页，禁止对失败页面部分消费位序。
        // 浏览器给出的已保存大小也占整批预算。用剩余值比较避免累加越界。
        // 这部分只作为预算和完成计数，仍不把客户端事实当成 TF 索引事实。
        struct cubee_selection *item = &x->items[count];
        if (!cubee_item(item,v)) return "BAD_PAYLOAD";
        for (unsigned k = 0; k < count; ++k)
            if (!strcmp(item->id,x->items[k].id)) return "BAD_PAYLOAD";
        if (item->saved > CUBEE_EXPORT_LIMIT-sum) return "TOO_LARGE";
        if (item->saved) ++saved;
        sum += item->saved;
        ++count;
    }
    // 原子提交这一页的条目和计数。ACK 的 nextItem 是下个有效起始位置。
    // 重投相同页命中缓存，不会因为先前的追加已经成功而误报序号不连续。
    // 客户端重试要求原包内容稳定，不支持用后续页面修改先前保存声明。
    x->count = count;
    x->saved_count = saved;
    x->saved_bytes = sum;
    return "COMPLETED";
}

// 信用值是浏览器累计落盘字节数，不能超过已发送量，也不能因乱序回退。
static bool cubee_stream_matches(struct cubee_export *x, yyjson_val *p)
{
    // 只处理来自当前实际接收者且与当前文件绑定的确认，前一段重复 credit 不能加额度。
    // 没有明确字段关联时丢弃事实包，不会误把不属于本文件的语义当成协议错误。
    return *x->stream && yyjson_get_uint(yyjson_obj_get(p,"item")) == x->next &&
           yyjson_equals_str(yyjson_obj_get(p,"streamId"),x->stream);
}

// credit 是事实，不等待 ACK，也不占每个请求的幂等缓存。
// 它仍与请求共享浏览器的单调序号，并仅对当前文件有意义。
// 关联成立但超过已发送上限属于非法额度，应终止而不是继续读下一个块。
static int cubee_credit(struct cubee_export *x, yyjson_val *p, uint64_t seq)
{
    static const char *const keys[] = {"item","streamId","written"};
    if (x->terminal || seq <= x->input || !cubee_fields(p,keys,3) || !cubee_stream_matches(x,p)) return 0;
    x->input = seq;
    // 缺少累计计数不能拿零值当成功回授，否则错误帧会被误认为重复。
    // 较旧的累计值不能收回已发放额度。
    // 即使 UNIX 时间连续相同也依据输入序号防重放。
    yyjson_val *written = yyjson_obj_get(p,"written");
    if (!yyjson_is_uint(written) || yyjson_get_uint(written)>x->sent) return cubee_export_fail(x,"BAD_PAYLOAD");
    if (yyjson_get_uint(written) <= x->written) return 0;
    x->written = yyjson_get_uint(written);
    // 收到新额度才延长等待写入的期限。
    // 迟到的 credit 不延长独立的保存期限。
    if (!x->trailer) x->deadline = cubee_export_time(CLOCK_MONOTONIC)+18000000;
    return cubee_export_progress(x);
}

// 仅在需要新槽时回收超过一分钟的缓存，始终为 cancel 留出一个槽位。
static bool cubee_cache_ready(struct cubee_export *x, bool cancel)
{
    // 常规请求保留一个取消位置。容量检查时清理已过保护期的回执，序号水位始终保留。
    // 任意未确认请求都占一条有界缓存，满额时清理已超过最短保护时间的记录。
    // 普通操作不能抢占取消所需的槽位，避免磁盘工作在压力下无法收口。
    // 缓存回收后，原水位继续保护同一个会话，避免旧请求再次生效。
    // 仅在满额时扫描结果，避免每个分包反复遍历全部历史回执。
    unsigned limit = CUBEE_EXPORT_CACHE - !cancel;
    if (x->cached < limit) return true;
    int64_t now = cubee_export_time(CLOCK_MONOTONIC);
    for (unsigned i = 0; i < x->cached;) {
        struct cubee_reply *p = &x->replies[i];
        if (now-p->completed < 60000000) {
            ++i;
            continue;
        }
        // 无须维持缓存顺序，最后一项可以接管刚释放的槽位。
        // 尾部旧指针不再参与释放。
        free(p->request);
        free(p->ack);
        *p = x->replies[--x->cached];
    }
    return x->cached < limit;
}

// 校验过身份、时效和去重结果之后处理动作。设备只按冻结的顺序读取媒体。
static int cubee_operation(struct cubee_export *x, const struct cubee_request *r, bool cancel)
{
    yyjson_val *p = r->payload;
    // 取消仅接受用户操作、保存失败和超时三类原因。
    // 除首个终态外，后续取消不能改变实际结果。
    if (cancel) {
        static const char *const keys[] = {"reason"};
        const char *s = cubee_text(p,"reason",32);
        if (!cubee_fields(p,keys,1) || !s || (strcmp(s,"user_cancel") && strcmp(s,"save_failed") && strcmp(s,"timeout")))
            return cubee_reply(x,r,"BAD_PAYLOAD",true);
        // 成功和失败终态不会被随后到达的取消改写，也不因此再次发布进度。
        // 回复取消成功之前必须等待当前读取者归还，避免仍在后台继续读卡。
        if (!x->terminal) {
            int rc = cubee_export_release(x);
            if (rc) return rc;
            x->terminal = true;
            x->deadline = cubee_export_time(CLOCK_MONOTONIC)+15000000;
        }
        return cubee_reply(x,r,"COMPLETED",true);
    }
    // 从此处开始处理可可信关联的新请求，业务拒绝也不会允许较旧请求越过去。
    // 已知终态不支持再次 prepare 或 start，取消可幂等返回清理完成。
    if (x->terminal) return cubee_reply(x,r,"BAD_PAYLOAD",true);
    if (!strcmp(r->kind,"recording.export.prepare")) return cubee_reply(x,r,cubee_prepare_page(x,p),true);
    if (!strcmp(r->kind,"recording.export.start")) {
        static const char *const keys[] = {"windowBytes"};
        // 冻结清单、确认窗口、核对摘要这三个动作是打开任何本地文件之前的总门禁。
        // 不为缺页或摘要不一致的请求尝试用本地目录补齐，避免擅自改变选片范围。
        // start 失败是这次请求的明确错误，浏览器可以直接结束当前保存流程。
        // ACK 只确认整份清单已验证，尚未承诺每项仍可从当前 TF 卷读取。
        uint64_t window = yyjson_get_uint(yyjson_obj_get(p,"windowBytes"));
        if (!cubee_fields(p,keys,1) || x->window || x->count != x->limit || window < CUBEE_EXPORT_CHUNK ||
            window > CUBEE_EXPORT_WINDOW || !cubee_manifest(x)) return cubee_reply(x,r,"BAD_PAYLOAD",true);
        x->window = window;
    } else if (!strcmp(r->kind,"recording.export.saved")) {
        // 只能为当前流结算保存，序号或流 ID 不匹配会导致失败 ACK。
        // 重复请求由外层根据 reqId 回原 ACK，不使用文件已切换后的状态否定过去的成功。
        // 精确大小与开流声明相同，写满计数不能代替浏览器对本地关闭成功的确认。
        // 零字节文件没有完整 MP4 流头，不能通过保存回执推进。
        static const char *const keys[] = {"item","streamId","bytes"};
        if (!cubee_fields(p,keys,3) || !x->trailer || !cubee_stream_matches(x,p) ||
            !x->size || yyjson_get_uint(yyjson_obj_get(p,"bytes")) != x->size)
            return cubee_reply(x,r,"BAD_PAYLOAD",true);
        // 整批预算含已确认尺寸。此处只处理当前文件一次，缓存 ACK 防止重复扣减。
        // 可靠通道先提交保存 ACK，随后才允许提交下一段第一个媒体包。
        x->saved_bytes += x->size;
        ++x->saved_count;
    } else return cubee_reply(x,r,"UNSUPPORTED_TYPE",true);
    // 发送顺序不能和可靠通道的 ACK 顺序竞争，后续读取任务在 ACK 提交后创建。
    // 只有可靠发送成功后才允许启动下一项。
    int rc = cubee_reply(x,r,"COMPLETED",true);
    return rc ? rc : cubee_export_advance(x);
}

// 先重放相同正文，再检查序号和时效，网络重投不能重复消费额度。
static int cubee_receive(struct cubee_export *x, const struct cubee_request *r, yyjson_val *root)
{
    // SDK 已证实当前发送者后才可能向它返回可关联的错误，随机房间数据直接丢弃。
    // 不使用错误会话号构造回执，只关联来自实际授权对端的请求 ID。
    bool target = yyjson_equals_str(yyjson_obj_get(root,"sessionId"),x->session) &&
                  yyjson_equals_str(yyjson_obj_get(root,"deviceId"),x->device);
    // 序号最大值与浏览器可精确表示的整数范围一致。
    // 禁止负数、浮点序号和无效时间透传。
    uint64_t seq = yyjson_get_uint(yyjson_obj_get(root,"seq"));
    double ts = yyjson_get_num(yyjson_obj_get(root,"ts"));
    bool timing = seq && seq <= CUBEE_EXPORT_MAX_SEQ && ts > 0 && ts <= 253402300799.0;
    // credit 没有请求过期时间，也不等待设备 ACK。
    // 伪造的会话身份不能消耗输入序号。
    if (!strcmp(r->kind,"recording.export.credit")) {
        if (!target || !timing || yyjson_obj_get(root,"expiresAt")) return 0;
        return cubee_credit(x,r->payload,seq);
    }
    if (!target) return cubee_reply(x,r,"SESSION_MISMATCH",false);
    // 先检查重复请求，再判断时效或序号。已执行请求超过接单期仍可返回原结果。
    // 同 ID 内容冲突仅反馈当前包错误，不能覆盖原缓存以改变之前的执行结论。
    for (unsigned i = 0; i < x->cached; ++i) {
        struct cubee_reply *old = &x->replies[i];
        if (strcmp(old->id,r->id)) continue;
        if (strlen(old->request) != r->length || memcmp(old->request,r->body,r->length))
            return cubee_reply(x,r,"BAD_PAYLOAD",false);
        return cubee_room_data(x->room,x->viewer,CUBEE_EXPORT_TOPIC,(uint8_t *)old->ack,strlen(old->ack));
    }
    // 线协议使用 Unix 秒数，含毫秒精度。秒值的窗口与本机读盘计时分离。
    // 本端主动进度使用自己的序号，设备不接受客户端把本端 ACK 序号用作请求序号。
    // 远超当前时间的秒值与毫秒误传都不应当成为可长期接单的请求。
    double expires = yyjson_get_num(yyjson_obj_get(root,"expiresAt"));
    double now = (double)cubee_export_time(CLOCK_REALTIME)/1000000.0;
    if (!timing || !yyjson_is_obj(r->payload) || expires <= 0 || expires > 253402300799.0 ||
        fabs(expires-ts-5) > 0.000001) return cubee_reply(x,r,"BAD_PAYLOAD",false);
    // 已知重复包在前面单独处理。
    // 未知旧序号被明确拒绝，不能驱动任何状态变化。
    if (seq <= x->input) return cubee_reply(x,r,"STALE_SEQ",false);
    if (expires <= now || expires > now+10) return cubee_reply(x,r,"EXPIRED",false);
    // 控制包数量有上限，瞬时拥塞不能影响已经保留的确认依据。
    // 拒绝时不推进输入水位。
    bool cancel = !strcmp(r->kind,"recording.export.cancel");
    if (!cubee_cache_ready(x,cancel)) return cubee_reply(x,r,"BUSY",false);
    x->input = seq;
    return cubee_operation(x,r,cancel);
}

// 房间已核验真实发件人。这里拒绝反向 ACK、超长信封和不属于本协议的消息。
int cubee_export_control(struct cubee_export *x, const uint8_t *data, size_t len)
{
    // ackOf 仅设备发送的确认使用，客户端声称自己在确认其它设备请求不能推进状态。
    // 控制队列与文件块分开计费。
    // 任何尺寸超过控制协议上限的数据不应分配解析文档。
    if (!data || !len || len > 1024) return 0;
    static const char *const keys[] = {"schemaVersion","topic","type","reqId","sessionId","deviceId",
                                       "source","target","seq","ts","expiresAt","payload"};
    yyjson_doc *doc = yyjson_read((const char *)data,len,0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    struct cubee_request req = {cubee_text(root,"reqId",39),cubee_text(root,"type",128),data,len,
                                yyjson_obj_get(root,"payload")};
    // 仅允许浏览器发送到设备的请求。
    // 无有效请求身份时不返回无法关联的响应。
    int rc = 0;
    if (req.id && *req.id && req.kind && cubee_fields(root,keys,12) &&
        yyjson_get_uint(yyjson_obj_get(root,"schemaVersion")) == 1 &&
        yyjson_equals_str(yyjson_obj_get(root,"topic"),CUBEE_EXPORT_TOPIC) &&
        yyjson_equals_str(yyjson_obj_get(root,"source"),"viewer") &&
        yyjson_equals_str(yyjson_obj_get(root,"target"),"device")) rc = cubee_receive(x,&req,root);
    yyjson_doc_free(doc);
    return rc;
}
