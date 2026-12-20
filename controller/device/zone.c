// 按帧显示时间时不修改进程的 TZ 环境，避免影响 RTC、录像和平台时间。
#define _GNU_SOURCE
#include "cubee_zone.h"
#include <errno.h>
#include <string.h>

// 规则使用 POSIX 的星期编号。第五周指该月最后一个对应星期。
struct cubee_rule {
    // weekday 从周日算起，second 是当地午夜以来的秒数。
    // 二者都直接取自构建时的规则。
    int month, week, weekday, second;
};

// 表中记录 TZif 文件偏移和其中的转换区段，规则由构建时校验。
struct cubee_zone {
    const char *name;
    // offset 和 size 标识该名字关联的整份二进制时区数据。
    // start 是该份文件内 64 位转换表的相对位置。
    unsigned offset, size, start, count;
    // 两个值均已转成当地时间减去 UTC 的秒数。
    // 固定偏移地区的历史时间直接查询文件表。
    int standard, summer;
    struct cubee_rule enter, leave;
};
#include "zones.inc"

// 配置只能引用打包的 IANA 标识，绝不把用户输入拼接成系统文件路径。
static const struct cubee_zone *cubee_find_zone(const char *name)
{
    if (!name || strlen(name)>64) return NULL;
    // 构建时按 ASCII 标识递增排序，查找无需分配副本。
    // 搜索范围始终为左闭右开区间。
    size_t lo = 0, hi = sizeof(zones)/sizeof(zones[0]);
    while (lo < hi) {
        size_t mid = lo+(hi-lo)/2;
        int cmp = strcmp(name,zones[mid].name);
        if (!cmp) return &zones[mid];
        if (cmp < 0) hi = mid;
        else lo = mid+1;
    }
    return NULL;
}

// 写入系统文件时保持 TZif 原始字节，以便其他进程使用同一份规则。
const uint8_t *cubee_zone_data(const char *name, size_t *length)
{
    const struct cubee_zone *z = cubee_find_zone(name);
    if (!z) return NULL;
    // 查找失败不会改写长度。
    // 返回静态只读存储，多个别名可以共用同一段字节。
    if (length) *length = z->size;
    return tz_data+z->offset;
}

// POSIX 的切换点按切换前当地时间表示，需扣除原偏移。
// 跨越月末的第五周要退回一周，跨日的切换钟点则照常保留。
static time_t cubee_transition(int year, struct cubee_rule r, int before)
{
    struct tm tm = {.tm_year=year, .tm_mon=r.month-1, .tm_mday=1};
    // 先取得当月一号的星期，再定位目标星期首次出现的日期。
    // 七天取模时避免负余数。
    time_t first = timegm(&tm);
    tm.tm_mday += (r.weekday+7-tm.tm_wday)%7 + (r.week-1)*7;
    // 最后一个星期可能只是第四次出现。
    // 利用日期库的跨月进位识别这一情况。
    time_t t = timegm(&tm);
    if (tm.tm_mon != r.month-1) t -= 7*86400;
    return (t < first ? first : t) + r.second-before;
}

// TZif 时间为大端，ARM 上不能依赖非对齐的整型读取。
static uint64_t cubee_be(const uint8_t *p, unsigned n)
{
    // 调用点分别传入四字节时差和八字节时刻。
    // 读取完成后才赋予带符号的时间语义。
    uint64_t v = 0;
    while (n--) v = (v<<8)|*p++;
    return v;
}

// 旧时间戳优先使用已记录的转换点。未来日期使用最后一组夏令时规则。
static int cubee_offset(const struct cubee_zone *z, time_t at)
{
    // 转换数组与类型索引分开存储。
    // 按 UTC 时刻查找严格晚于目标的第一条记录，恰在切换点使用新偏移。
    const uint8_t *t = tz_data + z->offset + z->start;
    unsigned lo = 0, hi = z->count;
    while (lo < hi) {
        unsigned mid = lo+(hi-lo)/2;
        if ((int64_t)cubee_be(t+8*mid,8) <= at) lo = mid+1;
        else hi = mid;
    }
    // 只有存在循环规则且已经超出最后一条显式转换时才外推夏令时。
    // 规则输入年份沿用标准库的纪年基准。
    if (lo == z->count && z->enter.month) {
        struct tm tm;
        if (!gmtime_r(&at,&tm)) return z->standard;
        time_t enter = cubee_transition(tm.tm_year,z->enter,z->standard);
        time_t leave = cubee_transition(tm.tm_year,z->leave,z->summer);
        // 南半球的有效区间跨越新年，不能把进入和退出之间的整段夏季漏掉。
        // 边界以启用时刻为起点，停用时刻不再生效。
        bool dst = enter < leave ? at >= enter && at < leave : at >= enter || at < leave;
        return dst ? z->summer : z->standard;
    }
    // 最早一次变动之前选择类型零。
    // 每条转换占八字节，后跟等量的单字节类型编号。
    // 每项六字节的本地类型以四字节有符号时差开头。
    unsigned type = lo ? t[8*z->count+lo-1] : 0;
    return (int32_t)cubee_be(t+9*z->count+6*type,4);
}

// 关闭 OSD 只发送一个字节，不把空时间文本当成关闭指令。
// 时间固定为数字和 ASCII AM/PM，不依赖设备是否安装区域语言包。
int cubee_osd(const char *name, const char *mode, bool twelve, time_t utc, uint8_t out[32])
{
    const struct cubee_zone *z = cubee_find_zone(name);
    if (!z || !mode || !out) return -EINVAL;
    if (!strcmp(mode,"off")) {
        out[0] = 0;
        return 1;
    }
    if (strcmp(mode,"time") && strcmp(mode,"timeLogo")) return -EINVAL;
    // 模式字节独立于后面的时间文本。
    // 组合模式与单独时间共用同一种日期格式。
    out[0] = !strcmp(mode,"time") ? 1 : 2;
    // 只在本次格式化计算中应用时差。
    // 显示时间不能回写原始采集时钟。
    time_t local = utc + cubee_offset(z,utc);
    struct tm tm;
    if (!gmtime_r(&local,&tm)) return -EINVAL;
    // 从第二字节起为文本预留结束符。
    // 实际发往媒体端的长度仅包含模式和可见字符。
    size_t n = strftime((char *)out+1,31,twelve ? "%Y-%m-%d %I:%M:%S %p" : "%Y-%m-%d %H:%M:%S",&tm);
    return n ? (int)n+1 : -ERANGE;
}
