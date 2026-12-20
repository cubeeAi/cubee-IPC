// 控制状态以不可变快照供单一主循环读取。每个事务都在私有副本上构造。
// 写盘和目录同步都成功后才切换快照，不能让未提交状态影响接单。
#ifndef CUBEE_JOURNAL_INTERNAL_H
#define CUBEE_JOURNAL_INTERNAL_H

#include "cubee_journal.h"
#include "json_fields.h"
#include <errno.h>
#include <time.h>

// 与已有主控共用日志容量。
// 队列预算含正在等待 Broker 的条目。
enum {
    CUBEE_STATE_LIMIT = 256 * 1024,
    // 记录数限制同时约束查重和淘汰的扫描时间。
    CUBEE_COMMAND_LIMIT = 128,
    CUBEE_OUTBOX_LIMIT = 64,
    CUBEE_ACK_LIMIT = 1024,
    // 会话保护窗口与命令结果缓存分别淘汰。
    CUBEE_CLOSED_LIMIT = 512
};

// 路径仅来自本地配置。保存失败且不能判定目录同步结果时禁止继续使用。
struct cubee_journal {
    // 文档内的字符串不跨越下一次成功提交。
    // 路径则一直保留到关闭。
    yyjson_doc *doc;
    char *path;
    // 发送标记不落盘。连接中断后重新交付同一阶段。
    bool sending, failed;
};

// 事务只在一次同步操作期间有效，不跨网络等待。
// 所有成员都归 doc 管理，调用者负责统一释放。
struct cubee_edit {
    yyjson_mut_doc *doc;
    // 这些数组引用随所属分配池统一回收，不能分别释放。
    yyjson_mut_val *root, *commands, *outbox, *closed, *legacy;
};

// 创建工作副本，补齐旧版未写出的空数组。成功后必须释放 doc。
// 未创建成功时由构造函数回收已经申请的内存。
int cubee_edit_begin(struct cubee_journal *j, struct cubee_edit *edit);
// 提交前复查编码大小和 ACK 预留。reserve 只在新接单或重放时启用。
int cubee_edit_commit(struct cubee_journal *j, struct cubee_edit *edit, bool reserve);

// 获取快照中某一顶层字段，禁止保存返回指针跨越提交。
static inline yyjson_val *cubee_section(const struct cubee_journal *j, const char *name)
{
    return yyjson_obj_get(yyjson_doc_get_root(j->doc), name);
}

// 存储任务与接单回执必须在同一个编辑副本中提交，禁止先写 ACK 再写作业。
int cubee_job_record(struct cubee_journal *j, const struct cubee_command *cmd, const char *session,
                     bool ok, const char *code, yyjson_val *payload);
int cubee_job_finish(struct cubee_journal *j, const char *id, bool ok, const char *code, bool drop);
int cubee_find(const struct cubee_journal *j, const char *id);
bool cubee_jobs_valid(yyjson_val *root);
#endif
