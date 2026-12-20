// 录像目录内部契约。所有路径相对于经过身份校验的目录描述符。
// 不允许把业务 ID 或来自 JSON 的路径直接传入系统调用。
#ifndef CUBEE_RECORDING_PRIVATE_H
#define CUBEE_RECORDING_PRIVATE_H
#include "cubee_recording.h"
#include "json_fields.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <unistd.h>
#include <time.h>
#include <strings.h>

// 磁盘协议与旧录像索引保持一致。一个物理文件最多容纳 512 个 GOP。
// 每个 GOP 最多 2 秒，文件到期后在下一关键帧滚动。
enum {
    MAX_GOP = 1048576, MAX_INDEX = 524288, MAX_FILE = 536870912,
    MAX_PARTS = 512, MAX_SAMPLES = 120, MAX_SCAN = 131072, MAX_HISTORY = 16384
};
// 业务时钟限定在 2020 年至 2100 年的 UTC 范围。
// 时间相乘从第一步就使用 64 位，避免 ARM 上先溢出再扩宽。
#define UTC_MIN INT64_C(1577836800000000)
#define UTC_MAX INT64_C(4102444800000000)
#define US INT64_C(1000000)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
// 仅用于已经检查空指针和终止符的字符串。
// 外部 JSON 需先经过长度和内嵌空字节校验。
#define EQ(a,b) (!strcmp((a),(b)))
// 每处调用列出全部允许的键。
// 必选性由各字段读取器单独检查，保留历史版本的可选字段。
#define FIELDS(v,...) cubee_fields(v,(const char*[]){__VA_ARGS__},sizeof((const char*[]){__VA_ARGS__})/sizeof(char*))
// 目标必须为定长数组，不能传入已退化为指针的形参。
#define TEXT(v,k,a) cubee_read_text(v,k,a,sizeof(a),false)
#define OPT(v,k,a) cubee_read_text(v,k,a,sizeof(a),true)
#define GET yyjson_obj_get
// 使用复制形式构造消息，防止临时索引释放后读取悬空字符串。
#define STR yyjson_mut_obj_add_strcpy
#define NUM yyjson_mut_obj_add_uint
#define BOOL yyjson_mut_obj_add_bool
#define ARRAY yyjson_mut_obj_add_arr
#define OBJECT yyjson_mut_obj_add_obj
#define PUSH yyjson_mut_arr_add_obj

// 检测标记在分析线程使用绝对 PTS，在索引内部使用相对微秒。
// 横跨物理段的目标延续原 ID，便于生成逻辑事件时合并。
struct cubee_mark {
    // target 是目标类别。
    // behavior 与 rule 只对几何行为同时出现。
    char id[65], target[8], behavior[20], rule[65];
    uint64_t first, last;
};

// 每个片段都应能从首个视频样本独立恢复。
// video_only 允许启用音频的文件在音频丢失时继续写视频。
struct cubee_part {
    // offset 包含初始化块和之前所有完整分片。
    // start 与 end 以微秒表示，不使用字节偏移推算时钟。
    uint64_t offset, start, end;
    unsigned length, samples;
    // 摘要覆盖整个 moof 和 mdat，包括头部与样本长度。
    char sha[65];
    bool video_only;
};

// 大数组对象仅在堆上创建。reports 持有原始冻结消息数组副本。
// 播放切换文件时销毁旧索引，不按录像时长累积完整索引。
struct cubee_index {
    // id 表示单个文件，logical 可跨文件共享。
    // 历史版本可能没有 volume 和 codec，保持原始省略语义。
    char id[42], logical[37], volume[9], codec[5], mode[11], reason[65], sha[65];
    // start、end 使用 UTC 微秒，reported 是首次冻结报告的 UTC 毫秒。
    int64_t start, end, reported;
    // capture 是本段首个关键帧的单调时间。
    // bytes 为已提交前缀，临时文件可能还包含尚未同步的尾部。
    uint64_t capture, bytes;
    unsigned schema, init, count, marks;
    bool audio, complete;
    // 单独持有消息正文，释放索引必须统一走 cubee_index_free。
    char *reports;
    struct cubee_part parts[MAX_PARTS];
    struct cubee_mark mark[MAX_PARTS];
};

// 目录枚举只保存物理段名，时间筛选先于打开文件。
// 调用者初始化为零并最终释放 ids；按文件名升序返回。
struct cubee_list {
    // 名称槽包括末尾 NUL，不含 .idx 等扩展名。
    char (*ids)[42];
    size_t size, capacity, scanned;
    // to 为零时枚举全部，非零时按文件名时间初筛。
    int64_t from, to;
    const char *suffix, *after;
};

// 统一错误返回约定。读写按指定长度完成，短读视为损坏。
// 杂项小文件通过临时文件、同步和原子重命名发布。
int cubee_record_write(int fd, const void *, size_t);
int cubee_record_read(int fd, void *, size_t, off_t);
// 读取成功交还堆内存，最后一字节额外置零以供文本解析。
int cubee_read_file(struct cubee_directory *, const char *, size_t, char **, size_t *);
int cubee_save(struct cubee_directory *, const char *, const void *, size_t, bool);
int cubee_unlink(struct cubee_directory *, const char *);
int cubee_list_files(struct cubee_directory *, struct cubee_list *);
int cubee_marker(struct cubee_directory *, const char *, char id[37]);
// 此接口返回归调用者关闭的描述符，错误返回负值。
int cubee_media_fd(struct cubee_directory *, const struct cubee_index *);
// 随机字节数对应输出字符串长度的一半，不含终止符。
int cubee_random_hex(char *dest, unsigned bytes);
int cubee_digest(const void *, size_t, char dest[65]);
bool cubee_digest_equal(const void *, size_t, const char *);
bool cubee_physical(const char *);
bool cubee_logical(const char *);
bool cubee_rule_valid(const char *);
int64_t cubee_record_now(void);

// JSON 校验不使用宽松整数转换，避免 ARM 上的 32 位截断。
// 写出 DOM 后由调用者统一销毁；独立字符串由调用者 free。
bool cubee_read_text(yyjson_val *, const char *, char *, size_t, bool);
bool cubee_uint(yyjson_val *, const char *, uint64_t, uint64_t *, bool);
bool cubee_unsigned(yyjson_val *, const char *, unsigned, unsigned *, bool);
bool cubee_bool(yyjson_val *, const char *, bool *, bool);
yyjson_mut_doc *cubee_json_object(yyjson_mut_val **);
int cubee_index_read(struct cubee_directory *, const char *, struct cubee_index **);
int cubee_index_store(struct cubee_directory *, struct cubee_index *);
int cubee_index_decode(const char *, size_t, const char *, struct cubee_index **);
void cubee_index_free(struct cubee_index *);
bool cubee_part_json(yyjson_mut_doc *, yyjson_mut_val *, const struct cubee_part *);
int cubee_report_validate(const struct cubee_index *);
// 冻结消息必须能从媒体区间和检测事实完整重建。
int cubee_freeze_reports(struct cubee_index *);
int cubee_publish_report(struct cubee_directory *, const struct cubee_index *);
bool cubee_contiguous(int64_t end, int64_t start);
#endif
