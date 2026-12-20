// 只读 IANA 时区表同时为系统 localtime 和画面时间提供依据。
#ifndef CUBEE_ZONE_H
#define CUBEE_ZONE_H
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

// 查找结果引用固件只读区，禁止释放或原地修改。
const uint8_t *cubee_zone_data(const char *name, size_t *length);
// 第一字节为 CCP1 显示模式，后接不含 NUL 的时间文本。
// 调用者提供至少 32 字节缓冲区，失败返回负错误号。
int cubee_osd(const char *name, const char *mode, bool twelve, time_t utc, uint8_t out[32]);
#endif
