// 存储命令从接单直到进度确认都由同一持久化事务保护。
#ifndef CUBEE_JOBS_H
#define CUBEE_JOBS_H
#include "cubee_maintenance.h"
#include "cubee_storage_service.h"
#include "journal_internal.h"
#include <pthread.h>

// 两个工作者共用同一条件变量，按日志中的任务阶段判断是否需要处理。
// 控制线程负责 MQTT 发布与确认，工作线程不会主动访问传输连接。
// 只在启动时创建线程，网络重连不丢失介质操作。
struct cubee_maintenance {
    // mu 保护日志和发送标志，gate 序列化启动检查和格式化。
    // 访问真实介质、等待录像器和暂停线程期间不持有 mu。
    pthread_mutex_t mu, gate;
    // 条件变量只唤醒持久队列的消费者，任务始终以日志为准。
    // 空闲阶段没有持续轮询。
    pthread_cond_t wake;
    pthread_t worker, prepare;
    atomic_bool stop;
    // failure 保留本进程无法继续保证持久语义的错误。
    // 后续接单及执行看到该错误后退出，避免状态不明时继续写 TF。
    int failure;
    struct cubee_journal *journal;
    // 回调上下文由设备层拥有。
    // 关闭存储服务后才能销毁该上下文。
    struct cubee_maintenance_hooks hooks;
    struct cubee_storage_options options;
    // 可选身份在启动时按值复制。
    // 格式化产生的新卷号另行维护。
    bool configured;
    struct cubee_mount_identity identity;
    struct cubee_startup_check startup;
    // ACK 使用原日志在途标志，进度单独按请求身份确认。
    char event[257];
};

// 在读锁下取得的任务快照由工作者持有，不引用更新后的 DOM。
struct cubee_work {
    struct cubee_maintenance *s;
    char id[257];
    bool pending;
    yyjson_doc *doc;
};

bool cubee_storage_text(yyjson_val *v, size_t max);
bool cubee_job_payload(yyjson_val *p, bool deletion);
bool cubee_job_mount(yyjson_val *v, struct cubee_mount_identity *id);
bool cubee_job_done(yyjson_val *job, bool format);
int cubee_progress_id(char out[96], const char *id, const char *stage, unsigned processed);
// 存储回执与业务进度的确认共用同一个发送槽。
int cubee_progress_format(void *ctx, const char *stage, const struct cubee_mount_identity *id);
int cubee_progress_finish(struct cubee_work *work, const char *failure);
int cubee_progress_delete(struct cubee_work *work, unsigned offset, const char **codes, unsigned n);
int cubee_progress_confirm(struct cubee_maintenance *s);
#endif
