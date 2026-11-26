// OSD 只归当前媒体后端所有，由独立控制线程串行调用。
// 本头文件不依赖厂商类型，主机验证与 ARM 构建共享同一接口。
#ifndef CUBEE_DEVICE_OSD_H
#define CUBEE_DEVICE_OSD_H
#include <stddef.h>

// cubee_osd_apply 同步借用受限模式/时间载荷，不保存输入指针。
// state 成功分配后归后端拥有，部分 SDK 失败仍保留清理责任。
// 返回零表示两层 SDK 操作全部成功；非零不能视为已执行。
// CLOCK 保留旧接口；OSD 使用 0/1/2 和可选 19/22 字节时间。
int cubee_osd_apply(void **state, unsigned operation, const unsigned char *input, size_t length);
// cubee_osd_apply_channel 使用调用方固定的编码通道，state 仅绑定一个通道。
int cubee_osd_apply_channel(void **state, unsigned channel, unsigned operation,
                            const unsigned char *input, size_t length);
// cubee_osd_release 由持有该状态的线程逆序清理两个 Region。
// 只销毁本实例实际创建的句柄，NULL 可以安全传入。
// 清理错误打印数值，不记录时间文本或实际视频内容。
void cubee_osd_release(void *state);
#endif
