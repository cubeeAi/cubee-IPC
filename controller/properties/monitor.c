// 存储状态每十五秒采样，不在 MQTT 回调访问分区或挂载卡。
// 报告中的容量来自同一次挂载快照，不暴露系统错误或目录名。
#include "private.h"
#include <time.h>

// 只有已就绪介质才上报容量。卡满或设备拔出不能伪装成空白卡。
static char *cubee_card_json(const struct cubee_storage_report *r, int rc, const char *reason)
{
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    if (!d) return NULL;
    // 物模型要求卡列表，即使当前设备只维护 sd0 也要保留数组层。
    // 文档暂借本次探测结果的字符串，序列化完成后立即释放。
    yyjson_mut_val *list = yyjson_mut_arr(d);
    yyjson_mut_doc_set_root(d,list);
    yyjson_mut_val *o = yyjson_mut_arr_add_obj(d,list);
    // 系统调用失败和探测完成但介质不可用都会抑制容量上报。
    // 只有缺少设备且没有修复原因时才归为未插卡。
    bool ready = !rc && r->ready;
    const char *state = ready ? "ready" : rc==-ENOENT && !reason ? "absent" : "error";
    bool valid = yyjson_mut_obj_add_str(d,o,"storageId","sd0") &&
                 yyjson_mut_obj_add_str(d,o,"state",state);
    // 只有探测成功才使用卷号，避免挂载失败后沿用旧卡信息。
    // 修复原因由维护模块提供，不能直接透传系统错误文本。
    if (!rc && *r->volume_id) valid = valid && yyjson_mut_obj_add_str(d,o,"volumeId",r->volume_id);
    if (reason && *reason) valid = valid && yyjson_mut_obj_add_str(d,o,"reason",reason);
    // 容量全部采用二进制 MiB，保留不足一个单位的部分。
    // 可用空间取自文件系统，可能小于总容量减已用量。
    if (ready) valid = valid && yyjson_mut_obj_add_real(d,o,"totalMiB",r->total_bytes/1048576.0) &&
        yyjson_mut_obj_add_real(d,o,"usedMiB",r->used_bytes/1048576.0) &&
        yyjson_mut_obj_add_real(d,o,"freeMiB",r->available_bytes/1048576.0);
    // 任意字段分配失败均放弃本次快照。
    // 返回的字符串与文档独立，由状态持有者释放。
    char *text = valid ? yyjson_mut_write(d,0,NULL) : NULL;
    yyjson_mut_doc_free(d);
    return text;
}

// 自动挂载必须由本机配置授权，换卡后失配的 CID 不得绕过。
// 启动修复返回可报告的稳定原因时保留原因，其他情形重新读取实际状态。
void cubee_settings_sample(struct cubee_settings *s)
{
    const struct cubee_storage_options *o = &s->cfg->recording.storage;
    struct cubee_storage_report report = {0};
    int rc = cubee_storage_probe(o,&report);
    const char *reason = NULL;
    // 只有设备缺失或尚未挂载才进入准备流程。
    // 其他异常留给受控的维护操作，不能在采样线程里自行格式化。
    if (s->cfg->recording.auto_mount && !cubee_maintenance_formatting(s->jobs) &&
        (rc==-ENOENT || (report.reason && !strcmp(report.reason,"device_not_mounted")))) {
        bool mounted = false;
        // 准备过程与格式化共用维护模块的互斥边界。
        // 即使准备本身成功，也要重读真实挂载点和容量。
        rc = cubee_maintenance_prepare(s->jobs,&mounted,&reason);
        if (!rc || !reason || !*reason) rc = cubee_storage_probe(o,&report);
    }
    // 初次无卡时录像器还没有创建，无法依靠它自己的重试线程恢复。
    // 只对本轮实际就绪的存储尝试接管，已运行的录像器继续自行处理介质中断。
    if (!rc && report.ready) cubee_recorder_resume(s);
    char *card = cubee_card_json(&report,rc,reason);
    if (!card) return;
    // 只在新文本完整生成后替换旧值。
    // 读取方在同一把锁内复制，释放旧快照时不会留下借用者。
    pthread_mutex_lock(&s->status);
    free(s->card);
    s->card = card;
    pthread_mutex_unlock(&s->status);
}

// 仅短暂持有快照锁，阻塞读卡期间控制线程仍能处理命令和保活。
char *cubee_settings_storage_json(struct cubee_settings *s)
{
    if (!s) return NULL;
    pthread_mutex_lock(&s->status);
    // 调用方负责释放副本，首次采样未完成或内存不足时没有结果。
    // 解锁后可以独立构造平台报文。
    char *copy = s->card ? strdup(s->card) : NULL;
    pthread_mutex_unlock(&s->status);
    return copy;
}

// 等待按秒拆分，使主控正常退出无需等完整的十五秒采样周期。
void *cubee_storage_thread(void *ctx)
{
    struct cubee_settings *s = ctx;
    // 首次进入即采样。
    // 维护期间保留上一次结果，不将临时卸载误报成拔卡。
    while (!atomic_load(&s->stopping)) {
        if (!cubee_maintenance_formatting(s->jobs)) cubee_settings_sample(s);
        for (int i = 0; i < 15 && !atomic_load(&s->stopping); ++i) {
            struct timespec delay = {.tv_sec=1};
            // 信号打断后只继续等待本秒剩余的时间，避免频繁中断造成过密采样。
            while (nanosleep(&delay,&delay) && errno==EINTR) {}
        }
    }
    return NULL;
}
