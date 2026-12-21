// 检测只由媒体进程的串行控制线程调用，状态不能跨进程或并发复制。
#ifndef CUBEE_DETECTION_HI3516_H
#define CUBEE_DETECTION_HI3516_H
#include <stddef.h>

// 所有权按录像分析代际持有，同一个媒体进程内仅此对象使用专用 VPSS 输出。
struct cubee_detector;
struct cubee_zones;
// 首次取帧装载固定布局的本地模型，返回 VPSS PTS 和归一化检测框。
// owner 指向可持久保存实例指针的槽，首读时必须为 NULL。调用者提供输出缓冲。
// policy 为 NULL 时返回旧 v1；非空借用已验证的三字节设置，仅在此次调用有效。
// 结果采用小端时钟，坐标为去掉模型补边后的原图万分比，零目标也包含时钟。
// 调用失败时 written 为零，录像编码线程不经过此接口。
int cubee_detector_read(struct cubee_detector **owner, const struct cubee_zones *zones,
                        const unsigned char *policy, unsigned char *out, size_t capacity,
                        size_t *written);
// 停止前已归还借用帧；空对象允许重复释放，SDK 清理失败返回负错误码。
int cubee_detector_close(struct cubee_detector **owner);
#endif
