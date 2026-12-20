// 版本上报使用实际安装清单和当次启动信息。
#ifndef CUBEE_INVENTORY_H
#define CUBEE_INVENTORY_H
#include "cubee_boot.h"
#include <time.h>

// 清单在启动时只读一次，重连不会在同一进程中切换安装身份。
struct cubee_inventory;
// 输出指针接收清单对象的所有权。
// 释放时使用同模块的释放接口。
int cubee_inventory_load(const char *path, struct cubee_inventory **out);
void cubee_inventory_free(struct cubee_inventory **inventory);

// 生成包含绝对 UTC 时间的独立 JSON 消息。
// 成功后调用者负责 free(*json)，可保留原包等待 MQTT 重传。
// 时间和本次启动原因由调用方提供，不写入静态安装清单。
int cubee_inventory_report(const struct cubee_inventory *inventory, const struct cubee_boot *boot,
                           time_t now, char **json);
#endif
