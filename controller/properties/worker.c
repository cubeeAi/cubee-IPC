// 工作线程处理慢速设备操作，MQTT 线程只交接不可变的候选状态。
#include "private.h"
#include "cubee_reports.h"
#include "cubee_zone.h"
#include <time.h>

// 画面模式位与时间文本一次提交，避免跨秒后模式和时间不一致。
// 媒体未启动时仅保存状态，启动回调会使用最新版本。
static int cubee_display_send(struct cubee_settings *s, const struct cubee_properties *p)
{
    // 设置更新和定时时钟都可能在无观看、无录制时执行。
    // 不为刷新文字占用摄像头或启动媒体子进程。
    if (!cubee_capture_running(s->capture)) return 0;
    uint8_t body[32];
    // 在同一个时间点计算时区偏移和小时制，避免跨越夏令时边界时拼出错误文本。
    // 编码结果包含控制位，必须按实际字节数发送。
    int n = cubee_osd(p->zone,p->osd,!strcmp(p->format,"12h"),time(NULL),body);
    if (n < 0) return n;
    // 操作码 6 对应叠加层控制，媒体确认前不能把候选值当作已经显示。
    return cubee_capture_control(s->capture,6,body,(size_t)n,NULL,0,NULL);
}

// 媒体首次启动与周期更新使用同一锁。调用时不持有摄像头内部帧队列锁。
int cubee_display_prepare(void *ctx)
{
    struct cubee_settings *s = ctx;
    // 时钟与首帧准备都读取最近一次成功提交的显示快照。
    // 独立于 writer，避免录像启动等待首帧时再次申请写锁。
    pthread_mutex_lock(&s->display);
    int rc = cubee_display_send(s,&s->visible);
    pthread_mutex_unlock(&s->display);
    return rc;
}

// 时间文本每秒最多刷新一次。设备关闭后不为了时钟而重新启动采集。
void *cubee_display_thread(void *ctx)
{
    struct cubee_settings *s = ctx;
    unsigned failures = 0;
    while (!atomic_load(&s->stopping)) {
        struct timespec delay = {.tv_sec=1};
        while (nanosleep(&delay,&delay) && errno==EINTR) {}
        // 关闭请求可能发生在休眠期间。
        // 优先退出以免延长最后一份采集租约的释放时间。
        if (atomic_load(&s->stopping)) break;
        int rc = cubee_display_prepare(s);
        // 长期媒体故障只在首次和每隔六十次失败时记录。
        // 恢复后下一次错误仍应立即可见。
        if (rc && !(failures++ % 60)) fprintf(stderr,"OSD update failed (%d)\n",rc);
        if (!rc) failures = 0;
    }
    return NULL;
}

// 首次启动和插卡后重试都使用维护模块的检查器。
// 直接调用普通自动挂载会绕过 FAT 恢复日志，也可能与观察线程同时挂载。
// 具体检查原因由存储快照上报，录像器这里只需要决定能否继续开目录。
static int cubee_prepare_writer(void *context)
{
    bool mounted;
    const char *reason;
    return cubee_maintenance_prepare(context,&mounted,&reason);
}

// 从持久开关和当前实际权限共同计算可用录音设置。
// 运行副本由协调器持有至录像器释放，不能把工作线程栈地址交给后台录像。
int cubee_recorder_apply(struct cubee_settings *s, const struct cubee_properties *p)
{
    // 重新配置前同步归还旧录像器的文件及采集引用。
    // 只有旧写者完整退出后，新配置才能接管同一个目录。
    if (s->recorder) {
        int rc = cubee_recorder_stop(s->recorder);
        s->recorder = NULL;
        if (rc) return rc;
    }
    // 关闭许可与停录都先收尾旧文件，再禁止创建新的写入任务。
    // 此处不改变用户保存的录像开关。
    if (!p->camera || !p->options.enabled) return 0;
    if (!s->storage) return -ENODEV;
    // 设备持久化的是用户选择，运行时另算实际可用音轨。
    // 重开麦克风时仍能恢复先前的录音意图。
    s->runtime = p->options;
    // 工作线程只借用稳定的队列，不读取协调器正在替换的属性副本。
    s->runtime.notice_context = s->alerts;
    s->runtime.notice_policy = cubee_alerts_policy;
    s->runtime.notify = cubee_alerts_push;
    s->runtime.audio = p->microphone && p->options.audio;
    if (s->runtime.auto_mount) {
        // 格式化后卷序号可能已经变化，读取维护服务的已提交身份。
        s->identity = *s->runtime.auto_mount;
        cubee_maintenance_mount(s->jobs,&s->identity);
        s->runtime.auto_mount = &s->identity;
        // 自动重试也要重新解析当前卷身份，不能只信任首次启动时复制的值。
        // 回调借用维护服务，协调器负责先停写者再销毁服务。
        s->runtime.prepare = cubee_prepare_writer;
        s->runtime.prepare_context = s->jobs;
    }
    return cubee_recorder_start(s->capture,&s->runtime,&s->recorder);
}

// 平台选择新策略或更改实际音轨时，线程启动成功还不能证明媒体已经就绪。
// 全时录像等待第一组片段提交，事件录像等待有效视频及启用的检测结果。
// 只为本次候选等待，恢复旧策略和启动已有配置时沿用后台重试行为。
static int cubee_candidate_start(struct cubee_settings *s, const struct cubee_properties *p)
{
    struct timespec until, now;
    if (clock_gettime(CLOCK_MONOTONIC,&until)) return -errno;
    until.tv_sec += 20;
    int rc = cubee_recorder_apply(s,p);
    // 相机禁用或明确停录时，合法的成功状态就是没有任何写者。
    if (rc || !s->recorder) return rc;
    rc = cubee_recorder_ready(s->recorder);
    // 关闭旧写者与恢复介质也占用事务时间，超时和就绪同时发生时优先报告超时。
    // 使用单调时钟复核截止时间，避免板端校时使截止条件提前满足。
    if (!rc && clock_gettime(CLOCK_MONOTONIC,&now)) rc = -errno;
    if (!rc && (now.tv_sec > until.tv_sec ||
        (now.tv_sec == until.tv_sec && now.tv_nsec >= until.tv_nsec))) rc = -ETIMEDOUT;
    if (!rc) return 0;
    // 未确认的候选不得在恢复旧属性后继续采集或自动重试。
    // 必须同步归还当前目录，才能在同一写锁内重新获取旧租约。
    int closed = cubee_recorder_stop(s->recorder);
    s->recorder = NULL;
    return closed ? -EUCLEAN : rc;
}

// 首次就绪、插卡及格式化完成共用恢复逻辑，所有写者变更均受 writer 保护。
// 公开状态尚未落盘或隐私撤销还在等待观看结束时，不能重开旧策略。
void cubee_recorder_resume(struct cubee_settings *s)
{
    pthread_mutex_lock(&s->writer);
    if (!s->recorder && s->active.camera && s->active.options.enabled &&
        !atomic_load(&s->stopping) && !atomic_load(&s->changing) && !cubee_maintenance_formatting(s->jobs)) {
        int rc = cubee_recorder_apply(s,&s->active);
        // 仍未就绪时保持策略，交给下一次采样复核，避免忙等和重复创建线程。
        if (rc) fprintf(stderr,"recorder resume failed (%d)\n",rc);
    }
    pthread_mutex_unlock(&s->writer);
}

// 设备只有实际拉起、验证和释放采集通道成功后才算可以打开。
// 相机权限撤销时，即便停止失败也不重新授权。
static int cubee_camera_apply(struct cubee_settings *s, const struct cubee_properties *p)
{
    // 重复命令不触发第二次自检，不打断已经占用通道的录像。
    // 持久许可与实际状态不一致时仍由主控单独提交权限。
    if (p->camera == s->active.camera) return 0;
    int rc = 0;
    if (p->camera) {
        // 验证租约只负责硬件能力，不能直接当作正式的录像租约。
        // 释放失败也不能报告摄像头已可用。
        rc = cubee_capture_acquire(s->capture,CUBEE_VERIFY);
        if (!rc) rc = cubee_capture_release(s->capture,CUBEE_VERIFY);
    }
    if (rc) return rc;
    rc = cubee_recorder_apply(s,p);
    // 用户开启的是摄像头。硬件验证成功后，缺卡不能阻断直播。
    // 已提交的录像意图留给插卡恢复，关闭时则必须如实报告文件收尾错误。
    if (p->camera && rc) {
        fprintf(stderr,"recording restart deferred (%d)\n",rc);
        return 0;
    }
    return rc;
}

// 修改时间时同时更新 /etc/localtime 和叠加层。
// 后续持久化失败必须恢复旧文件及画面，回滚失败视为状态不可确认。
static int cubee_display_apply(struct cubee_settings *s, const struct cubee_properties *p)
{
    int rc = 0;
    // 锁覆盖硬件确认和持久化两个阶段。
    // 周期刷新不能在事务中途把旧时间覆盖到新画面。
    pthread_mutex_lock(&s->display);
    if (s->kind == CUBEE_ZONE) rc = cubee_zone_install(s->localtime,p->zone);
    if (!rc) rc = cubee_display_send(s,p);
    if (!rc) rc = cubee_properties_save(s->path,p);
    // 仅在文件和设备操作都成功后替换可见快照。
    // 恢复时分别尝试系统时区和画面，不能因前者失败而跳过后者。
    if (!rc) s->visible = *p;
    else {
        if (s->kind == CUBEE_ZONE && cubee_zone_install(s->localtime,s->active.zone)) rc = -EUCLEAN;
        if (cubee_display_send(s,&s->visible)) rc = -EUCLEAN;
    }
    pthread_mutex_unlock(&s->display);
    return rc;
}

// 调用者持有 writer，期间不能由插卡监控重开录像。关闭旧写者会等待分析、
// 抓图和预录队列清理完成，旧时间轴与新选择的区域不共享命中或轨迹。
static int cubee_regions_apply(struct cubee_settings *s, const struct cubee_properties *p)
{
    const struct cubee_properties *old = &s->active;
    bool recording = s->recorder != NULL, privacy = s->kind == CUBEE_PRIVACY;
    // 两份均已按协议校验过，按实际编码比较，忽略内存中的对齐填充。
    // 相同设置用新请求号重发也无需停录、清空预录或重置正在跟踪的目标。
    uint8_t previous[CUBEE_ZONE_LIMIT], next[CUBEE_ZONE_LIMIT];
    size_t n = cubee_zones_encode(&old->options.zones,previous);
    if (!n) return -EINVAL;
    if (n==cubee_zones_encode(&p->options.zones,next) && !memcmp(previous,next,n)) return 0;
    bool leased = false;
    int rc = 0;
    if (recording) {
        rc = cubee_recorder_stop(s->recorder);
        s->recorder = NULL;
    }
    // 有直播时只允许热切换侦测区域，隐私变更必须已经归还全部引用。
    // 相机关闭时绝不借设置命令打开采集，下次启用前仍经过相同验证。
    if (!rc) rc = cubee_capture_zones(s->capture,&p->options.zones);
    if (!rc && p->camera) {
        rc = cubee_capture_acquire(s->capture,CUBEE_VERIFY);
        leased = !rc; // 自检失败时租约内部已经完成清理。
    }
    // VERIFY 只收确认过参数集的 IDR，不允许候选帧进入录像或新直播。
    // 先让旧上传完成，再同时提交磁盘策略和封面代际，重启也能拒绝旧图。
    if (!rc) {
        if (privacy) cubee_cover_policy_begin(); // 侦测区变化不影响旧图的可见范围。
        rc = cubee_properties_save(s->path,p);
        // 改名后同步目录也可能失败，必须恢复旧文件才能继续对外供帧。
        if (rc && cubee_properties_save(s->path,old)) rc = -EUCLEAN;
        // 与封面同时切换遮挡代际，旧任务即使已获上传授权也不可再发送。
        if (privacy && !rc) cubee_alerts_configure(s->alerts,p->notification,p->camera,p->options.privacy_epoch);
        if (privacy) cubee_cover_policy_end(rc ? old->options.privacy_epoch : p->options.privacy_epoch);
    }
    if (rc) {
        // 放弃尝试时先终止试用中的媒体进程，恢复失败由上层停止服务。
        if (leased && cubee_capture_release(s->capture,CUBEE_VERIFY)) rc = -EUCLEAN;
        // 控制应答可能丢失，即使没有收到成功结果也必须恢复旧配置。
        if (cubee_capture_zones(s->capture,&old->options.zones)) rc = -EUCLEAN;
        if (rc!=-EUCLEAN && recording && cubee_recorder_apply(s,old)) rc = -EUCLEAN;
        return rc;
    }
    // 仅在磁盘已提交后开放实际写者。复用验证租约消除第二次初始化的空窗。
    // 卡在切换期间离线时，监控线程按新策略恢复，不能因此撤销已生效的隐私保护。
    if (recording) {
        int started = cubee_recorder_apply(s,p);
        if (started) fprintf(stderr,"region recording restart deferred (%d)\n",started);
    }
    // 写者已经申请租约时只减少引用，否则下一位使用者按已提交快照启动。
    if (leased && cubee_capture_release(s->capture,CUBEE_VERIFY)) return -EUCLEAN;
    return 0;
}

// 录像开关和检测设置分别处理，单独改变检测不应触发重新建轨。
// 权限变更的磁盘提交由主线程负责，媒体线程不能操作业务日志。
void *cubee_property_thread(void *ctx)
{
    struct cubee_settings *s = ctx;
    // 工作线程只读取本次交接的值，不再引用原 MQTT 消息。
    // 主线程要等到 join 完成才能复用此槽。
    const struct cubee_properties *p = &s->candidate;
    pthread_mutex_lock(&s->writer);
    int rc = 0;
    // 之前无卡且未取得任何写入租约时，不存在要恢复的旧写者。
    // 避免把普通的介质离线误判成无法回滚而退出整个控制服务。
    bool recording = s->recorder != NULL;
    switch (s->kind) {
    // 关闭意图已经先写入控制日志，即使录像收尾失败也禁止观察者恢复采集。
    case CUBEE_CAMERA:
        rc = cubee_camera_apply(s,p);
        if (!p->camera) s->active.camera = false;
        break;
    case CUBEE_MIC:
        // 同一许可的重复设置不改变音轨，也不应截断当前录像文件。
        if (p->microphone == s->active.microphone) break;
        rc = cubee_capture_microphone(s->capture,p->microphone);
        // 撤销拾音后不得因为录音轨重建失败重新启用它。
        // 未要求录音的录像无需为麦克风变更重新切片。
        if (!p->microphone) s->active.microphone = false;
        if (!rc && p->options.enabled && p->options.audio) rc = cubee_candidate_start(s,p);
        // 首次允许拾音后若后续录音轨建立失败，需要撤销尚未确认的授权。
        // 只恢复此前确实持有的写者，不在无卡时凭空建立旧租约。
        if (rc && p->microphone && !s->active.microphone) {
            if (cubee_capture_microphone(s->capture,false)) rc = -EUCLEAN;
            if (recording && p->options.audio && cubee_recorder_apply(s,&s->active)) rc = -EUCLEAN;
        }
        break;
    // 两个属性共享完整区域快照，不能只给媒体进程传半份策略。
    case CUBEE_PRIVACY:
    case CUBEE_REGIONS:
        rc = cubee_regions_apply(s,p);
        break;
    // 通知策略没有硬件副作用，原子保存后才对新命中可见。
    // 同一属性重写不更换代际，写盘失败时恢复上次确认值。
    case CUBEE_NOTIFICATION:
        rc = cubee_properties_save(s->path,p);
        if (!rc) cubee_alerts_configure(s->alerts,p->notification,p->camera,p->options.privacy_epoch);
        else if (cubee_properties_save(s->path,&s->active)) rc = -EUCLEAN;
        break;
    // 实时检测先等待录像器确认，再提交用户属性。
    // 写盘失败时恢复上一次已确认的检测策略。
    case CUBEE_DETECT:
        if (s->recorder) rc = cubee_recorder_detection(s->recorder,&p->options.policy);
        if (!rc && (rc=cubee_properties_save(s->path,p)) && s->recorder &&
            cubee_recorder_detection(s->recorder,&s->active.options.policy)) rc = -EUCLEAN;
        break;
    // 完整策略先按本机存储约束检查，合法后才停止旧写者。
    // 事务失败时只需处理已有旧租约或已创建的候选租约。
    case CUBEE_RECORD:
        rc = cubee_recording_validate(&p->options);
        if (!rc) {
            rc = cubee_candidate_start(s,p);
            if (!rc) rc = cubee_properties_save(s->path,p);
            if (rc && (recording || s->recorder) && cubee_recorder_apply(s,&s->active)) rc = -EUCLEAN;
        }
        break;
    // 选择时区还要替换系统文件，叠加层控制与普通显示设置共用提交过程。
    // 专用函数内部根据 kind 判断是否需要执行时区回滚。
    case CUBEE_ZONE:
    case CUBEE_DISPLAY:
        rc = cubee_display_apply(s,p);
        break;
    }
    // 完整运行快照只在本轮执行成功时推进。
    // 隐私撤销失败的保守状态已在相应分支单独更新。
    if (!rc) s->active = *p;
    pthread_mutex_unlock(&s->writer);
    // 发布完成标志后控制线程才能读取 result 和接管本次变更结果。
    s->result = rc;
    atomic_store(&s->complete,true);
    return NULL;
}
