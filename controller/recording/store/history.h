// 历史快照只加速已经闭合的旧录像。目录列表始终来自当前介质。
// 所有破坏性动作和真实读取仍重开对应索引，再核对业务身份。
#ifndef CUBEE_HISTORY_H
#define CUBEE_HISTORY_H
#include "private.h"

// 公共摘要按文件名排序。物理 ID 自带 UTC，可独立核对起点。
// 可见区间只记录首尾相连部分，内部缺口仍以正式索引为准。
struct cubee_history {
    char id[42], logical[37], volume[9], codec[5];
    // 旧段按实际索引长度计费，以免高分段数下重复预留空白容量。
    uint64_t bytes;
    bool reports, event;
    int64_t start, end, head_end, tail_start;
    struct cubee_file_stamp index, media;
};

// 成功返回已验证的堆数组。不存在、不支持或校验失败时不提供任何提示。
// 单条命中还须核对两个文件戳，旧目录中的同名项不能直接复用。
struct cubee_history *cubee_history_load(struct cubee_directory *, size_t *count);
const struct cubee_history *cubee_history_match(struct cubee_directory *, const char *,
                                                const struct cubee_history *, size_t);
int cubee_history_make(struct cubee_directory *, const struct cubee_index *, struct cubee_history *);

// 快照为可重建优化。失败记录在本机日志，由正式索引保证正确性。
// 强制检查点仅用于恢复结束和正常退出，平时累计 128 次变更后保存。
struct cubee_recorder;
void cubee_history_sync(struct cubee_recorder *, bool force);
#endif
