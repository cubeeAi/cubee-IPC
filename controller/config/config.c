// 只读设备配置。读取成功不代表平台、相机或 TF 卡已经可用。
#include "cubee_config.h"
#include "json_load.h"
#include <regex.h>

// 仅允许固定的 COS 桶域名，不接受 URL、端口、通配符或自建域名。
// 没有本地授权时不启用上传，也不从平台回执中扩充名单。
static bool cubee_hosts(yyjson_val *upload, struct cubee_config *c)
{
    // 只从出厂配置收集目标主机，未提供分组、列表或空数组都保持零授权。
    // 列表不参与网络探测，离线校验不会产生 DNS 请求。
    if (!upload || yyjson_is_null(upload)) return true;
    if (!CUBEE_KEYS(upload, "allowed_hosts")) return false;
    yyjson_val *list = yyjson_obj_get(upload, "allowed_hosts");
    if (!list || yyjson_is_null(list)) return true;
    if (!yyjson_is_arr(list) || yyjson_arr_size(list) > 4) return false;
    // 桶名称后必须紧跟数字账户后缀，区域也只能出现在固定域名的单层标签内。
    // 正则只在出现列表时编译一次，循环结束后统一释放。
    regex_t re;
    if (regcomp(&re, "^[a-z0-9][a-z0-9-]{0,62}-[0-9]+[.]cos[.][a-z0-9-]+[.]myqcloud[.]com$",
                REG_EXTENDED | REG_NOSUB)) return false;
    // 比较完整的小写域名，避免以相似后缀冒充已授权的桶。
    // 列表最多四项，顺序查重无需常驻额外索引。
    bool ok = true;
    for (size_t i = 0; ok && i < yyjson_arr_size(list); ++i) {
        yyjson_val *v = yyjson_arr_get(list, i);
        const char *s = yyjson_get_str(v);
        // 先用文档长度限制输入，再与 C 字符串长度比较。
        // 这样带有嵌入空字符的域名无法让解析器和上传层看到不同目标。
        ok = s && yyjson_get_len(v) <= 253 && strlen(s) == yyjson_get_len(v) &&
             !regexec(&re, s, 0, NULL, 0);
        for (unsigned j = 0; ok && j < i; ++j) ok = strcmp(s, c->allowed_hosts[j]) != 0;
        // 域名指针生命周期与整份配置一致，后续任意字段失败均丢弃整个结果。
        if (ok) c->allowed_hosts[c->host_count++] = s;
    }
    regfree(&re);
    return ok;
}

// 先以 64 位无符号数读取，再核对目标位宽。
// JSON 浮点、负数和超范围整数不能截断为合法默认值。
static bool cubee_number(yyjson_val *obj, const char *key, uint64_t max, uint64_t *out)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (v && !yyjson_is_null(v) && !yyjson_is_uint(v)) return false;
    // 未找到或显式 null 时读取为零。
    // 是否允许零由字段所属模块决定，例如实际帧上限必须非零。
    *out = yyjson_get_uint(v);
    return *out <= max;
}

// 与原有配置约定一致，缺省或显式的零表示采用本地默认值。
// 平台动态策略与设备出厂默认值分别解析。
static bool cubee_uint_default(yyjson_val *obj, const char *key, unsigned def, unsigned *out)
{
    uint64_t n;
    if (!cubee_number(obj, key, UINT32_MAX, &n)) return false;
    // 秒数、条数和比例具有相同的缺省语义。
    // 容量字段单独读取，保留超过 32 位的字节数。
    *out = n ? (unsigned)n : def;
    return true;
}

// 本地自动挂载使用完整卡身份与卷号。
// 启动时只校验结构，访问分区前还要读取内核属性并验证真实介质。
static bool cubee_identity(yyjson_val *v, struct cubee_config *c)
{
    if (!v || yyjson_is_null(v)) return true;
    if (!CUBEE_KEYS(v, "card_cid", "volume_id", "start_sector", "sectors")) return false;
    // 卷序列可能在重新格式化时变化，物理 CID 和分区起点仍应与当前卡一致。
    // 单独匹配卷号无法批准挂载。
    struct cubee_mount_identity *id = &c->identity;
    // 这里的上限保证固定数组还容得下结尾的空字符。
    // 十六进制格式和几何范围交由存储校验器统一判断。
    const char *cid = cubee_text(v, "card_cid", 32), *volume = cubee_text(v, "volume_id", 8);
    if (!cid || !volume || !cubee_number(v, "start_sector", UINT64_MAX, &id->start_sector) ||
        !cubee_number(v, "sectors", UINT64_MAX, &id->sectors)) return false;
    // 拷贝至独立对象，卷号变化时无需修改配置文档里的字符串。
    strcpy(id->card_cid, cid);
    strcpy(id->volume_id, volume);
    // 录像选项指向本对象内部，调用方借用期间不得直接搬移配置结构。
    c->recording.auto_mount = id;
    return true;
}

// 只读取布尔开关。停用状态下仍校验规则，避免在远程启用时才发现错误。
static bool cubee_enabled(yyjson_val *obj, bool *out)
{
    yyjson_val *v = yyjson_obj_get(obj, "enabled");
    // 未声明开关即为关闭。
    // 字符串形式的真值不能通过校验，避免配置拼写错误触发设备动作。
    *out = yyjson_is_true(v);
    return !v || yyjson_is_null(v) || yyjson_is_bool(v);
}

// 坐标按万分比传递，几何和行为约束由录像模块的统一校验器检查。
// 多于四条规则时直接拒绝，防止配置静默截断。
static bool cubee_rules(yyjson_val *v, struct cubee_detection_config *d)
{
    if (!v || yyjson_is_null(v)) return true;
    if (!CUBEE_KEYS(v, "enabled", "rules") || !cubee_enabled(v, &d->enabled)) return false;
    // 允许只声明检测开关，具体规则的缺省处理由录像模块负责。
    // 逐条读取时保持配置顺序。
    yyjson_val *list = yyjson_obj_get(v, "rules");
    if (!list || yyjson_is_null(list)) return true;
    if (!yyjson_is_arr(list) || yyjson_arr_size(list) > 4) return false;
    for (size_t i = 0; i < yyjson_arr_size(list); ++i) {
        yyjson_val *r = yyjson_arr_get(list, i);
        if (!CUBEE_KEYS(r, "id", "behavior", "x1", "y1", "x2", "y2")) return false;
        // 规则文本写入固定数组，运行时可复制规则而不依赖 JSON 文档。
        // ID 与行为名称的容量取自目标结构，预留尾部终止符。
        struct cubee_detection_rule *rule = &d->rules[i];
        const char *id = cubee_text(r, "id", sizeof(rule->id)-1);
        const char *behavior = cubee_text(r, "behavior", sizeof(rule->behavior)-1);
        if (!id || !behavior) return false;
        strcpy(rule->id, id);
        strcpy(rule->behavior, behavior);
        // 原点也是合法坐标，未提供的坐标与整数零等价。
        // 在窄化成 int 之前完成范围检查。
        const char *names[] = {"x1", "y1", "x2", "y2"};
        // 名称和目标成员按相同顺序配对。
        // 四个分量都检查完毕才增加有效条数。
        int *positions[] = {&rule->x1, &rule->y1, &rule->x2, &rule->y2};
        for (unsigned j = 0; j < 4; ++j) {
            uint64_t n;
            if (!cubee_number(r, names[j], 10000, &n)) return false;
            *positions[j] = (int)n;
        }
        // 后续规则解析一旦失败，外层会丢弃整个快照，避免发布半套检测配置。
        ++d->count;
    }
    return true;
}

// 录像被显式启用时必须有真实采集进程，且事件与连续模式互斥。
// 可选自动挂载身份的校验与存储工具使用同一套路径规则。
static bool cubee_record_config(yyjson_val *v, struct cubee_config *c)
{
    if (!v || yyjson_is_null(v)) {
        // 缺少本地录像块时，仅查询或远程显式设置才使用这些默认值。
        struct cubee_recording_options *o = &c->recording;
        // 路径默认值限定为第一张卡的第一个分区。
        // 录像根路径来自独立的 storage 分组，这里不覆盖它。
        o->storage.device = "/dev/mmcblk0p1";
        o->storage.mount_point = "/mnt/mmcblk0p1";
        o->mode = "continuous";
        // 预留空间按字节记录，容量比例和片段数量是另外两条独立约束。
        // 同步间隔表示录制过程中的落盘周期。
        o->segment_seconds = 600;
        o->reserve_bytes = 256u*1024*1024;
        o->usage_percent = 95;
        o->max_segments = 16384;
        o->sync_seconds = 5;
        return true;
    }
    if (!CUBEE_KEYS(v, "enabled", "mode", "device", "mount_point", "segment_seconds",
                    "max_bytes", "reserve_bytes", "usage_percent", "max_segments",
                    "sync_seconds", "auto_mount", "detection")) return false;
    // 是否提供分组与是否主动录像分别记录。
    // 本地关闭时仍需保留参数以便查询。
    c->has_recording = true;
    struct cubee_recording_options *o = &c->recording;
    // 可选字符串返回空串表示未给出，空指针表示类型或长度错误。
    // 必须先识别错误再填充默认值。
    o->mode = cubee_optional(v, "mode", 32);
    o->storage.device = cubee_optional(v, "device", 4096);
    o->storage.mount_point = cubee_optional(v, "mount_point", 4096);
    // 启用时要求明确模式和本地采集程序。
    // 不能通过后面的默认值将缺少必要字段的请求变成启动命令。
    if (!o->mode || !o->storage.device || !o->storage.mount_point ||
        !cubee_enabled(v, &o->enabled) || (o->enabled && (!*o->mode || !*c->media.executable)))
        return false;
    // 默认值只用于已存在的录像块，不在缺少配置时主动接管存储卡。
    if (!*o->mode) o->mode = "continuous";
    if (!*o->storage.device) o->storage.device = "/dev/mmcblk0p1";
    if (!*o->storage.mount_point) o->storage.mount_point = "/mnt/mmcblk0p1";
    // 先验证存储类型能表示每个数字，再交给录像校验器判断允许范围。
    // 未给出 max_bytes 时保留零值，仍受卷容量和预留空间约束。
    if (!cubee_uint_default(v, "segment_seconds", 600, &o->segment_seconds) ||
        !cubee_uint_default(v, "usage_percent", 95, &o->usage_percent) ||
        !cubee_uint_default(v, "max_segments", 16384, &o->max_segments) ||
        !cubee_uint_default(v, "sync_seconds", 5, &o->sync_seconds) ||
        !cubee_number(v, "max_bytes", UINT64_MAX, &o->max_bytes) ||
        !cubee_number(v, "reserve_bytes", UINT64_MAX, &o->reserve_bytes) ||
        !cubee_identity(yyjson_obj_get(v, "auto_mount"), c) ||
        !cubee_rules(yyjson_obj_get(v, "detection"), &o->detection)) return false;
    // 默认保留 256 MiB 供写入结束、索引提交等操作使用。
    // 字节预算按二进制单位换算。
    if (!o->reserve_bytes) o->reserve_bytes = 256u * 1024 * 1024;
    return !cubee_recording_validate(o);
}

// 校验已知字段后再借用文本，缺少可选分组不影响离线诊断。
// 解码期间不读取口令或入房凭证，不访问媒体和存储路径。
static bool cubee_config_read(yyjson_val *root, struct cubee_config *c)
{
    // 顶层和各子对象分别列出允许的键。
    // 只有通过字段名和重复项校验后才读取业务内容。
    if (!CUBEE_KEYS(root, "device_id", "installed_inventory_file", "control_state_file",
                    "mqtt", "livekit", "media", "storage", "recording", "thumbnail_upload"))
        return false;
    yyjson_val *m = yyjson_obj_get(root, "media"), *q = yyjson_obj_get(root, "mqtt");
    yyjson_val *l = yyjson_obj_get(root, "livekit"), *s = yyjson_obj_get(root, "storage");
    // 媒体分组包含必填的本地套接字和帧大小，其他连接参数可以按运行方式省略。
    // 显式提供的分组必须是结构正确的对象。
    if (!CUBEE_KEYS(m, "executable", "board_config", "socket_path", "max_payload_bytes") ||
        (q && !CUBEE_KEYS(q, "broker", "secret_env", "ca_cert_file")) ||
        (l && !CUBEE_KEYS(l, "url", "token_env", "talker_identity", "ca_cert_file")) ||
        (s && !CUBEE_KEYS(s, "application_root", "recording_root"))) return false;
    // device_id 直接进入 MQTT 主题，不能包含路径分隔符和通配符。
    c->device_id = cubee_text(root, "device_id", 128);
    if (!c->device_id || !*c->device_id ||
        c->device_id[strspn(c->device_id, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")])
        return false;
    // 状态文件和已安装清单各有读写边界。
    // 配置加载仅保留路径，不创建控制日志或更新设备清单。
    c->control_state_file = cubee_optional(root, "control_state_file", 4096);
    c->installed_inventory_file = cubee_optional(root, "installed_inventory_file", 4096);
    // MQTT 口令由运行期按环境变量名取得。
    // 与 LiveKit 分别保存各自的信任证书路径。
    c->mqtt.broker = cubee_optional(q, "broker", 2048);
    c->mqtt.secret_env = cubee_optional(q, "secret_env", 255);
    c->mqtt.ca_cert_file = cubee_optional(q, "ca_cert_file", 4096);
    // 直接入房配置独立于 MQTT 已签发的短期凭证。
    // 对讲发送者以单独的身份字段保存。
    c->livekit = (struct cubee_livekit_config){cubee_optional(l, "url", 2048),
        cubee_optional(l, "token_env", 255), cubee_optional(l, "talker_identity", 4096),
        cubee_optional(l, "ca_cert_file", 4096)};
    // 可执行文件和板级配置供主动启动采集进程使用。
    // 套接字路径即使连接外部常驻服务也必须给出。
    c->media.executable = cubee_optional(m, "executable", 4096);
    c->media.board_config = cubee_optional(m, "board_config", 4096);
    c->media.socket_path = cubee_text(m, "socket_path", 4096);
    // 应用文件与可替换卡上的录像分别指定目录。
    // 录像根路径必须先读取，后面校验挂载关系时要引用它。
    c->application_root = cubee_optional(s, "application_root", 4096);
    c->recording.storage.recording_root = cubee_optional(s, "recording_root", 4096);
    // 帧上限必须在分配缓冲区之前明确给出。
    // 文件名字段只在实际执行所选命令时打开。
    uint64_t max;
    if (!cubee_number(m, "max_payload_bytes", 2*1024*1024, &max) || !max) return false;
    c->media.max_payload_bytes = (uint32_t)max;
    // 短路判断先排除格式错误的可选值，再进入依赖这些字符串的分组。
    // 这样既保留未配置的空串，也不让错误类型被误认为缺省。
    return c->control_state_file && c->installed_inventory_file && c->mqtt.broker &&
        c->mqtt.secret_env && c->mqtt.ca_cert_file && c->livekit.url && c->livekit.token_env &&
        c->livekit.talker_identity && c->livekit.ca_cert_file && c->media.executable &&
        c->media.board_config && c->media.socket_path && *c->media.socket_path &&
        c->application_root && c->recording.storage.recording_root &&
        cubee_hosts(yyjson_obj_get(root, "thumbnail_upload"), c) &&
        cubee_record_config(yyjson_obj_get(root, "recording"), c);
}

// 调用者只会拿到完整、可用的配置快照。
// 文件读取上限与历史设备一致，解析失败后不保留任何指向文档的字段。
int cubee_config_load(const char *path, struct cubee_config **out)
{
    if (!out) return -EINVAL;
    *out = NULL;
    yyjson_doc *doc = NULL;
    int rc = cubee_json_load(path, 65536, &doc);
    if (rc) return rc;
    // 零初始化保证列表计数和未提供的开关具有确定的初始值。
    // 配置对象和文档在校验期间都由本函数管理。
    struct cubee_config *c = calloc(1, sizeof(*c));
    if (!c || !cubee_config_read(yyjson_doc_get_root(doc), c)) {
        yyjson_doc_free(doc);
        rc = c ? -EINVAL : -ENOMEM;
        free(c);
        return rc;
    }
    // 此后配置持有文档，借用的路径和域名只能使用到配置释放前。
    // 释放时无需逐个遍历这些字符串。
    c->document = doc;
    *out = c;
    return 0;
}

// 应用退出时由主线程释放，调用后清空指针，不能与配置读取并发。
void cubee_config_free(struct cubee_config **config)
{
    if (!config || !*config) return;
    yyjson_doc_free((*config)->document);
    free(*config);
    *config = NULL;
}
