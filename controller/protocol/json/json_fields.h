// 平台和本地配置共用同一套有界 JSON 字段校验。
// 仅供控制层使用，返回的字符串与文档共享生命周期。
#ifndef CUBEE_JSON_FIELDS_H
#define CUBEE_JSON_FIELDS_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

// cubee_fields 拒绝未知键及重复键，保留原协议的严格边界。
// 字段列表均为本地小常量，最多允许 32 个不同名称。
// 先检查实际字段数，再做有界查找，不扫描自由结构的业务正文。
static inline bool cubee_fields(yyjson_val *obj, const char *const *keys, size_t count)
{
    if (!yyjson_is_obj(obj) || count > 32 || yyjson_obj_size(obj) > count) return false;
    // 每个允许名称占一位。
    // 实际字段顺序不会影响匹配。
    uint32_t seen = 0;
    size_t idx, max;
    yyjson_val *key, *value;
    yyjson_obj_foreach(obj, idx, max, key, value) {
        // 同时比较长度和文本，杜绝带隐藏后缀的键伪装成已知字段。
        size_t pos = 0;
        while (pos < count && !yyjson_equals_str(key, keys[pos])) ++pos;
        // 先确认字段存在再计算位掩码。
        // 避免未知键导致无效移位。
        if (pos == count || (seen & (1u << pos))) return false;
        seen |= 1u << pos;
    }
    return true;
}

// cubee_text 只借用 DOM 中的 UTF-8 文本，限制按字节计。
// 空字节即使通过 JSON 的转义形式出现也不能截断身份比较。
static inline const char *cubee_text(yyjson_val *obj, const char *key, size_t max)
{
    // 非字符串字段也会返回空指针。
    // 不能将数值隐式转成设备编号。
    yyjson_val *v = yyjson_obj_get(obj, key);
    const char *s = yyjson_get_str(v);
    // 比较 JSON 长度和 C 字符串长度以发现内嵌 NUL。
    size_t len = yyjson_get_len(v);
    return s && len <= max && strlen(s) == len ? s : NULL;
}

// cubee_seconds 同时接收旧版十进制字符串和整数。
// 不使用浮点转换，避免接受负值、小数或者超出公元 9999 年的秒数。
static inline bool cubee_seconds(yyjson_val *obj)
{
    yyjson_val *ts = yyjson_obj_get(obj, "ts");
    // 无符号读取只接受非负整数。
    // 小数和指数表示的浮点值不会进入该分支。
    if (yyjson_is_uint(ts)) return yyjson_get_uint(ts) <= UINT64_C(253402300799);
    // 历史设备也可能将时间编码为十进制字符串。
    // 只接受十二位以内的数字。
    const char *s = cubee_text(obj, "ts", 12);
    return s && *s && !s[strspn(s, "0123456789")] &&
           strtoull(s, NULL, 10) <= UINT64_C(253402300799);
}

#endif
