// 独立只读诊断工具。命令行不能选择挂载、修复或格式化。
#include "cubee_storage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

// 兼容单、双横线，参数值可以紧随等号或放到下一个参数。
// 必须完整匹配名称，避免未知选项误导向默认设备。
// 路径按参数原文解释，诊断运行不依赖当前目录。
// 短选项和长选项共用同一组目标字段。
static bool cubee_option(int argc, char **argv, int *pos, struct cubee_storage_options *o)
{
    const char *arg = argv[*pos];
    if (*arg++ != '-') return false;
    if (*arg == '-') ++arg;
    size_t n = strcspn(arg,"=");
    // 不接受位置参数。
    // 命令行错误不会触发实际设备访问。
    const char **target;
    if (n == 6 && !memcmp(arg,"device",6)) target = &o->device;
    else if (n == 5 && !memcmp(arg,"mount",5)) target = &o->mount_point;
    else if (n == 4 && !memcmp(arg,"root",4)) target = &o->recording_root;
    else return false;
    // 等号右侧即使为空也保留给最终路径校验。
    // 不能因为空参数而改用默认卡。
    if (arg[n]) *target = arg+n+1;
    else if (++*pos < argc) *target = argv[*pos];
    else return false;
    return true;
}

// 输出字段与设备预检工具一致。容量为零或未知时省略可选字段。
// 使用 JSON 库转义路径，避免外部输入拼成新的诊断字段。
// Signature 是有限的引导扇区类型提示，不代替文件系统完整性检查。
// Filesystem 来自实际挂载表，未挂载时保持为空。
// volume_id 只报告已由引导扇区和挂载目录共同确认的 FAT 卷序列。
static bool cubee_print(const struct cubee_storage_options *o, const struct cubee_storage_report *r)
{
    // 诊断数据量固定，文档只借用本次调用的路径和快照。
    // 字符串序列化完成前不能释放调用者数据。
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *v = yyjson_mut_obj(doc);
    bool ok = v && yyjson_mut_obj_add_str(doc,v,"device",o->device) &&
        yyjson_mut_obj_add_str(doc,v,"mountPoint",o->mount_point) &&
        yyjson_mut_obj_add_str(doc,v,"recordingRoot",o->recording_root) &&
        yyjson_mut_obj_add_bool(doc,v,"ready",r->ready) &&
        yyjson_mut_obj_add_str(doc,v,"reason",r->reason) &&
        (!*r->signature || yyjson_mut_obj_add_str(doc,v,"signature",r->signature)) &&
        (!*r->filesystem || yyjson_mut_obj_add_str(doc,v,"filesystem",r->filesystem)) &&
        (!*r->volume_id || yyjson_mut_obj_add_str(doc,v,"volumeId",r->volume_id)) &&
        (!r->used_bytes || yyjson_mut_obj_add_uint(doc,v,"usedBytes",r->used_bytes)) &&
        (!r->total_bytes || yyjson_mut_obj_add_uint(doc,v,"totalBytes",r->total_bytes)) &&
        (!r->available_bytes || yyjson_mut_obj_add_uint(doc,v,"availableBytes",r->available_bytes));
    // 全部字段写入成功后才生成最终 JSON。
    // 管道刷新失败也属于工具执行错误。
    char *text = ok ? yyjson_mut_val_write(v,0,NULL) : NULL;
    ok = text && puts(text) >= 0 && !fflush(stdout);
    free(text);
    yyjson_mut_doc_free(doc);
    return ok;
}

// 参数错误退出码 2，读取失败或未就绪退出码 1。
// 即便设备不可用也保留可检查的结构化快照。
// 三个路径必须是规范绝对路径，录像目录必须严格位于挂载点之下。
// 根分区不能作为介质丢失时的替代目标。
int main(int argc, char **argv)
{
    // 默认分区来自设备示例，操作者可同时替换分区、挂载点和录像根目录。
    // 不会从父目录推断插卡状态。
    struct cubee_storage_options o = {"/dev/mmcblk0p1","/mnt/mmcblk0p1","/mnt/mmcblk0p1/cubee/recordings"};
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i],"--help") || !strcmp(argv[i],"-h"))
            return puts("cubee-storage-probe [--device PATH] [--mount PATH] [--root PATH]") < 0;
        if (!cubee_option(argc,argv,&i,&o)) return 2;
    }
    // 只做纯参数检查，适合在任何设备访问之前调用。
    // 路径不做自动清洗，以免拼写错误静默改变写入目标。
    if (cubee_storage_validate(&o,NULL)) {
        fputs("storage probe requires clean absolute device/mount/root paths and no positional arguments\n",stderr);
        return 2;
    }
    struct cubee_storage_report report;
    // 所有打开的描述符在返回前关闭，程序从不请求写权限。
    // 本工具不会为了通过检查而删除最旧文件。
    int rc = cubee_storage_probe(&o,&report);
    return cubee_print(&o,&report) && !rc && report.ready ? 0 : 1;
}
