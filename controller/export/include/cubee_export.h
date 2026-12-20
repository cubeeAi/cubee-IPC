// 录像导出和观看相互独立。外部只提供平台命令与配置，不能传入任意文件路径。
#ifndef CUBEE_EXPORT_H
#define CUBEE_EXPORT_H
#include "cubee_journal.h"
#include "cubee_storage.h"

// 同一设备最多一个导出槽，直播与回放单独管理。
struct cubee_export;
// 由控制线程提交和轮询。storage 与 ca 指向的配置字符串在槽位释放前保持有效。
// storage 为 NULL 表示设备未启用该能力；busy 表示正在进行介质维护。
int cubee_export_command(struct cubee_export **slot, struct cubee_journal *journal,
                         const struct cubee_message *msg, const char *device, const char *ca,
                         const struct cubee_storage_options *storage, bool busy);
// 只有 ACCEPTED 获得 PUBACK 后才启动后台入房，入房完成后独立返回 DONE。
// 取消仅发出通知，仍需轮询至 slot 变为空才能释放借用配置。
int cubee_export_poll(struct cubee_export **slot, struct cubee_journal *journal);
void cubee_export_cancel(struct cubee_export *slot);
#endif
