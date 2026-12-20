// 使用临时日志复现 ACCEPTED、离线重投、DONE 和实际执行结果。
// 仅对不存在的普通路径调用存储预检，不会操作系统块设备。
#define _POSIX_C_SOURCE 200809L
// 测试不依赖当前主机设备型号，也无需管理员权限。
// 单项结果使用有计数的回调，批量预检则故意省略有效介质。
// 断线和重启通过关闭当前实例重新打开磁盘文件模拟。
// 替换内存实例后，任何未提交的临时值都不能继续影响断言。
// 验证阶段的镜像身份来自固定测试数据，不会发起真实挂载。
// 夹具承担回执投递与确认，分别检查两个主题的时序。
#include "../jobs.h"
#include <assert.h>
#include <stdio.h>
#include <unistd.h>

// 回调只记录调用次数，单条删除失败用于验证错误传播。
// 本测试不修改任何录像文件。
// 计数器使用原子访问，避免与设备控制线程读取断言竞争。
static const char *cubee_remove(void *ctx, const char *volume, const char *id)
{
    assert(!strcmp(volume,"ABCDEF01"));
    atomic_uint *count = ctx;
    atomic_fetch_add(count,1);
    return !strcmp(id,"item") ? "IO_ERROR" : "";
}

// 通过实际协议入口生成请求和指纹。独立测试不能指定任意指纹。
static int cubee_send(struct cubee_maintenance *s, const char *id, const char *payload, bool format, bool busy)
{
    // 测试消息使用固定 Topic 枚举和非零 MQTT 包号。
    // 身份与业务载荷都通过正式命令解码。
    char json[512];
    int n = snprintf(json,sizeof(json),"{\"schemaVersion\":1,\"ts\":1,\"reqId\":\"%s\","
                     "\"type\":\"%s\",\"payload\":%s}",id,format ? "formatStorage" : "deleteRecording",payload);
    assert(n > 0 && (size_t)n < sizeof(json));
    struct cubee_message msg = {CUBEE_COMMAND,(uint8_t *)json,(size_t)n,1};
    // 指纹由同一协议实现生成。
    // 更换 body 后以相同身份重投应当命中冲突分支。
    struct cubee_command cmd;
    assert(!cubee_command_read(&cmd,&msg));
    return cubee_maintenance_command(s,&cmd,&msg,busy);
}

// 工作线程和控制线程异步。使用短超时等待前者完成日志事务。
static void cubee_expect(struct cubee_maintenance *s, const char *text, bool progress, bool ack)
{
    char *wire = NULL;
    size_t size;
    bool event;
    // 确认返回 0 时不消费队列，等待工作线程推进。
    // 若出现负错误立即失败，不将之合并到超时。
    for (int i = 0; !wire && i < 1000; ++i) {
        int rc = cubee_maintenance_next(s,&wire,&size,&event);
        assert(rc >= 0);
        if (!rc) nanosleep(&(struct timespec){.tv_nsec=2000000},NULL);
    }
    assert(wire && event == progress && size == strlen(wire) && strstr(wire,text));
    free(wire);
    // 断线用例刻意不确认第一份消息。
    // 确认用例按实际主题构造协议层通知。
    if (ack) {
        struct cubee_message msg = {.topic=event ? CUBEE_EVENT : CUBEE_ACK};
        assert(!cubee_maintenance_confirm(s,&msg));
    }
}

// 没有取得 ACCEPTED 对应的 PUBACK 前不得操作录像目录。
// 结果在重新加载以后仅重发，不得重新调用删除。
static void cubee_deletion(const char *path)
{
    // 清单长度为一时采用最终执行结果而非逐条事件。
    // 多项路径只允许在卷预检成功后执行。
    const char *one = "{\"storageId\":\"sd0\",\"volumeId\":\"ABCDEF01\",\"recordingIds\":[\"item\"]}";
    const char *two = "{\"storageId\":\"sd0\",\"volumeId\":\"ABCDEF01\",\"recordingIds\":[\"a\",\"b\"]}";
    // 测试刻意不提供设备节点。
    // 多项预检会拒绝，而单条路径交给测试删除器返回真实模拟错误。
    atomic_uint count = 0;
    struct cubee_maintenance_hooks hooks = {.ctx=&count,.remove=cubee_remove};
    struct cubee_maintenance *s = NULL;
    assert(!cubee_maintenance_open(&s,path,NULL,NULL,&hooks));
    assert(!cubee_send(s,"req",one,false,false));
    cubee_expect(s,"ACCEPTED",false,false);
    // 断线必须保留已提交的待发回执。
    // 工作者不能因为仅调用过 next 就进入读写阶段。
    cubee_maintenance_disconnect(s);
    assert(atomic_load(&count) == 0);
    // 相同请求号携带其他清单不能修改原作业。
    // 原回执仍按顺序继续发送。
    assert(cubee_send(s,"req",two,false,false) == -EEXIST);
    cubee_expect(s,"ACCEPTED",false,true);
    // 原始最终回执在平台确认前模拟进程退出。
    // 下次启动只允许重发，不能再执行相同的删除。
    cubee_expect(s,"IO_ERROR",false,false);
    cubee_maintenance_close(&s);
    assert(atomic_load(&count) == 1);
    assert(!cubee_maintenance_open(&s,path,NULL,NULL,&hooks));
    cubee_expect(s,"IO_ERROR",false,true);
    assert(!cubee_send(s,"req",one,false,false));
    cubee_expect(s,"IO_ERROR",false,true);
    // 操作涉及多条记录时预检使用真实配置。
    // 没有可核实的卡会使整批失败，不能逐个执行删除。
    assert(!cubee_send(s,"multi",two,false,false));
    cubee_expect(s,"ACCEPTED",false,true);
    cubee_expect(s,"STORAGE_UNAVAILABLE",false,true);
    assert(atomic_load(&count) == 1);
    cubee_maintenance_close(&s);
}

// 前台忙时不接受格式化。受理后直到终态拒绝新删除任务。
// 即使执行条件不具备，也要按原协议明确上报实际失败的原因。
// 此测试没有注册任何暂停或恢复回调。
// 系统不能在这种条件下调用真实格式化工具。
static void cubee_format_test(const char *path)
{
    struct cubee_maintenance_hooks hooks = {0};
    struct cubee_maintenance *s = NULL;
    assert(!cubee_maintenance_open(&s,path,NULL,NULL,&hooks));
    const char *payload = "{\"storageId\":\"sd0\"}";
    // 协调器仍占用介质时返回 BUSY，不能登记为永久拒绝。
    // 解除忙状态后原请求身份应可再次提交。
    assert(cubee_send(s,"fmt",payload,true,true) == -EBUSY);
    assert(!cubee_send(s,"fmt",payload,true,false));
    // 开始阶段对所有删除请求互斥。
    // 直到终态落盘后才允许重新使用卡。
    assert(cubee_maintenance_formatting(s));
    assert(cubee_send(s,"other",payload,false,false) == -EBUSY);
    cubee_expect(s,"ACCEPTED",false,true);
    cubee_expect(s,"DONE",false,true);
    // 确认结果之前关闭服务，恢复时必须能取得原始失败事件。
    // 旧请求重投只返回已保存的最终 ACK。
    cubee_expect(s,"FORMAT_FAILED",true,false);
    cubee_maintenance_close(&s);
    assert(!cubee_maintenance_open(&s,path,NULL,NULL,&hooks));
    assert(!cubee_maintenance_formatting(s));
    cubee_expect(s,"FORMAT_FAILED",true,true);
    assert(!cubee_send(s,"fmt",payload,true,false));
    cubee_expect(s,"DONE",false,true);
    cubee_maintenance_close(&s);
}

// 构造掉电现场，真实生产日志写入 formatting 和 verifying。
// 验证进程只允许尝试重挂新卷，从未进行未授权格式化。
static void cubee_recover(const char *path)
{
    // 使用内部日志入口构建确定的掉电边界。
    // 线程没有启动，测试过程不会并发消费虚拟回执。
    struct cubee_maintenance s = {0};
    struct cubee_work w = {.s=&s,.id="resume"};
    struct cubee_command cmd = {.id="resume",.issued=2,.kind="formatStorage"};
    memset(cmd.fingerprint,'a',64);
    assert(!pthread_mutex_init(&s.mu,NULL));
    assert(!cubee_journal_open(&s.journal,path));
    yyjson_doc *doc = yyjson_read("{}",2,0);
    // 空任务对应尚未触碰介质的接单状态。
    // 随后使用真实的事务入口逐阶段推进。
    assert(!cubee_job_record(s.journal,&cmd,NULL,true,"ACCEPTED",yyjson_doc_get_root(doc)));
    yyjson_doc_free(doc);
    assert(!cubee_journal_finish(s.journal,"resume",true,"DONE"));
    // 用相同的卡身份和分区，只替换文件系统代际。
    // 控制日志在 verifying 阶段就必须能够恢复新的卷序列。
    struct cubee_mount_identity id = {"0123456789abcdef0123456789abcdef","00112233",2048,65536};
    assert(!cubee_progress_format(&w,"formatting",&id));
    strcpy(id.volume_id,"AABBCCDD");
    assert(!cubee_progress_format(&w,"verifying",&id));
    cubee_journal_close(&s.journal);
    assert(!pthread_mutex_destroy(&s.mu));
    struct cubee_maintenance *worker = NULL;
    struct cubee_maintenance_hooks hooks = {0};
    assert(!cubee_maintenance_open(&worker,path,NULL,NULL,&hooks));
    strcpy(id.volume_id,"00112233");
    // 从文件加载最新状态，不使用第一次运行中的指针。
    // 新卷号必须仅作用于匹配的原卡。
    cubee_maintenance_mount(worker,&id);
    assert(!strcmp(id.volume_id,"AABBCCDD"));
    cubee_expect(worker,"ACCEPTED",false,true);
    cubee_expect(worker,"DONE",false,true);
    // 确认队列先发 ACK 后发事件，报告顺序与真实持久化顺序一致。
    // 恢复时缺少验证能力应报告 VERIFY_FAILED，禁止重试格式化。
    cubee_expect(worker,"formatting",true,true);
    cubee_expect(worker,"verifying",true,true);
    cubee_expect(worker,"VERIFY_FAILED",true,true);
    cubee_maintenance_close(&worker);
}

// 控制日志中相机和麦克风开关独立保存。导出会话在重启后仍不可复用。
static void cubee_permissions(const char *path)
{
    struct cubee_journal *j = NULL;
    assert(!cubee_journal_open(&j,path));
    // 旧日志缺少麦克风开关时保持默认许可。
    // 开关修改后须通过重新加载确认结果。
    assert(cubee_microphone_allowed(j) && cubee_camera_allowed(j));
    assert(!cubee_microphone_set(j,false) && !cubee_camera_set(j,false));
    // 会话使用证据与 MQTT 连接寿命无关。
    // 历史导出会话在断电恢复后仍然不能复用。
    struct cubee_command cmd = {.id="download",.kind="startRecordingExport",.issued=123};
    memset(cmd.fingerprint,'b',64);
    assert(!cubee_journal_record(j,&cmd,"once",true,"ACCEPTED"));
    cubee_journal_close(&j);
    assert(!cubee_journal_open(&j,path));
    assert(!cubee_microphone_allowed(j) && !cubee_camera_allowed(j) && cubee_export_used(j,"once"));
    assert(!cubee_export_used(j,"fresh"));
    cubee_journal_close(&j);
}

// 同一份存储日志经历多次重启，普通控制日志使用独立路径。
int main(void)
{
    char tmp[] = "/tmp/cubee-maintenance-XXXXXX", path[128];
    assert(mkdtemp(tmp));
    assert(snprintf(path,sizeof(path),"%s/test.deletions",tmp)>0);
    // 测试每次使用新建的私有目录。
    // 不同作业共享同一历史文件，验证新事务不会破坏旧记录。
    cubee_deletion(path);
    cubee_format_test(path);
    cubee_recover(path);
    assert(!unlink(path));
    assert(snprintf(path,sizeof(path),"%s/test",tmp)>0);
    cubee_permissions(path);
    // 所有后台线程已回收后才清理已知文件。
    // 不会扫描或删除同级的其他临时目录。
    assert(!unlink(path) && !rmdir(tmp));
    return 0;
}
