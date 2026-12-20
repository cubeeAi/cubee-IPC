// 从原设备配置取得 MQTT 连接参数。诊断不会写状态、申请媒体或执行硬件命令。
// 平台信封与配置字段对齐平台 getConfig 合同，版本或身份不匹配时不应用。
#define _POSIX_C_SOURCE 200809L
#include "config_probe.h"
#include "cubee_config.h"
#include "cubee_mqtt.h"

#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "json_fields.h"

#include "query.h"

// cubee_query_new 沿用 128 位随机 reqId，重试时重复发送同一份正文。
// 不允许退回基于时间或设备号的可碰撞身份。
// 后台运行和一次性诊断采用相同请求格式。
// 调用者负责在同一操作的各次重试间保留结果。
int cubee_query_new(struct cubee_query *q)
{
    static const char digits[] = "0123456789abcdef";
    uint8_t raw[16];
    // 随机源读取完毕后再把身份编码进请求。
    // 发行镜像提供内核随机源。
    // 短读要继续补齐，不能使用未初始化字节。
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    size_t pos = 0;
    while (pos < sizeof(raw)) {
        ssize_t n = read(fd, raw + pos, sizeof(raw) - pos);
        // 被信号打断时继续向原有缓冲追加。
        // 真正的读取失败则使整个请求无法创建。
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        pos += (size_t)n;
    }
    // 随机数据必须全部可用。
    // 不能把只读到的前缀作为完整身份。
    if (close(fd) || pos != sizeof(raw)) return -EIO;
    for (unsigned i = 0; i < sizeof(raw); ++i) {
        // 每个字节按高位在前编码。
        // 平台只看到不包含设备私密字段的操作标识。
        q->req[2*i] = digits[raw[i] >> 4];
        q->req[2*i+1] = digits[raw[i] & 15];
    }
    // 这里唯一的字符串插值来自上面的十六进制编码，不接受用户 JSON 片段。
    // 首次创建时确定 Unix 秒。
    // 后续重发不再读取实时时钟。
    time_t now = time(NULL);
    if (now < 0) return -EIO;
    int n = snprintf(q->data, sizeof(q->data),
        "{\"schemaVersion\":1,\"reqId\":\"%s\",\"type\":\"getConfig\",\"ts\":%lld,\"payload\":{}}",
        q->req, (long long)now);
    return n > 0 && (size_t)n < sizeof(q->data) ? 0 : -EIO;
}

// cubee_reject 明确告诉平台诊断通道没有业务执行器。
// 不能因为 Broker 已接收数据而伪造 ACCEPTED 或 DONE。
int cubee_reject(struct cubee_mqtt *c, struct cubee_query *q, yyjson_val *root, const char *id, const char *code)
{
    // 命令的传输包号可能变化。
    // 只根据已校验的 reqId 定位缓存记录。
    struct cubee_rejection *record = NULL;
    for (unsigned i = 0; i < 128; ++i) {
        if (!code && !strcmp(q->cache[i].id, id)) {
            record = &q->cache[i];
            break;
        }
    }
    if (!record) {
        // 第一次处理时确定拒绝时间和类别。
        // 重复到达时连不同的正文也不得改变历史结果。
        time_t now = time(NULL);
        if (now < 0) return -EIO;
        // 采用固定容量的先进先出替换。
        // 缓存满时不会追加分配。
        record = &q->cache[q->next++ % 128];
        memcpy(record->id, id, strlen(id)+1);
        record->when = now;
        // 区分无效请求体和没有执行器的合法请求。
        // 两者均不能写入任何设备状态。
        record->code = code ? code : yyjson_is_obj(yyjson_obj_get(root, "payload")) ? "UNSUPPORTED" : "BAD_PAYLOAD";
    }
    // 原样回执外部 reqId 之前必须进行 JSON 转义。
    // 即使标识带有双引号或反斜线，也只能写入一个字符串字段。
    char *quoted = yyjson_val_write(yyjson_obj_get(root, "reqId"), 0, NULL);
    if (!quoted) return -ENOMEM;
    // 预留最坏情况下每个输入字节转成六字节转义的空间。
    // 仍需检查最终格式化长度。
    char ack[1750];
    int n = snprintf(ack, sizeof(ack),
        "{\"schemaVersion\":1,\"reqId\":%s,\"ok\":false,\"code\":\"%s\",\"ts\":%lld}",
        quoted, record->code, (long long)record->when);
    // 转义副本只在格式化时借用。
    // 发送失败也不会遗留分配。
    free(quoted);
    if (n <= 0 || (size_t)n >= sizeof(ack)) return -EMSGSIZE;
    int rc = cubee_mqtt_publish(c, CUBEE_ACK, ack, (size_t)n, 1);
    // 通过可靠主题发送的拒绝也需要等待自己的传输确认。
    if (!rc) ++q->pending;
    return rc;
}

// cubee_config_result 对匹配当前操作的响应作最终业务校验。
// 产品标识沿用已有 Cubee 合同，不能接受相邻设备或其他产品的配置。
// 只有范围有效的整数周期才可以向主控交付。
static int cubee_config_result(struct cubee_query *q, yyjson_val *root, const char *device)
{
    static const char *const keys[] = {"deviceId","model","productKey","telemetryIntervalSec","schemaVersion"};
    // 先核对外层操作结果。
    // 不能把失败信封携带的旧配置应用到本次连接。
    yyjson_val *body = yyjson_obj_get(root, "payload");
    if (!yyjson_is_true(yyjson_obj_get(root, "ok")) ||
        !yyjson_equals_str(yyjson_obj_get(root, "code"), "DONE")) return -EACCES;
    // 校验产品和设备双重绑定。
    // 相邻设备的合法响应不能跨连接应用。
    if (!cubee_fields(body, keys, sizeof(keys)/sizeof(*keys)) ||
        !yyjson_equals_str(yyjson_obj_get(body, "deviceId"), device) ||
        !yyjson_equals_str(yyjson_obj_get(body, "productKey"), "RNHLKVOHWCHQ") ||
        yyjson_get_uint(yyjson_obj_get(body, "schemaVersion")) != 1 ||
        !cubee_optional(body, "model", 100)) return -EPROTO;
    // 在原始六十四位值上检查范围。
    // 截断后再比较可能接受过大的周期。
    uint64_t interval = yyjson_get_uint(yyjson_obj_get(body, "telemetryIntervalSec"));
    if (!interval || interval > 86400) return -ERANGE;
    q->interval = (unsigned)interval;
    return 0;
}

// cubee_query_event 区分可靠发布确认、其他参与者命令和当前配置响应。
// 传输层接纳之后才发 PUBACK。格式错误的业务消息不会变成成功结果。
// 不保留借用的 MQTT 载荷，也不会以未知消息刷新请求重试计时。
int cubee_query_event(struct cubee_mqtt *c, struct cubee_query *q,
                             const struct cubee_message *m, const char *device)
{
    // 无包号的事件只来源于已经匹配本地窗口的 PUBACK。
    // 不能解析成 JSON 正文。
    if (!m->packet) {
        if (m->topic == CUBEE_REQUEST) q->confirmed = true;
        else if (m->topic == CUBEE_ACK && q->pending) --q->pending;
        else return -EPROTO;
        return 0;
    }
    // 限制常规信封的顶层字段。
    // 业务 payload 的合同由对应消息处理器检查。
    static const char *const keys[] = {"schemaVersion","reqId","type","ts","payload","mediaConnection",
                                      "ok","code","message"};
    // 输入区已经由 MQTT 限制为十六 KiB。
    // 解析器使用普通模式，不修改接收缓冲。
    yyjson_doc *doc = yyjson_read((const char *)m->payload, m->size, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *id = cubee_text(root, "reqId", 256);
    const char *type = cubee_text(root, "type", 64);
    int rc = 0;
    // 合同不匹配的其他消息不会改变当前配置。
    // 继续等到匹配响应或者原期限结束。
    if (id && *id && type && *type && cubee_fields(root, keys, sizeof(keys)/sizeof(*keys)) &&
        yyjson_get_uint(yyjson_obj_get(root, "schemaVersion")) == 1 && cubee_seconds(root) &&
        cubee_optional(root, "message", 1024) && cubee_optional(root, "code", 64) &&
        (m->topic != CUBEE_RESPONSE || !yyjson_obj_get(root,"mediaConnection"))) {
        // 类型相同也必须核对请求身份。
        // 设备不能用上一次连接的成功响应完成新诊断。
        // 取得目标配置后，迟到或重复的响应不再改变本次诊断结果。
        if (!q->interval && m->topic == CUBEE_RESPONSE && !strcmp(id, q->req) && !strcmp(type,"getConfig"))
            rc = cubee_config_result(q, root, device);
        else if (m->topic == CUBEE_COMMAND && !yyjson_obj_get(root, "ok") &&
                 !yyjson_obj_get(root, "code") && !yyjson_obj_get(root, "message"))
            rc = cubee_reject(c, q, root, id, NULL);
    }
    // 所有持久字段均已单独复制。
    // 归还 DOM 后不再读取消息字符串。
    yyjson_doc_free(doc);
    // 业务失败已经被本地接纳，仍需完成传输确认。
    // 若拒绝结果因上行窗口耗尽而未能投递，则关闭连接等待平台重发。
    if (rc == -EAGAIN || rc == -ENOMEM) return rc;
    // 即使平台返回不通过也要避免重复消费同一响应。
    // 传输失败优先结束本次连接。
    int ack = cubee_mqtt_accept(c, m->packet);
    return ack ? ack : rc;
}

// cubee_query_run 在五秒的业务窗口内处理乱序到达的响应和传输确认。
// 三轮共用同一 reqId、时间戳和请求字节，每次传输的 MQTT 报文号单独分配。
static int cubee_query_run(struct cubee_mqtt *c, const char *device, struct cubee_query *q)
{
    int rc = cubee_query_new(q);
    if (rc) return rc;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        // 再次发送只清除上一轮传输确认。
        // 原始业务请求内容保持不变。
        q->confirmed = false;
        rc = cubee_mqtt_publish(c, CUBEE_REQUEST, q->data, strlen(q->data), 1);
        if (rc) return rc;
        // 操作期限使用单调时钟。
        // 时区调整或网络校时不应触发额外请求。
        struct timespec start;
        if (clock_gettime(CLOCK_MONOTONIC, &start)) return -errno;
        while (!q->confirmed || !q->interval || q->pending) {
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now)) return -errno;
            // 秒与纳秒分别计算，容许跨秒借位。
            // 转换为毫秒后只传递剩余时间。
            int64_t elapsed = (now.tv_sec - start.tv_sec)*1000LL +
                              (now.tv_nsec - start.tv_nsec)/1000000;
            if (elapsed >= 5000) break;
            struct cubee_message msg;
            // 到达其他命令时窗口仍然继续计时。
            // 不能因为收到无关消息持续续期。
            rc = cubee_mqtt_read(c, &msg, 5000-(int)elapsed);
            if (rc == -ETIMEDOUT) break;
            if (rc) return rc;
            rc = cubee_query_event(c, q, &msg, device);
            if (rc) return rc;
        }
        // 成功条件也包括已生成的命令拒绝全部送达 Broker。
        if (q->confirmed && q->interval && !q->pending) return 0;
        // 传输本身超时不能在失效连接上追加新请求。
        // 只有业务响应缺失才可重发。
        if (!q->confirmed || q->pending) break;
    }
    return -ETIMEDOUT;
}

// cubee_observe 持续使用已经完成订阅和业务握手的同一连接。
// 观察期不连接媒体、不上报遥测，收到命令仍需明确拒绝。
// 任何传输异常直接结束本轮，不允许重连后继续累计时间。
static int cubee_observe(struct cubee_mqtt *c, const char *device, struct cubee_query *q,
                         unsigned hold_ms)
{
    if (!hold_ms) return 0;
    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC,&start)) return -errno;
    for (;;) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC,&now)) return -errno;
        // 已收到的业务包不延长授权观察时间。
        // 在最终不足一毫秒时按整毫秒向上取整，避免提前完成。
        int64_t elapsed = (now.tv_sec-start.tv_sec)*1000000000LL + now.tv_nsec-start.tv_nsec;
        int64_t left = hold_ms*1000000LL-elapsed;
        if (left <= 0) return q->pending ? -ETIMEDOUT : 0;
        // 单次读取最多跨一个保活周期。内部自动调度 PINGREQ 和确认期限。
        int wait = left > 40000000000LL ? 40000 : (int)((left+999999)/1000000);
        struct cubee_message msg;
        int rc = cubee_mqtt_read(c,&msg,wait);
        if (rc == -ETIMEDOUT) continue;
        if (!rc) rc = cubee_query_event(c,q,&msg,device);
        if (rc) return rc;
    }
}

// 探测和常驻连接共用凭据读取入口，日志不记录环境变量的值。
// 自定义信任文件仍使用原上限，拒绝空文件和特殊设备。
int cubee_broker_config(const struct cubee_config *cfg, struct cubee_broker *out)
{
    const char *ca = cfg->mqtt.ca_cert_file, *env = cfg->mqtt.secret_env;
    if (!*env || strchr(env, '=')) return -EINVAL;
    if (*ca) {
        struct stat st;
        if (stat(ca, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 256*1024)
            return -EINVAL;
    }
    const char *secret = getenv(env);
    if (!secret || !*secret || !*cfg->mqtt.broker) return -EINVAL;
    *out = (struct cubee_broker){.endpoint=cfg->mqtt.broker, .device=cfg->device_id,
                                   .secret=secret, .ca=ca};
    return 0;
}

// 诊断只使用平台连接，不初始化 RTC 或打开存储。
int cubee_probe_mqtt(const struct cubee_config *cfg, unsigned hold_ms, unsigned *interval)
{
    if (!cfg || !interval || hold_ms > 600000) return -EINVAL;
    struct cubee_broker options;
    int rc = cubee_broker_config(cfg, &options);
    if (rc) return rc;
    const char *device = cfg->device_id;
    // 拒绝缓存放在堆上。
    // 控制线程栈无需容纳全部一百二十八个历史身份。
    struct cubee_query *q = calloc(1, sizeof(*q));
    if (!q) return -ENOMEM;
    // 诊断模式不创建 WebRTC 全局资源。两种网络用途共用同一 TLS 构建。
    rc = -EIO;
    if (curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK) {
        // 同一连接完成订阅与应用层响应检查。
        // 不能依赖重新建立的连接掩盖中间断线。
        struct cubee_mqtt *client = NULL;
        rc = cubee_mqtt_open(&client, &options);
        if (!rc) rc = cubee_query_run(client, device, q);
        // 配置查询和观察阶段共享拒绝缓存，跨阶段重投保持原始结果。
        if (!rc) rc = cubee_observe(client,device,q,hold_ms);
        if (!rc) *interval = q->interval;
        // 先回收持有 TLS 句柄的连接，再释放进程级网络资源。
        cubee_mqtt_close(&client);
        curl_global_cleanup();
    }
    free(q);
    return rc;
}
