// 会话启动后根据真实的本机连接地址选择有线网卡。
// 观察只读取 Linux 信息，不发起额外探测或改动接口配置。
#ifndef CUBEE_NETWORK_H
#define CUBEE_NETWORK_H
#include <stdbool.h>

struct cubee_network;
// source 仅由已建立的 MQTT 会话提供，未识别到有线口时返回 NULL。
struct cubee_network *cubee_network_open(const char *source);
bool cubee_network_changed(struct cubee_network *net);
// 返回的 JSON 由调用者释放，不能识别的信息不写假值。
char *cubee_network_snapshot(struct cubee_network *net);
// 观察状态随连接释放，后续重连根据新的本地地址重新选择接口。
void cubee_network_close(struct cubee_network **net);
#endif
