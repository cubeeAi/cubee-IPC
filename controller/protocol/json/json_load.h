// 本地配置、已安装清单和属性快照共用文件读取上限。
// 所有权只在完整解析成功后转移，失败时不会暴露部分结果。
#ifndef CUBEE_JSON_LOAD_H
#define CUBEE_JSON_LOAD_H

#include "json_fields.h"
#include <errno.h>
#include <stdio.h>

// 每个对象独立指定可用字段，未知字段和重复字段都拒绝。
// 调用处必须传入常量键名，计数与数组由同一份列表生成。
#define CUBEE_KEYS(value, ...) cubee_fields(value, (const char *const[]){__VA_ARGS__}, \
    sizeof((const char *const[]){__VA_ARGS__})/sizeof(const char *))

// 文档持有 UTF-8 字符串，源缓冲区仅在读取期间存在。
// 读到上限后多取一个字节，避免合法的前缀掩盖后续数据。
static inline int cubee_json_load(const char *path, size_t limit, yyjson_doc **out)
{
    // 为探测超出上限的内容预留一个字节。
    // 先排除加一会回绕为零的最大长度。
    if (!path || !*path || !out || !limit || limit == SIZE_MAX) return -EINVAL;
    FILE *file = fopen(path, "rb");
    if (!file) return -errno;
    char *buf = malloc(limit + 1);
    size_t n = buf ? fread(buf, 1, limit + 1, file) : 0;
    // 分配失败时没有读文件，仍需关闭流。
    // 读写错误优先于关闭错误，保留原始失败原因。
    int rc = !buf ? -ENOMEM : ferror(file) ? -EIO : n > limit ? -EFBIG : 0;
    if (fclose(file) && !rc) rc = -errno;
    // 严格模式禁止多份文档、注释和不合法的 UTF-8。
    // 输入不以 NUL 结束，解析边界只由实际读到的字节确定。
    yyjson_doc *doc = rc ? NULL : yyjson_read(buf, n, 0);
    free(buf);
    if (rc) return rc;
    if (!doc) return -EINVAL;
    // 只在成功路径改写输出指针，调用者使用 yyjson_doc_free 归还文档。
    *out = doc;
    return 0;
}

// 可选字段的默认值和字段类型错误分开处理。
// 显式给出错误类型不能落入默认环境或错误的存储路径。
static inline const char *cubee_optional(yyjson_val *obj, const char *name, size_t limit)
{
    yyjson_val *v = yyjson_obj_get(obj, name);
    // 空串常量或文档中的只读字符串均不可由调用者单独释放。
    return (!v || yyjson_is_null(v)) ? "" : cubee_text(obj, name, limit);
}
#endif
