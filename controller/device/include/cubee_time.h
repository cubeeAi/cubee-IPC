// 平台时间使用绝对 UTC，超时和重试使用单调时钟。
#ifndef CUBEE_TIME_H
#define CUBEE_TIME_H
#include <stdint.h>
#include <time.h>

// RFC3339Nano 转为 Unix 微秒，丢弃不足一微秒的部分。
// 必须携带时区，录像定位不能借用本机的显示时区。
int cubee_timestamp(const char *text, int64_t *us);
// 仅用于同一次开机内比较，读时钟失败返回负值。
int64_t cubee_monotonic_ms(void);
#endif
