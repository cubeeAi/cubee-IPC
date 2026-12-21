// 设备属性控制端点仅监听与视频同目录的私有 Unix socket。
// 一个线程串行执行 SDK 调用，回调与实时视频取流不等待该线程。
#ifndef CUBEE_DEVICE_CONTROL_H
#define CUBEE_DEVICE_CONTROL_H
#include <stddef.h>
#include "cubee_media.h"
#include "cubee_zones.h"

// 控制操作只用于本地 IPC，不扩展平台 MQTT 消息。
enum { CUBEE_DEVICE_CLOCK = 1, CUBEE_DEVICE_SNAPSHOT = 2, CUBEE_DEVICE_NIGHT = 3,
       CUBEE_DEVICE_DETECT = 4, CUBEE_DEVICE_DETECT_STOP = 5, CUBEE_DEVICE_OSD = 6 };
// 操作 1～6 保持 32 字节，操作 7 的区域载荷有独立上限。
// 继承的 Unix 数据包套接字在打开硬件前只接收一条 CCP1 区域快照。
int cubee_device_initial_zones(int fd, struct cubee_zones *out);
enum { CUBEE_DEVICE_INPUT_MAX = 32, CUBEE_DEVICE_OUTPUT_MAX = 512 * 1024 };
// cubee_device_service 是不透明所有者，调用者不能复制其线程和描述符。
// 原始 backend 由调用者拥有，借用时间必须覆盖 open 到 close 完成。
// 当前进程的媒体主程序负责先关闭服务，再销毁后端和 MPP。
struct cubee_device_service;
// open 成功后必须 close；close 等待所有 SDK 借用归还。
// cubee_device_service_open 的 path 为已授权绝对视频路径，而非请求输入。
// 函数只派生 .control 后缀，不删除预先存在的同名 socket。
// 返回零才移交 service 所有权；失败时输出对象不能被当作有效服务。
// 本函数不会启动第二个传感器或创建另一个视频进程。
int cubee_device_service_open(const char *path, struct cubee_media_backend *backend,
                              struct cubee_device_service **service);
// cubee_device_service_close 接受 NULL；有效对象只能释放一次。
// 关闭发布停止标记并 join，不能在硬件仍借用响应缓冲时先 free。
// 调用者不应在 SDK 回调或服务线程自身调用这个阻塞清理入口。
void cubee_device_service_close(struct cubee_device_service *service);

// 以下实现仅由 Hi3516 后端链接，state 归后端拥有。
// cubee_device_apply 的 input 仅同步借用，不能将其指针保存在后台。
// output 为调用者提供的固定容量，written 返回实际有效字节数。
// 非零返回表示失败，socket 层会丢弃可能已经产生的局部输出。
// state 仅由单个属性服务线程访问，视频取流线程不修改它。
// CLOCK 保留旧编号与时间文本接口，空输入清除两层，非空只显示时间。
// OSD 载荷首字节 0/1/2 对应 off/time/timeLogo；off 仅一字节。
// 两种显示时间模式随后带完整 19/22 字节时间；不存在任意 logo/路径上传。
// SNAPSHOT 不接收设备路径，输出八字节实际 PTS 加标准 JPEG。
// DETECT 不接收路径或图像，成功时返回 12 字节观察头和最多 32 个原图矩形。
// DETECT_STOP 同样要求空输入，成功响应没有数据，当前控制线程释放其分析通道。
// NIGHT 仅保留明确失败的接口位，本期不连接 GPIO 或 ISP 日夜切换。
int cubee_device_apply(void **state, int extended, unsigned operation, const unsigned char *input, size_t length,
                       unsigned char *output, size_t capacity, size_t *written);
// cubee_device_release 由后端退出路径调用，发生在属性线程 join 之后。
// 只释放本实例成功取得的资源，SDK 清理失败保留数值化诊断。
// 此调用不接受或保存平台密钥，也不发起外部连接。
void cubee_device_release(void *state);
#endif
