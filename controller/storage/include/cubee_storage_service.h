// 仅设备存储作业线程使用，普通录像和查询不需要格式化权限。
#ifndef CUBEE_STORAGE_SERVICE_H
#define CUBEE_STORAGE_SERVICE_H
#include "cubee_storage.h"
#include <stdatomic.h>

// 卡外日志只在未挂载的启动准备阶段使用。同一检查器由调用者串行访问。
// 错误原因借用常量文本，阻塞身份在介质拔出或成功准备后重置。
// path 必须指向当前挂载点之外的绝对路径。
// stop 为可空取消标志，生命周期覆盖整个调用。
struct cubee_startup_check {
    const char *path, *reason;
    struct cubee_mount_identity blocked;
    const atomic_bool *stop;
};
int cubee_storage_startup(struct cubee_startup_check *check, const struct cubee_storage_options *o,
                          const struct cubee_mount_identity *id, bool *mounted);

// 必须先把阶段和身份写入卡外日志，再允许进入下一步。
// 中止后 verifying 只可重验新卷，不能重新执行 mkfs。
// 调用者须独占介质并关闭录制、读者及待机目录。
// 进度回调必须同步完成，若卡外写入失败则向调用者原样返回错误。
struct cubee_format_job {
    void *ctx;
    int (*progress)(void *ctx, const char *stage, const struct cubee_mount_identity *id);
    const atomic_bool *stop;
};
int cubee_storage_format(const struct cubee_storage_options *o, const struct cubee_mount_identity *id,
                         const struct cubee_format_job *job, struct cubee_storage_report *report);
// 新卷的身份来自先前验证并提交的日志。
// 验证失败禁止重新启动格式化。
int cubee_storage_verify(const struct cubee_storage_options *o, const struct cubee_mount_identity *id,
                         struct cubee_storage_report *report);
#endif
