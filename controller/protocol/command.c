// 同一 reqId 在重投时可能带有不同外层空白或时间。
// 指纹与原主控一致，只覆盖类型、紧凑 payload 和可选媒体授权。
#include "cubee_command.h"
#include "json_fields.h"

#include <errno.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

// cubee_member_end 在已经由 yyjson 完整校验的文本中找到字段结束位置。
// 仅扫描字符串和嵌套层次，不再次解释 Unicode、数字或协议语义。
// 保留原始转义及键顺序，避免重新序列化造成跨版本误判。
static size_t cubee_member_end(const uint8_t *buf, size_t pos, size_t len, uint8_t delimiter)
{
    // 深度相对于信封当前成员计数，包含数组与对象。
    // 限制来自整条消息的最大尺寸，无需递归栈。
    unsigned depth = 0;
    bool quoted = false;
    while (pos < len) {
        uint8_t ch = buf[pos];
        // 已验证的转义序列至少包含一个被转义的字符。
        // 不允许被转义的引号改变后续的字符串边界。
        if (quoted && ch == '\\') {
            pos += 2;
            continue;
        }
        // 字符串内出现的逗号和冒号都是载荷字符。
        // 只有退出字符串后才恢复结构判断。
        if (ch == '"') quoted = !quoted;
        else if (!quoted) {
            // 顶层右括号同时结束最后一个值。
            if (!depth && (ch == delimiter || ch == '}')) return pos;
            if (ch == '{' || ch == '[') ++depth;
            if (ch == '}' || ch == ']') --depth;
        }
        ++pos;
    }
    // 返回长度代表找不到预期边界，调用方不能把它当成有效索引。
    return len;
}

// cubee_fingerprint 不把原始凭据保存在日志或指纹对象中。
// 原始信封最多 16 KiB，紧凑文本不会比它更长。
static int cubee_fingerprint(struct cubee_command *cmd, yyjson_val *root,
                             const uint8_t *buf, size_t len)
{
    // 每个范围左闭右开。
    // 值起点在外层左括号之后，零可安全地表示缺省。
    size_t begin[2] = {0}, end[2] = {0};
    size_t pos = 0, i, n;
    yyjson_val *key, *value;
    // 对应关系依据 yyjson 按输入顺序交付的键。
    // 即使键本身使用转义，也能匹配同一个字段。
    while (pos < len && buf[pos] != '{') ++pos;
    yyjson_obj_foreach(root, i, n, key, value) {
        // 从上一字段的逗号或首个左括号之后查找。
        // 遇到外层键中的转义引号时继续扫描。
        size_t sep = cubee_member_end(buf, pos+1, len, ':');
        if (sep >= len) return -EPROTO;
        pos = cubee_member_end(buf, sep+1, len, ',');
        if (pos >= len) return -EPROTO;
        // 可选授权始终排在业务正文之后，与外层字段顺序无关。
        bool media = yyjson_equals_str(key, "mediaConnection");
        // 未纳入指纹的外层字段仍需越过完整值。
        // 授权顺序变化不改变这两个区间的用途。
        if (media || yyjson_equals_str(key, "payload")) {
            begin[media] = sep+1;
            end[media] = pos;
        }
    }
    // 允许缺少媒体信息的普通控制命令。
    // 缺少业务正文则不能计算有效身份。
    if (!begin[0]) return -EPROTO;
    // 与历史格式相同，分隔符是真实零字节。
    // 所有字符串内部空白完整保留。
    size_t used = strlen(cmd->kind);
    // 两个正文区间不相交，合计长度不超过原信封。
    // 额外两个字节供分隔符使用。
    uint8_t *compact = malloc(used + len + 2);
    if (!compact) return -ENOMEM;
    memcpy(compact, cmd->kind, used);
    for (unsigned part = 0; part < 2 && begin[part]; ++part) {
        compact[used++] = 0;
        bool quoted = false;
        for (pos = begin[part]; pos < end[part]; ++pos) {
            uint8_t ch = buf[pos];
            // 只有合法 JSON 中位于字符串外的空白会被移除。
            // 数值词法和十六进制转义的大小写均不改变。
            if (!quoted && ch <= ' ') continue;
            compact[used++] = ch;
            // 反斜杠及其后的字符必须原样进入摘要。
            if (quoted && ch == '\\') compact[used++] = buf[++pos];
            else if (ch == '"') quoted = !quoted;
        }
    }
    uint8_t digest[32];
    // 这是已有控制日志的幂等身份算法。
    // 不会把该值用作身份认证或替代平台的授权。
    int rc = mbedtls_sha256(compact, used, digest, 0);
    // 授权即使没有通过后续检查，也不能残留在临时缓冲。
    mbedtls_platform_zeroize(compact, used);
    free(compact);
    if (rc) return -EIO;
    static const char hex[] = "0123456789abcdef";
    // 输出格式与已存在的设备状态保持逐字节一致。
    // 末尾零字节由结果结构的零初始化提供。
    for (size_t j = 0; j < sizeof(digest); ++j) {
        cmd->fingerprint[j*2] = hex[digest[j] >> 4];
        cmd->fingerprint[j*2+1] = hex[digest[j] & 15];
    }
    return 0;
}

// cubee_command_read 不接受混有响应字段的下行，也不接受空业务身份。
// 它可在验证短期令牌之前执行，重复接单的查询无需重新使用令牌。
int cubee_command_read(struct cubee_command *cmd, const struct cubee_message *msg)
{
    if (!cmd || !msg || msg->topic != CUBEE_COMMAND || !msg->packet ||
        !msg->payload || !msg->size || msg->size > 16384) return -EINVAL;
    static const char *const keys[] = {"schemaVersion","reqId","type","ts","payload","mediaConnection"};
    // 解析器先验证完整 JSON，下面的范围扫描只处理已通过检查的文本。
    yyjson_doc *doc = yyjson_read((const char *)msg->payload, msg->size, 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *id = cubee_text(root, "reqId", 256);
    const char *kind = cubee_text(root, "type", 64);
    int rc = -EPROTO;
    // 字段数量固定，拒绝同名键和嵌入的零字符。
    if (cubee_fields(root, keys, sizeof(keys)/sizeof(*keys)) && id && *id && kind && *kind &&
        yyjson_get_uint(yyjson_obj_get(root, "schemaVersion")) == 1 && cubee_seconds(root)) {
        // 时间是淘汰水位的依据。旧格式以十进制字符串传输秒数。
        // 负值、溢出和小数均已经在转换之前排除。
        yyjson_val *ts = yyjson_obj_get(root, "ts");
        struct cubee_command result = {0};
        result.issued = yyjson_is_str(ts) ? strtoull(yyjson_get_str(ts), NULL, 10) : yyjson_get_uint(ts);
        memcpy(result.id, id, strlen(id)+1);
        memcpy(result.kind, kind, strlen(kind)+1);
        rc = cubee_fingerprint(&result, root, msg->payload, msg->size);
        // 先填写局部结果，保证失败时不会向上层交付半条命令。
        if (!rc) *cmd = result;
    }
    yyjson_doc_free(doc);
    return rc;
}
