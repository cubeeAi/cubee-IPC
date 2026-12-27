// 主机与 ARM 模拟器共用同一套属性接单、线程交接、日志与恢复路径。
// 测试只替换硬件、录像租约和存储探测，所有持久化文件均在临时目录。
#define _POSIX_C_SOURCE 200809L
#include "../private.h"
#include <assert.h>
#include <unistd.h>

// 采集验证与插卡可用性独立，故障重现时不能依赖模拟器有真实设备。
// 操作计数可由观察者和属性工作线程修改，测试端用原子值观察。
static atomic_bool camera, card;
static atomic_uint started, stopped, checks;
// 最终回执只在测试所在线程处理，故障开关不需要被工作线程读取。
static bool fail_finish, fail_ready;
static unsigned ready_calls;

// 仅在指定案例中拒绝最终提交，其他业务仍需经过正式日志实现。
int __real_cubee_journal_finish(struct cubee_journal *,const char *,bool,const char *);
int __wrap_cubee_journal_finish(struct cubee_journal *j,const char *id,bool ok,const char *code)
{
    // 工作线程已经成功改变实际状态后，模拟最终回执事务写盘失败。
    // 失败必须阻止主循环再次执行该命令。
    return fail_finish ? -EIO : __real_cubee_journal_finish(j,id,ok,code);
}

// 测试不打开套接字或启动媒体进程，分别模拟自检失败和恢复。
int __wrap_cubee_capture_acquire(struct cubee_capture *c, enum cubee_consumer who)
{
    // 属性自检不能取得观看或录像租约。
    // 计数同时用来检查设备禁用后的重启没有再次访问相机。
    assert(c && who == CUBEE_VERIFY);
    atomic_fetch_add(&checks,1);
    return atomic_load(&camera) ? 0 : -ENODEV;
}

// 正式代码只有在成功申请验证租约后才归还它。
int __wrap_cubee_capture_release(struct cubee_capture *c, enum cubee_consumer who)
{
    assert(c && who == CUBEE_VERIFY && atomic_load(&camera));
    return 0;
}

// 使用受控的探测结果，不会读取设备节点或真实目录。
int __wrap_cubee_storage_probe(const struct cubee_storage_options *o, struct cubee_storage_report *r)
{
    assert(o && r);
    // 探测的就绪值与启动写者时的存在性分别检查。
    // 测试可以在任意一次采样之间改变插卡状态。
    *r = (struct cubee_storage_report){.ready=atomic_load(&card),.reason=""};
    return r->ready ? 0 : -ENOENT;
}

// 指针只在真实调度器持有期间有效，重复创建或重复关闭都应被发现。
struct cubee_recorder { unsigned number; };
static struct cubee_recorder writer;

// 首次无卡时没有任何录像线程，后续只能依靠观察者触发重新启动。
int __wrap_cubee_recorder_start(struct cubee_capture *c, const struct cubee_recording_options *o,
                                 struct cubee_recorder **out)
{
    assert(c && o->enabled && !*out);
    // 存储离线时模拟启动阶段失败，保持输出句柄为空。
    // 此时没有后台录像任务替控制服务完成首次重试。
    if (!atomic_load(&card)) return -ENODEV;
    // 每个成功实例都有独立编号。
    // 由被测协调器的 writer 锁保护单一实例的创建与销毁顺序。
    assert(!writer.number);
    writer.number = atomic_fetch_add(&started,1)+1;
    *out = &writer;
    return 0;
}

// 有写者尚不代表首片提交成功。只为候选策略模拟一次介质错误。
// 调用发生在属性工作者内，主线程通过创建及回收线程同步这些计数。
int __wrap_cubee_recorder_ready(struct cubee_recorder *r)
{
    assert(r == &writer && writer.number);
    ++ready_calls;
    return fail_ready ? -EIO : 0;
}

// 控制服务关闭或撤权时要求释放最后一份租约。
int __wrap_cubee_recorder_stop(struct cubee_recorder *r)
{
    // 归还顺序必须和成功的创建次数吻合。
    // 错误处理也不能跳过清理或交出其他实例。
    assert(r == &writer && writer.number == atomic_fetch_add(&stopped,1)+1);
    writer.number = 0;
    return 0;
}

// 每次只确认一条业务结果，显式区分接单回执和最终执行结果。
static void cubee_confirm(struct cubee_settings *s, const char *code)
{
    char *wire = NULL;
    size_t n = 0;
    // 消费正式发件箱产生的完整消息，先核对长度和期望阶段。
    // 队首确认之前不能直接从接单跨到最终结果。
    assert(cubee_journal_next(s->journal,&wire,&n) == 1);
    assert(wire && strlen(wire) == n && strstr(wire,code));
    free(wire);
    // 模拟已由 MQTT 验证的出站 ACK，内部事件不携带下行包号。
    assert(!cubee_journal_confirm(s->journal,&(struct cubee_message){.topic=CUBEE_ACK}));
}

// 从正式命令入口发起变更，验证没有送达接单回执前不会启动执行线程。
static void cubee_send(struct cubee_settings *s, const char *id, const char *key, const char *value)
{
    char buf[1024];
    // 使用有效业务信封和单独的请求号，让去重逻辑也参与测试。
    // value 是调用方提供的完整 JSON 值，保留布尔或对象类型。
    int n = snprintf(buf,sizeof(buf),"{\"schemaVersion\":1,\"ts\":1,\"reqId\":\"%s\","
        "\"type\":\"writeProperty\",\"payload\":{\"identifier\":\"%s\",\"value\":%s}}",id,key,value);
    assert(n > 0 && (size_t)n < sizeof(buf));
    struct cubee_message m = {CUBEE_COMMAND,(uint8_t *)buf,(size_t)n,1};
    // 接单后故意先推进一次主循环。
    // 若错误地把 MQTT 下行确认当成接单送达，此处就会观察到提早启动。
    assert(!cubee_settings_command(s,&m));
    assert(!cubee_settings_poll(s,false) && !s->running);
    cubee_confirm(s,"ACCEPTED");
}

// 真实工作线程异步结束，按设备主循环的契约推进并设置等待上限。
static int cubee_finish(struct cubee_settings *s)
{
    for (unsigned i = 0; i < 2000; ++i) {
        // 致命错误需要立即返回，业务拒绝则通过正式回执检查。
        // 短暂休眠让调度器运行真实工作线程。
        int rc = cubee_settings_poll(s,false);
        if (rc || !cubee_settings_busy(s)) return rc;
        nanosleep(&(struct timespec){.tv_nsec=1000000},NULL);
    }
    return -ETIMEDOUT;
}

// 真实控制日志重开后才能验证持久许可没有被本次自检状态掩盖。
int main(void)
{
    // 以进程私有工作目录隔离测试时区文件，控制日志使用绝对路径。
    // 测试结束时目录必须能被直接移除，以发现遗留临时文件。
    char dir[] = "/tmp/cubee-settings-XXXXXX", path[256];
    assert(mkdtemp(dir) && !chdir(dir));
    assert(snprintf(path,sizeof(path),"%s/state",dir)>0);
    // 采用具备音轨的事件录像，便于检查重复拾音许可是否错误切片。
    // 仅提供本地格式合法的路径，不提供自动挂载授权。
    struct cubee_config cfg = {
        .control_state_file=path, .media={"/unused","/unused","/unused",1024},
        .recording={.enabled=true,.mode="events",.segment_seconds=600,.usage_percent=90,
            .reserve_bytes=4194304,.max_segments=20,.sync_seconds=5,.audio=true,
            .storage={"/tmp/fake-device","/tmp/fake-card","/tmp/fake-card/media"}}};
    struct cubee_settings *s = NULL;
    struct cubee_journal *j = NULL;
    // 空日志沿用默认的用户许可。
    // 硬件模拟初始不可用，故运行结果和许可值有意不一致。
    assert(!cubee_journal_open(&j,path));
    assert(!cubee_settings_open(&s,&cfg,j,"zone"));
    // 上次允许摄像头，但本次自检失败。关闭命令仍然必须覆盖磁盘旧许可。
    assert(cubee_camera_allowed(j) && !cubee_settings_enabled(s));
    cubee_send(s,"disable","cameraEnabled","false");
    assert(cubee_settings_stopping(s));
    // 模拟尚未清理的直播租约，持久撤销不应等待媒体线程返回。
    // 此刻既不能启动新的属性工作者，也不能继续保留旧授权。
    assert(!cubee_settings_poll(s,true) && !cubee_camera_allowed(j) && !s->running);
    assert(!cubee_finish(s));
    cubee_confirm(s,"DONE");
    assert(!cubee_settings_close(&s));
    cubee_journal_close(&j);
    // 重新解码持久文件，排除仅修改内存中的本次启动状态。
    assert(!cubee_journal_open(&j,path) && !cubee_camera_allowed(j));
    // 重新启动即使硬件已经恢复，也不能主动采集。
    atomic_store(&camera,true);
    assert(!cubee_settings_open(&s,&cfg,j,"zone"));
    // 唯一一次验证应当来自第一次启动。
    // 重启时仍需等待用户明确许可。
    assert(atomic_load(&checks)==1);
    // 无卡时只验证相机，录像仍由设备记住，等待介质可用。
    cubee_send(s,"enable","cameraEnabled","true");
    // 相机的真实启动与释放成功后可以开启直播。
    // 无卡状态仍未建立任何录像租约。
    assert(!cubee_finish(s) && cubee_camera_allowed(j));
    cubee_confirm(s,"DONE");
    assert(atomic_load(&started)==0);
    // 直播未停稳不能验证新遮挡。模拟硬件不可用后，旧文件与旧代际仍必须生效。
    const char *rect = "[{\"channel\":0,\"enabled\":true,\"regions\":["
        "{\"x1\":2000,\"y1\":2000,\"x2\":8000,\"y2\":8000}]}]";
    struct cubee_properties saved;
    atomic_store(&camera,false); // 只有此次验证租约失败，原日志许可仍有效。
    cubee_send(s,"cover-fail","privacyZones",rect);
    assert(cubee_settings_privacy_changing(s) && !cubee_settings_poll(s,true) && !s->running);
    assert(!cubee_finish(s));
    cubee_confirm(s,"MEDIA_ERROR");
    // 校验持久文件，避免内存回退掩盖磁盘上的错误值。
    assert(!cubee_properties_load(s->path,&cfg,&saved) && !saved.options.zones.privacy.enabled);
    // 更换请求号重新执行。只允许成功提交一次，后续失败的录像改动不得抹去选区。
    atomic_store(&camera,true);
    cubee_send(s,"cover-ok","privacyZones",rect); // 上次错误不能阻止正常重试。
    assert(!cubee_finish(s));
    cubee_confirm(s,"DONE");
    assert(!cubee_properties_load(s->path,&cfg,&saved) && saved.options.privacy_epoch==1);
    assert(saved.options.zones.privacy.enabled);
    // 相同值换一个请求号仍须响应，但不能重新申请硬件或递增代际。
    // 通过计数独立检查媒体没有中断。
    unsigned before = atomic_load(&checks);
    cubee_send(s,"same-cover","privacyZones",rect); // 走同一条业务命令入口。
    assert(!cubee_settings_privacy_changing(s) && !cubee_finish(s));
    cubee_confirm(s,"DONE");
    assert(atomic_load(&checks)==before && s->current.options.privacy_epoch==1);
    // 无卡时尝试替换策略需要真实就绪，失败后继续保留原有事件录像。
    // 没有需要回滚的旧租约，不能因第二次打开同一张缺失的卡而结束控制服务。
    const char *continuous =
        "{\"enabled\":true,\"mode\":\"continuous\",\"audioEnabled\":false,\"clipDurationSec\":120,"
        "\"preRecordSec\":0,\"postRecordSec\":0,\"retriggerSec\":0,\"stopWhenInactive\":false}";
    cubee_send(s,"change","recordingSettings",continuous);
    assert(!cubee_finish(s));
    // 本次策略修改必须回报失败，不能静默保留旧值后向平台宣称已完成。
    cubee_confirm(s,"MEDIA_ERROR");
    assert(!strcmp(s->current.options.mode,"events") && !atomic_load(&started));
    // 再次重启时控制日志已允许摄像头，但存储仍离线。
    // 没有新的平台指令，插卡本身必须足以恢复刚才保留下来的策略。
    assert(!cubee_settings_close(&s));
    // 重新打开服务后由属性文件恢复事件模式，硬件自检依照已提交的许可再次运行。
    assert(!cubee_settings_open(&s,&cfg,j,"zone") && cubee_settings_enabled(s));
    // 重启时自检和录像器读取同一份已确认快照。
    assert(s->current.options.zones.privacy.enabled && s->current.options.privacy_epoch==1);
    cubee_settings_sample(s);
    assert(!atomic_load(&started));
    // 给观察者连续两次就绪信号，不能产生两份写者。
    // 主动驱动观察函数，避免等待十五秒真实采样间隔。
    // 即使测试和后台首次采样重叠，创建过程也必须相互排斥。
    atomic_store(&card,true);
    cubee_settings_sample(s);
    cubee_settings_sample(s);
    assert(atomic_load(&started)==1 && !atomic_load(&stopped));
    // 相同的拾音许可不切断已有音轨。
    cubee_send(s,"mic","microphoneEnabled","true");
    assert(!cubee_finish(s));
    cubee_confirm(s,"DONE");
    assert(atomic_load(&started)==1 && !atomic_load(&stopped));
    // 通过真实接单和执行链路依次切换通知模式，写盘和遥测都必须读取相同值。
    // 活动录像租约不因切换图文、关闭等操作而重新获取。
    const char *modes[] = {"rich","off","textOnly"};
    for (unsigned i=0; i<3; ++i) {
        char value[32];
        snprintf(value,sizeof(value),"\"%s\"",modes[i]);
        // 每个模式使用独立 reqId，防止重放命中日志而跳过真实写入。
        cubee_send(s,modes[i],"notificationMode",value);
        assert(!cubee_finish(s));
        cubee_confirm(s,"DONE");
        // 用新的属性对象读取磁盘，检查 DONE 发生在持久化之后。
        assert(!cubee_properties_load(s->path,&cfg,&saved) && !strcmp(saved.notification,modes[i]));
        char *json = cubee_settings_json(s);
        assert(json && strstr(json,"\"notificationMode\"") && strstr(json,value));
        free(json);
        assert(atomic_load(&started)==1 && !atomic_load(&stopped));
    }
    // 新写者已持有租约，却无法完成首个分片。必须关闭候选并恢复上次事件录像。
    // 恢复旧许可时无需等待新片，启动失败也不能把候选写入持久文件。
    fail_ready = true;
    cubee_send(s,"first-fragment","recordingSettings",continuous);
    assert(!cubee_finish(s) && ready_calls==1);
    cubee_confirm(s,"MEDIA_ERROR");
    struct cubee_properties disk;
    assert(!cubee_properties_load(s->path,&cfg,&disk) && !strcmp(disk.options.mode,"events"));
    assert(atomic_load(&started)==3 && atomic_load(&stopped)==2);
    // 再次更新时只有首片真正就绪才能切换为全时模式。
    fail_ready = false;
    cubee_send(s,"retry","recordingSettings",continuous);
    assert(!cubee_finish(s) && ready_calls==2);
    cubee_confirm(s,"DONE");
    assert(!cubee_properties_load(s->path,&cfg,&disk) && !strcmp(disk.options.mode,"continuous"));
    // 终态提交失败后重试 poll 不得再次接管硬件。
    cubee_send(s,"stop","cameraEnabled","false");
    // 在已确认接单之后才注入故障。
    // 重复推进应保持相同错误，防止再次启动一份线程。
    fail_finish = true;
    assert(cubee_finish(s)==-EIO && !s->running);
    assert(cubee_settings_poll(s,false)==-EIO && !s->running);
    cubee_settings_sample(s);
    // 终态缺失不能恢复旧的摄像头许可。
    // 故障后的额外采样不允许重新取得录像写锁。
    assert(atomic_load(&started)==4 && atomic_load(&stopped)==4);
    assert(!cubee_settings_close(&s));
    cubee_journal_close(&j);
    // 所有后台资源已经归还才能删除文件，测试只清理自己创建的临时对象。
    assert(!unlink("zone") && !unlink("state") && !unlink("state.properties"));
    assert(!chdir("/") && !rmdir(dir));
    return 0;
}
