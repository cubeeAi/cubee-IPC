// 设备控制线程独占的业务日志，兼容现有 control_state_file 的版本和容量。
// 入队与发送分别提交，MQTT 的传输确认不会代替操作完成。
#ifndef CUBEE_JOURNAL_H
#define CUBEE_JOURNAL_H

#include "cubee_command.h"
#include <stdbool.h>

struct cubee_journal;

// 目录必须已经由启动服务创建。只允许唯一的控制线程持有同一状态文件。
// 加载失败时不允许用空状态覆盖原文件。关闭不会删除磁盘状态。
int cubee_journal_open(struct cubee_journal **out, const char *path);
void cubee_journal_close(struct cubee_journal **journal);

// 每次主控启动时，在接收新命令前关闭上次失去工作者的会话。
// 普通 MQTT 重连不执行恢复，以免结束仍由本进程管理的观看。
int cubee_journal_recover(struct cubee_journal *journal);
bool cubee_camera_allowed(const struct cubee_journal *journal);
// 开关表示持久许可，控制层须另外核对实际硬件工作状态。
int cubee_camera_set(struct cubee_journal *journal, bool allowed);
bool cubee_microphone_allowed(const struct cubee_journal *journal);
int cubee_microphone_set(struct cubee_journal *journal, bool allowed);
// 导出授权会话只能使用一次，退房后仍查询命令历史。
bool cubee_export_used(const struct cubee_journal *journal, const char *session);
bool cubee_session_closed(const struct cubee_journal *journal, const char *session);
int cubee_journal_end(struct cubee_journal *journal, const char *session);

// 重复请求复用上一次结果，返回 1。不同载荷复用同一身份返回 -EEXIST。
// 新请求返回零，只有接单事务提交后才能启动异步工作。
int cubee_journal_replay(struct cubee_journal *journal, const struct cubee_command *cmd);
int cubee_journal_record(struct cubee_journal *journal, const struct cubee_command *cmd,
                         const char *session, bool ok, const char *code);
// 完成通知只接受终态，重复通知沿用已提交结果。
int cubee_journal_finish(struct cubee_journal *journal, const char *id, bool ok, const char *code);

// 当前请求仍有未确认的业务阶段时禁止启动依赖其送达的工作者。
bool cubee_journal_waiting(const struct cubee_journal *journal, const char *id);
// 每次交付一条待发回执，返回 1 时调用者获得独立载荷，发送后须用 free 释放。
// 队列为空返回零。发送失败或断线时调用 disconnect，持久队头仍可重试。
// 收到当前队头的有效 PUBACK 后才能调用 confirm。
int cubee_journal_next(struct cubee_journal *journal, char **wire, size_t *size);
int cubee_journal_confirm(struct cubee_journal *journal, const struct cubee_message *msg);
// 每次 MQTT 连接失效时调用，禁止在同一连接上主动清除在途状态。
void cubee_journal_disconnect(struct cubee_journal *journal);

#endif
