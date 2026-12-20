// 事件逻辑窗口可能覆盖多个物理段，报告聚合时按逻辑身份合并。
// 一页最多 512 条检测和区间，对外拆成至多 16 份消息。
#ifndef CUBEE_RECORDING_REPORT_H
#define CUBEE_RECORDING_REPORT_H
#include "private.h"

// 待发消息把本地物理时间戳转换成统一的 UTC 毫秒。
// 使用索引保存的编码与卷号，不能套用当前录制设置。
struct cubee_facts {
    char id[37], volume[9], codec[5];
    int64_t start, end, stamp;
    bool event;
    unsigned ranges, marks;
    // 连续录像只有一个本地页。事件按完整的逻辑序号跨多个待发文件。
    // offset 只决定本轮保存哪些区间，不截断参与合并的相邻区间。
    unsigned offset, range_seen;
    int64_t range_end, previous;
    bool more;
    char after[65];
    struct cubee_recording_range span[MAX_PARTS];
    struct cubee_mark mark[MAX_PARTS];
};

// 调用者保留传入索引。丢失媒体的事件成员仍可贡献历史检测事实。
int cubee_facts_add(struct cubee_facts *, const struct cubee_index *, bool retired, bool precise);
// 事件结束后发布完整事实，total 是跨所有文件的消息总数。
// 独立待发文件最多十六包，发送进度按文件保存。
int cubee_event_publish(struct cubee_directory *, struct cubee_facts *, const char *file_id, unsigned total);
int cubee_outbox_save(struct cubee_directory *, const char *, const char *, const char *packets,
                       unsigned first, unsigned total);
// 调用者提供固定的 24 字节时间和结尾空字符空间。
int cubee_iso(char out[25], int64_t us);
#endif
