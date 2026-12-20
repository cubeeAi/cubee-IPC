// 存储作业持久化在独立的 .deletions 文件。设备控制线程只提交请求和处理回执。
// 作业线程不能直接发布 MQTT，所有进度按原有 QoS1 收据推进。
#ifndef CUBEE_MAINTENANCE_H
#define CUBEE_MAINTENANCE_H
#include "cubee_journal.h"
#include "cubee_storage.h"

struct cubee_maintenance;
struct cubee_maintenance_hooks {
    void *ctx;
    // 在录像器锁保护下删除单条，成功返回空字符串，失败返回静态业务码。
    const char *(*remove)(void *ctx, const char *volume, const char *id);
    // 包括暂停录像、释放常驻文件及待机目录，任何失败都必须停止格式化。
    int (*pause)(void *ctx);
    // 恢复原录像开关。格式化失败时无成功报告，参数为 NULL。
    void (*resume)(void *ctx, const struct cubee_storage_report *report);
};

// path 传入完整的 .deletions 路径，options 中的字符串借用至 close。
// configured 可以为空，表示没有自动挂载预设身份。
int cubee_maintenance_open(struct cubee_maintenance **out, const char *path,
                           const struct cubee_storage_options *options,
                           const struct cubee_mount_identity *configured,
                           const struct cubee_maintenance_hooks *hooks);
// 只发出取消请求，不销毁实例。退出时先通知 FAT 扫描，再回收借用实例的录像器及观察者。
void cubee_maintenance_cancel(struct cubee_maintenance *service);
void cubee_maintenance_close(struct cubee_maintenance **service);
// 请求只允许 deleteRecording 和 formatStorage，重复请求回放已有收据。
// 返回 -EBUSY 或 -EEXIST 时由调用方答复 BUSY 或 BAD_PAYLOAD。
int cubee_maintenance_command(struct cubee_maintenance *s, const struct cubee_command *cmd,
                              const struct cubee_message *msg, bool busy);
// next 返回 1 表示取得一条待发送正文，调用者 free；0 表示当前为空。
// 仅有一个待确认的包。断线后清除发送标记，保留卡外数据。
int cubee_maintenance_next(struct cubee_maintenance *s, char **wire, size_t *size, bool *event);
int cubee_maintenance_confirm(struct cubee_maintenance *s, const struct cubee_message *msg);
void cubee_maintenance_disconnect(struct cubee_maintenance *s);
bool cubee_maintenance_formatting(struct cubee_maintenance *s);
// 同一张卡格式化后，保留 CID 和几何信息，用已提交的新卷号更新调用者副本。
void cubee_maintenance_mount(struct cubee_maintenance *s, struct cubee_mount_identity *configured);
// 启动检查会访问介质；应在设备工作线程执行。reason 借用静态错误标识。
int cubee_maintenance_prepare(struct cubee_maintenance *s, bool *mounted, const char **reason);
#endif
