// 安装程序生成清单。设备不根据文件名、编译时间或传感器型号推断版本。
#define _POSIX_C_SOURCE 200809L
#include "cubee_inventory.h"
#include "json_load.h"
#include <sys/stat.h>

// 清单只在初始化时解析一次，普通遥测独立于整份清单。
struct cubee_inventory {
    // 整个清单文档由对象独占。
    // 已验证的字符串和数组直接借用文档存储，模块不再分配同名缓存。
    yyjson_doc *doc;
};

// yyjson 已检查 UTF-8 编码，这里按码点统计长度。
// 拦截 C0、DEL 与 C1 控制字符，禁止身份通过嵌入 NUL 截断。
static bool cubee_label(const char *s, size_t max, bool required)
{
    if (!s) return false;
    // 长度检查与是否包含有效内容是两个条件。
    // 可选项允许留空，仍受字符总数约束。
    bool content = false;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        // 输入的 UTF-8 已由文档解析器检查，只有起始字节会消耗一个码点预算。
        // 对多字节空白的判断不会越过已验证的编码序列。
        if ((*p & 0xc0) == 0x80) continue;
        // 单字节控制区和以 C2 开头的控制区都不允许。
        // 即使这些字符位于正常型号之后也要拒绝。
        if (!max-- || *p < 32 || *p == 127 || (*p == 0xc2 && p[1] <= 0x9f)) return false;
        // 与平台文本的空白判定一致，纯空白的型号不算真实硬件证据。
        if (*p == ' ' || (*p == 0xc2 && p[1] == 0xa0) ||
            (*p == 0xe1 && p[1] == 0x9a && p[2] == 0x80) ||
            (*p == 0xe2 && p[1] == 0x80 && (p[2] <= 0x8a || p[2] == 0xa8 ||
             p[2] == 0xa9 || p[2] == 0xaf)) || (*p == 0xe2 && p[1] == 0x81 && p[2] == 0x9f) ||
            (*p == 0xe3 && p[1] == 0x80 && p[2] == 0x80)) continue;
        content = true;
    }
    // 空白不计为内容，但仍计入字段长度上限。
    // 检查中不修剪或改写清单文字。
    return content || !required;
}

// 版本数字可长于机器整数，直接检查字符避免溢出。
// 核心版本和预发布的纯数字标识符不能带前导零，构建标识符允许。
static bool cubee_semver(const char *v, bool firmware)
{
    if (!v || strlen(v) > 100) return false;
    // 每段至少一个十进制字符，分隔符只允许出现在两段之间。
    // 空段、额外点号和正负号不能代表合法数字。
    for (int i = 0; i < 3; ++i) {
        size_t n = strspn(v, "0123456789");
        if (!n || (n > 1 && *v == '0')) return false;
        v += n;
        if (i != 2 && *v++ != '.') return false;
    }
    // 安装固件必须在补丁号后立即结束。
    // 模型等其他模块才允许附加预发布或构建标识。
    if (firmware) return !*v;
    // '-' 在标识符内部有效，第二个 '+' 永远无效。
    // 可选后缀有固定顺序。
    // 预发布段允许省略，不能出现在构建段之后。
    for (int build = 0; build < 2; ++build) {
        if (*v != (build ? '+' : '-')) continue;
        do {
            ++v;
            // 单个标识符只允许数字、英文字母和连字符。
            // 检查前导零前须先确认整段由数字组成。
            size_t n = strspn(v, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-");
            if (!n || (!build && *v == '0' && n > 1 && n == strspn(v, "0123456789")))
                return false;
            v += n;
        // 遇到分隔点还需要再读一个非空的标识符。
        // 末尾孤立的点不会被忽略。
        } while (*v == '.');
    }
    return !*v;
}

// 固件和模型等各自按模块号与类型联合去重。
// MAIN 固件只接受正式的三段数字，不允许将开发构建误报为安装版本。
static bool cubee_module(yyjson_val *list, size_t i)
{
    yyjson_val *m = yyjson_arr_get(list, i);
    // 限制模块对象字段，避免把未经审查的附加内容原样放进版本上报。
    // 清单内的模块名称与构建标记是描述性文本。
    if (!CUBEE_KEYS(m, "moduleCode", "artifactType", "version", "buildId", "sha256")) return false;
    // 字节限额按 UTF-8 最长编码预留，码点数仍由文本检查器单独验证。
    const char *code = cubee_text(m, "moduleCode", 200);
    const char *type = cubee_text(m, "artifactType", 32);
    const char *hash = cubee_optional(m, "sha256", 64);
    if (!cubee_label(code, 50, true) || !type || !hash ||
        !cubee_label(cubee_optional(m, "buildId", 400), 100, false)) return false;
    // 模块类型使用平台规定的闭合集合。
    // 固件的模块号必须为 MAIN，其他类型允许使用自己的逻辑名称。
    bool main = !strcmp(type, "FIRMWARE");
    if (main ? strcmp(code, "MAIN") : (strcmp(type, "MODEL") && strcmp(type, "RESOURCE") &&
        strcmp(type, "CONFIG") && strcmp(type, "FACTORY_IMAGE") && strcmp(type, "CREDENTIAL")))
        return false;
    // 版本文法由安装物类型决定。
    // 构建说明不会放宽固件版本的格式要求。
    if (!cubee_semver(cubee_text(m, "version", 100), main)) return false;
    // 只有清单确实记录了摘要时才验证其格式，不能自动补造空摘要。
    if (*hash && strspn(hash, "0123456789abcdefABCDEF") != 64) return false;
    // 只扫描已经验证完毕的先前条目。
    // 模块数有固定上限，不需要为启动检查保留另一份索引。
    for (size_t j = 0; j < i; ++j) {
        yyjson_val *prior = yyjson_arr_get(list, j);
        if (yyjson_equals_str(yyjson_obj_get(prior, "artifactType"), type) &&
            yyjson_equals_str(yyjson_obj_get(prior, "moduleCode"), code)) return false;
    }
    return true;
}

// 清单来自安装分区，必须是普通文件。示例中的空模块数组不能用于联网。
// 在连接前验证所有模块，拒绝只上报有用部分而隐藏异常。
int cubee_inventory_load(const char *path, struct cubee_inventory **out)
{
    if (!out || !path || !*path) return -EINVAL;
    *out = NULL;
    struct stat st;
    // 先验证路径对应的文件种类。
    // 只有常规文件才交给有界 JSON 读取器，避免处理设备或管道。
    if (stat(path, &st)) return -errno;
    if (!S_ISREG(st.st_mode)) return -EINVAL;
    yyjson_doc *doc = NULL;
    // 文件读取和最终传输分别受大小上限限制。
    // 读取错误保留具体系统或解析错误码。
    int rc = cubee_json_load(path, 16384, &doc);
    if (rc) return rc;
    yyjson_val *root = yyjson_doc_get_root(doc), *hw = yyjson_obj_get(root, "hardware");
    yyjson_val *list = yyjson_obj_get(root, "modules");
    // 空清单不能说明安装了哪些组件。
    // 最多六十四个条目，同时限制启动时的去重工作量。
    size_t count = yyjson_arr_size(list);
    // 型号提供必要的硬件身份。
    // 硬件版本和芯片描述可以未知，不能用当前运行环境猜测缺省值。
    bool valid = CUBEE_KEYS(root, "hardware", "modules") &&
        CUBEE_KEYS(hw, "model", "revision", "chipModel") && count > 0 && count <= 64 &&
        cubee_label(cubee_text(hw, "model", 400), 100, true) &&
        cubee_label(cubee_optional(hw, "revision", 400), 100, false) &&
        cubee_label(cubee_optional(hw, "chipModel", 400), 100, false);
    for (size_t i = 0; valid && i < count; ++i) valid = cubee_module(list, i);
    // 全部条目验证成功才移交文档。
    // 分配失败与格式不合法对应不同的错误。
    if (valid) *out = malloc(sizeof(**out));
    if (!*out) {
        yyjson_doc_free(doc);
        return valid ? -ENOMEM : -EINVAL;
    }
    (*out)->doc = doc;
    return 0;
}

// 对象只属于控制线程，最后一个可靠消息副本不依赖文档。
void cubee_inventory_free(struct cubee_inventory **inventory)
{
    // 启动原因只接受启动模块已经确认的取值。
    // 缺少证据时传入明确的 UNKNOWN，不能推断为看门狗复位。
    if (!inventory || !*inventory) return;
    // 释放文档后所有借用字段同时失效。
    // 清空外部句柄，允许正常关闭和错误回收共用入口。
    yyjson_doc_free((*inventory)->doc);
    free(*inventory);
    *inventory = NULL;
}

// 将安装身份、真实启动证据和本次上报时间组合为平台 v1 信封。
// 使用 JSON 序列化字符串，防止硬件描述的引号改变消息结构。
int cubee_inventory_report(const struct cubee_inventory *inv, const struct cubee_boot *boot,
                           time_t now, char **json)
{
    if (!inv || !boot || !json || !boot->reason || strlen(boot->id) != 36 ||
        (strcmp(boot->reason, "UNKNOWN") && strcmp(boot->reason, "WATCHDOG_RESET"))) return -EINVAL;
    *json = NULL;
    struct tm utc;
    char stamp[32];
    // 外层整数时间和可读上报时刻由同一次采样生成。
    // 时区调整不会改变序列化结果。
    if (!gmtime_r(&now, &utc) || !strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &utc))
        return -ERANGE;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return -ENOMEM;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    // 重新构造一次消息，避免在持久清单上累积多次启动证据。
    // 启动字段仅在本次序列化期间借用。
    yyjson_mut_val *info = yyjson_mut_obj_add_obj(doc, root, "versionInfo");
    yyjson_mut_val *b = yyjson_mut_obj_add_obj(doc, info, "boot");
    // 硬件信息和模块数组必须成对进入上报。
    // 复制到临时可变文档后不改变原始安装身份。
    yyjson_val *data = yyjson_doc_get_root(inv->doc);
    // schemaVersion 在外层和版本对象内各有独立含义。
    // 只有完整序列化成功后才检查一次性传输预算。
    bool ok = yyjson_mut_obj_add_int(doc, root, "ts", now) &&
        yyjson_mut_obj_add_uint(doc, root, "schemaVersion", 1) &&
        yyjson_mut_obj_add_uint(doc, info, "schemaVersion", 1) &&
        yyjson_mut_obj_add_str(doc, b, "bootId", boot->id) &&
        yyjson_mut_obj_add_str(doc, b, "bootReason", boot->reason) &&
        yyjson_mut_obj_add_val(doc, info, "hardware", yyjson_val_mut_copy(doc, yyjson_obj_get(data, "hardware"))) &&
        yyjson_mut_obj_add_val(doc, info, "modules", yyjson_val_mut_copy(doc, yyjson_obj_get(data, "modules"))) &&
        yyjson_mut_obj_add_str(doc, info, "reportedAt", stamp);
    size_t n = 0;
    // 生成的独立字节串在文档释放后仍可重传。
    // 只有全部字段写入成功才允许输出。
    if (ok) *json = yyjson_mut_write(doc, 0, &n);
    yyjson_mut_doc_free(doc);
    if (!*json) return -ENOMEM;
    // 清单加上外层信封后可能超限。
    // 不能截掉清单尾部模块来换取成功。
    if (n <= 16384) return 0;
    free(*json);
    *json = NULL;
    return -EMSGSIZE;
}
