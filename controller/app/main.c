// 各运行模式互斥。没有明确要求联网时只做离线配置校验。
#define _GNU_SOURCE
#include "session.h"
#include "ota/ota.h"
#include "cubee_rtc.h"
#include "config_probe.h"
#include <getopt.h>
#include <unistd.h>

// 默认模式不联网也不申请任何媒体通道。
// 只有显式选择 CONNECT 才进入长期运行循环。
enum cubee_mode { CHECK, CONNECT, MQTT, BOOT, MEDIA, LIST, SEEK, RTC };
// 参数字符串指向 argv，解析后不再改写。
// 查询模式使用时间边界或查找时间之一。
struct cubee_cli {
    enum cubee_mode mode;
    const char *path, *seek, *from, *to, *after;
    // limit 表示片段数，hold 使用转换后的毫秒。
    unsigned limit, hold;
};

// 把时长各段转换为纳秒再累计，保留 Go 命令行的小数和组合单位。
// 网络等待的精度为毫秒，最后的不足一毫秒部分向上取整。
static bool cubee_hold(const char *arg,unsigned *out)
{
    // 空时长与显式零值含义不同。
    // 负值会导致截止时间倒退，在数字扫描阶段拒绝。
    if (!arg || !*arg) return false;
    if (*arg=='+') ++arg;
    // 不含单位的零值沿用旧诊断接口的立即结束语义。
    if (!strcmp(arg,"0")) { *out=0; return true; }
    if (!*arg) return false;
    // 十分钟上限换算成纳秒，在解析阶段就约束累加值。
    uint64_t sum = 0, max = 600000000000ULL;
    // 组合时长按段扫描，单个不合法的尾部也必须拒绝。
    while (*arg) {
        const char *start = arg;
        uint64_t whole = 0, frac = 0, div = 1;
        // 每轮结束时整数值至多为上限，下一次乘十不会溢出。
        while (*arg>='0' && *arg<='9') {
            whole = whole*10 + (unsigned)(*arg++-'0');
            if (whole>max) return false;
        }
        // 允许省略小数点前的零，但至少要有一位有效数字。
        bool digits = arg!=start;
        if (*arg=='.') {
            ++arg;
            while (*arg>='0' && *arg<='9') {
                digits = true;
                // 小数部分只保留十二位，余下字符仍须完整扫描。
                // 分母使用十进制幂，避免受当前区域的小数格式影响。
                if (div<1000000000000ULL) {
                    div *= 10;
                    frac = frac*10 + (unsigned)(*arg-'0');
                }
                ++arg;
            }
        }
        // 单独的小数点或没有数值的单位均不能组成时间段。
        if (!digits) return false;
        // 单位从长到短匹配，避免把毫秒当成分钟。
        // 同时接受 ASCII 和两个常见的微秒 Unicode 拼法。
        static const struct {const char *name; uint64_t scale;} units[] = {
            {"ns",1},{"us",1000},{"µs",1000},{"μs",1000},{"ms",1000000},
            {"s",1000000000},{"m",60000000000ULL},{"h",3600000000000ULL}
        };
        uint64_t scale = 0;
        // 每段独立识别单位，不能把上一段的倍率套给无单位尾数。
        for (unsigned i=0; i<sizeof(units)/sizeof(*units); ++i) {
            size_t len = strlen(units[i].name);
            if (strncmp(arg,units[i].name,len)) continue;
            scale = units[i].scale;
            // 匹配后移动到下一段，防止重复消费同一单位。
            arg += len;
            break;
        }
        // 先用剩余额度除以倍率，避免长时间段乘法溢出。
        // 小数部分换算后仍需检查是否跨过总上限。
        if (!scale || whole > (max-sum)/scale) return false;
        sum += whole*scale+(uint64_t)((long double)frac*scale/div);
        if (sum>max) return false;
    }
    // 有效的亚毫秒观察时间至少执行一次毫秒等待。
    *out = (unsigned)((sum+999999)/1000000);
    return true;
}

// 支持旧启动脚本的单、双连字符和 --config=PATH 写法。
// 独立的设置参数不能隐式切换模式，路径和身份不会出现在错误提示中。
static bool cubee_options(int argc,char **argv,struct cubee_cli *c)
{
    // 模式使用枚举编号，带参选项的返回值采用不同的字符范围。
    // 配置路径可在模式选项之前或之后给出。
    static const struct option flags[] = {
        {"config",1,NULL,'c'}, {"probe-hold",1,NULL,'h'}, {"recording-limit",1,NULL,'l'},
        {"recording-from",1,NULL,'f'}, {"recording-to",1,NULL,'t'}, {"recording-after",1,NULL,'a'},
        {"connect",0,NULL,CONNECT}, {"probe-mqtt",0,NULL,MQTT}, {"probe-boot",0,NULL,BOOT},
        {"probe-media",0,NULL,MEDIA}, {"probe-rtc",0,NULL,RTC}, {"recording-list",0,NULL,LIST},
        {"recording-seek",1,NULL,SEEK}, {NULL,0,NULL,0}
    };
    // 默认限制与历史查询使用的最大页长一致。
    // 空游标表示从所选窗口开头查询。
    *c = (struct cubee_cli){.path="configs/device.example.json",.limit=128,.after=""};
    // 禁止系统库直接回显参数值，统一在入口报告用法。
    opterr = 0;
    // 位图按选项索引标记，重复指定同一选项会报用法错误。
    unsigned seen = 0;
    while (optind<argc) {
        int index = -1;
        // 解析器会前进到下一项，需要先保存原始参数的指针。
        const char *raw = argv[optind];
        // 加号阻止参数重排，拒绝未定义的位置参数。
        int v = getopt_long_only(argc,argv,"+",flags,&index);
        // 无效索引必须在位移前拦截。
        if (index<0 || v=='?' || (seen & (1u<<index))) return false;
        seen |= 1u<<index;
        // getopt 允许选项缩写，设备命令必须完整拼写以免意外启动服务。
        if (raw[0]!='-') return false;
        // 单连字符用于兼容板上现有服务脚本的参数。
        raw += raw[1]=='-' ? 2 : 1;
        // 等号后的配置路径或时间文本不计入选项名称长度。
        if (strcspn(raw,"=")!=strlen(flags[index].name)) return false;
        // 只允许一个主动模式，避免诊断意外改变常驻服务。
        if (v>CHECK && v<=RTC) {
            if (c->mode!=CHECK) return false;
            c->mode = (enum cubee_mode)v;
            // 定位依赖有效时间点，不允许退化成无边界列表查询。
            if (v==SEEK && !*(c->seek=optarg)) return false;
        } else if (v=='c') c->path=optarg;
        else if (v=='h') {
            // 观察时长使用独立解析器，不能用裸整数替代时间单位。
            if (!cubee_hold(optarg,&c->hold)) return false;
        } else if (v=='l') {
            char *end;
            // 按十进制读取页长，检查尾部和协议约定的取值范围。
            unsigned long n = strtoul(optarg,&end,10);
            if (!*optarg || *end || n<1 || n>128) return false;
            // 范围已经限制在一页以内，可以安全转换为无符号整数。
            c->limit=(unsigned)n;
        } else if (v=='f') c->from=optarg;
        else if (v=='t') c->to=optarg;
        else if (v=='a') c->after=optarg;
        else return false;
    }
    // 参数全部收齐后再检查模式关联，允许先给时间范围。
    // 观察参数与列表筛选不得无声地改变另一模式。
    return *c->path && (!c->hold || c->mode==MQTT) &&
        (c->mode==LIST || (!c->from && !c->to && !*c->after && c->limit==128));
}

// 只读查询使用独立进程和十秒期限，既不启动采集，也不挂载未知介质。
static int cubee_list(const struct cubee_cli *c,const struct cubee_config *cfg)
{
    // 使用配置中固定的录像目录，不允许用户通过游标传入文件路径。
    const struct cubee_storage_options *o = &cfg->recording.storage;
    int64_t a,b;
    char *json = NULL;
    // 定位只解析一个时间点，列表必须另行校验结束时间。
    int rc = cubee_timestamp(c->seek ? c->seek : c->from,&a);
    if (!rc && !c->seek) rc = cubee_timestamp(c->to,&b);
    // 时间不合法时直接返回，避免扫描存储介质。
    if (rc) return rc;
    // 查询运行于一次性命令进程，超时只终止本次只读诊断。
    // 常驻控制与采集进程不共用这一计时器。
    alarm(10);
    // 两个分支返回相同所有权的序列化文本。
    // 错误路径也允许释放已经分配的部分结果。
    rc = c->seek ? cubee_recording_locate(o,a,&json) :
                   cubee_recording_query(o,a,b,c->limit,c->after,&json);
    // 目录操作完成后取消超时，输出失败作为独立错误处理。
    alarm(0);
    // 标准输出只保留可供脚本读取的 JSON。
    if (!rc && (!json || puts(json)<0)) rc = -EIO;
    free(json);
    return rc;
}

// 诊断输出只包含统计和协议能力，不含任何录制帧、令牌或原始平台消息。
static int cubee_execute(const struct cubee_cli *c,const struct cubee_config *cfg)
{
    int rc = 0;
    // 每个分支只申请相应诊断所需要的资源。
    switch (c->mode) {
    case BOOT: {
        // 证据从当前内核读取，不能将设备标识当作启动编号。
        struct cubee_boot b;
        rc = cubee_boot_read("/proc/sys/kernel/random/boot_id","/sys/class/watchdog",&b);
        // 未获取有效证据时不打印猜测的复位原因。
        if (!rc && printf("{\"bootId\":\"%s\",\"bootReason\":\"%s\"}\n",b.id,b.reason)<0) rc=-EIO;
        break;
    }
    case RTC:
        // 离线创建本地连接描述，无需访问外部信令或签发令牌。
        rc = cubee_probe_rtc();
        if (!rc) puts("Local LiveKit protobuf and WebRTC offers: H264 H265 Opus SCTP");
        break;
    case MQTT: {
        // 探测必须等到平台回应，传输层连接成功不足以打印周期。
        unsigned interval;
        rc = cubee_probe_mqtt(cfg,c->hold,&interval);
        // 周期以秒为单位，与配置响应约定保持一致。
        if (!rc) printf("MQTT getConfig DONE telemetryIntervalSec=%u\n",interval);
        break;
    }
    case MEDIA: {
        // 媒体探测只保留聚合数据，底层负责回收借用的帧。
        struct cubee_media_probe result = {0};
        rc = cubee_probe_media(&cfg->media,&result);
        // 格式与关键帧统计供板端排查，编码正文不会输出。
        if (!rc) printf("frames=%u keyframes=%u encoded_bytes=%u video_codec=%s h264_profile=%s\n",
            result.frames,result.keyframes,result.bytes,result.codec,result.profile);
        break;
    }
    // 只读目录查询不需要打开实时房间。
    case SEEK: case LIST: return cubee_list(c,cfg);
    // 服务模式的信号处理和线程回收由运行库负责。
    case CONNECT: return cubee_control_run(cfg);
    case CHECK: fprintf(stderr,"configuration loaded device_id=%s\n",cfg->device_id); break;
    }
    return rc;
}

// 参数错误退出 2，配置、诊断或业务失败退出 1，成功退出 0。
// 启动证据和离线建轨不需要设备配置或任何真实平台凭证。
int main(int argc,char **argv)
{
    struct cubee_cli c;
    // 参数错误只回显公开选项，不回显用户输入。
    if (!cubee_options(argc,argv,&c)) {
        fputs("usage: cubee-ipc [--config PATH] [--connect | --probe-boot | --probe-rtc | "
              "--probe-media | --probe-mqtt [--probe-hold 30s] | --recording-seek TIME | "
              "--recording-list --recording-from TIME --recording-to TIME "
              "[--recording-limit N] [--recording-after CURSOR]]\n",stderr);
        return 2;
    }
    // 使用空指针作为未加载配置的状态，释放路径保持统一。
    struct cubee_config *cfg = NULL;
    // 离线模式必须允许在还未写入设备身份时运行。
    int rc = c.mode==RTC || c.mode==BOOT ? 0 : cubee_config_load(c.path,&cfg);
    if (!rc) rc = c.mode==CONNECT ? cubee_ota_run(cfg,argv) : cubee_execute(&c,cfg);
    // 所有借用配置的工作线程均应已由执行分支收回。
    cubee_config_free(&cfg);
    if (rc) fprintf(stderr,"cubee-ipc mode=%d failed (%d)\n",c.mode,rc);
    // 重定向到容量受限的文件时，最终刷新也可能失败。
    return rc || fflush(stdout) ? 1 : 0;
}
