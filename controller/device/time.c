// 本地时区变化不能移动录像索引或重试期限。
#define _GNU_SOURCE
#include "cubee_time.h"
#include <errno.h>
#include <string.h>

// 一次只取确定宽度的十进制数字，拒绝符号和空格。
// 首个不合法字符处就返回，短字符串不会继续解引用。
static int cubee_digits(const char *p, unsigned n)
{
    int value = 0;
    while (n--) {
        if (*p < '0' || *p > '9') return -1;
        value = value*10 + *p++ - '0';
    }
    return value;
}

// timegm 会进位无效日期，必须与原始年月日比对。
// 不依赖 TZ 环境变量，也不修改全进程的本地时间状态。
int cubee_timestamp(const char *s, int64_t *us)
{
    // 先验证最短长度和固定分隔符，后续字段才能安全地按字节索引。
    // 除末尾的时区与小数外，日期和时钟分量都不接受变长写法。
    if (!s || !us || strlen(s) < 20 || s[4] != '-' || s[7] != '-' || s[10] != 'T' ||
        s[13] != ':' || s[16] != ':') return -EINVAL;
    int year = cubee_digits(s,4), month = cubee_digits(s+5,2), day = cubee_digits(s+8,2);
    int h = cubee_digits(s+11,2), m = cubee_digits(s+14,2), sec = cubee_digits(s+17,2);
    // 先验证各自合法范围，拒绝不被时间线支持的第六十秒。
    // 每月实际天数和闰年仍需交给日历检查。
    if (year < 0 || month < 1 || month > 12 || day < 1 || day > 31 ||
        h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59) return -EINVAL;
    // 标准库的年份从 1900 年算起，月份从零算起。
    // 转换时不套用磁盘中的本地时区。
    struct tm tm = {.tm_year=year-1900, .tm_mon=month-1, .tm_mday=day,
                    .tm_hour=h, .tm_min=m, .tm_sec=sec};
    // Unix 纪元前一秒同样可能是有效时间。
    // 调用前清除旧错误，避免把上次系统调用的失败当作本次溢出。
    errno = 0;
    time_t t = timegm(&tm);
    if ((t == (time_t)-1 && errno) || tm.tm_mday != day || tm.tm_mon != month-1) return -EINVAL;
    // 先计算整秒，再拼接微秒，负时间戳也向下取整。
    int micro = 0, offset = 0;
    s += 19;
    if (*s == '.' || *s == ',') {
        ++s;
        // 小数点之后至少需要一位数字。
        // 多余精度直接截断，不能将最后一微秒四舍五入到下一秒。
        // 位数不足时在低位补零。
        size_t n = strspn(s,"0123456789");
        if (!n) return -EINVAL;
        for (size_t i = 0; i < 6; ++i) micro = 10*micro + (i < n ? s[i]-'0' : 0);
        s += n;
    }
    // ISO 偏移描述当地比 UTC 快多少，转回 UTC 要减去该偏移。
    if (*s == '+' || *s == '-') {
        // 偏移分量必须完整占用尾部，不能拼接第二个时区或空白字符。
        // 正负号同时作用于时与分。
        if (strlen(s) != 6 || s[3] != ':') return -EINVAL;
        int oh = cubee_digits(s+1,2), om = cubee_digits(s+4,2);
        if (oh < 0 || oh > 23 || om < 0 || om > 59) return -EINVAL;
        offset = (*s == '-' ? -1 : 1)*(oh*3600 + om*60);
    } else if (strcmp(s, "Z")) return -EINVAL;
    // 将时间转换到 64 位后再扣时差和乘微秒数。
    // 所有校验成功才写入输出，失败不会泄露中间值。
    *us = ((int64_t)t-offset)*1000000 + micro;
    return 0;
}

// 用 64 位累计开机毫秒，防止长时间运行的 32 位设备回绕。
int64_t cubee_monotonic_ms(void)
{
    struct timespec t;
    // 这里的数值只能作本机间隔比较，不能用作平台消息的时间戳。
    // 获取失败保留负值信号，避免将错误误判为刚开机。
    if (clock_gettime(CLOCK_MONOTONIC,&t)) return -1;
    return (int64_t)t.tv_sec*1000 + t.tv_nsec/1000000;
}
