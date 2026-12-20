// 业务 ID 到物理录像的只读快照。查询、导出、封面和删除共享同一成员顺序。
#ifndef CUBEE_RECORDING_PATHS_H
#define CUBEE_RECORDING_PATHS_H
#include "private.h"

// 仅保留各文件首尾的连续覆盖，用于跨文件扩展当前回放区间。
// 不能用外部边界填充文件内部的真实录像空洞。
struct cubee_member {
    char id[42];
    int64_t start, end, head_end, tail_start;
    // 连续录像只能命中一个成员，事件允许按相同逻辑身份收集多段。
    bool event;
};
struct cubee_members { struct cubee_member *p; size_t n, cap; };

// 读者在操作结束后 free(members.p)，不持有共享可变表的引用。
// 只有已经关闭的事件对外可见。
int cubee_members_find(struct cubee_directory *, const char *id, struct cubee_members *);
int cubee_member_append(struct cubee_members *, const struct cubee_index *);
#endif
