// 所有写属性命令在 MQTT 线程接单，执行线程只负责一项已经确认的工作。
#include "private.h"
#include "cubee_reports.h"

// 格式化只能在录像器完全归还写入目录后执行。
// 维护服务仅在暂停成功且终态已提交后请求恢复，实际录制状态取自提交的快照。
static int cubee_pause(void *ctx)
{
    struct cubee_settings *s = ctx;
    pthread_mutex_lock(&s->writer);
    // 录像器停止是同步操作，返回后不再借用目录和挂载身份。
    // 即便提交最后一片失败，也不能继续使用原录像句柄。
    int rc = s->recorder ? cubee_recorder_stop(s->recorder) : 0;
    s->recorder = NULL;
    pthread_mutex_unlock(&s->writer);
    return rc;
}

// 恢复失败不能伪造录制成功，保留设置并报告真实错误。
static void cubee_resume(void *ctx, const struct cubee_storage_report *report)
{
    struct cubee_settings *s = ctx;
    // 容量快照只描述格式化当时的介质。
    // 恢复仍走真实开目录流程，防止把期间换入的卡当作同一卷。
    (void)report;
    cubee_recorder_resume(s);
}

// 文件 ID 和卷身份由维护模块检查，删除时再核对当前录制者。
// 不使用上一次打开的目录推断换卡后的删除权限。
static const char *cubee_remove(void *ctx, const char *volume, const char *id)
{
    struct cubee_settings *s = ctx;
    pthread_mutex_lock(&s->writer);
    // 删除与录像启停互斥，不能向删除逻辑传入已停止的写者。
    // 业务错误由录像模块映射，返回的是静态字符串。
    const char *code = cubee_recording_delete(&s->active.options,s->recorder,volume,id);
    pthread_mutex_unlock(&s->writer);
    return code;
}

// 启动时先恢复保存的显示和隐私设置，再拉起真实采集验证。
// 摄像头故障仍允许平台接单，不能向平台报告已经可用。
static int cubee_start(struct cubee_settings *s)
{
    const struct cubee_config *cfg = s->cfg;
    // 只有完整读取旧属性之后才允许覆盖文件。
    // 首次安装也保存规范化后的快照，供后续重启恢复。
    int rc = cubee_properties_load(s->path,cfg,&s->current);
    if (!rc) rc = cubee_zone_install(s->localtime,s->current.zone);
    if (!rc) rc = cubee_properties_save(s->path,&s->current);
    if (rc) return rc;
    // 首帧准备可能在获取验证租约时执行，先准备好时区与叠加设置。
    // 显示线程不需要读取后面才确认的摄像头工作状态。
    s->visible = s->current;
    rc = cubee_capture_new(&s->capture,&cfg->media,cubee_display_prepare,s);
    if (rc) return rc;
    // 先将持久的拾音许可传给共享音频服务。
    // 允许采集本身不创建监听订阅，也不直接启动音频输入。
    // 在第一次 VERIFY 之前安装区域，监督重启和离线启动都从同一份文件恢复。
    rc = cubee_capture_zones(s->capture,&s->current.options.zones);
    if (rc) return rc;
    cubee_cover_policy_begin();
    cubee_cover_policy_end(s->current.options.privacy_epoch);
    s->current.microphone = cubee_microphone_allowed(s->journal);
    rc = cubee_capture_microphone(s->capture,s->current.microphone);
    if (rc) return rc;
    // 日志中的许可决定是否可以申请真实硬件自检。
    // 禁止时跳过整个过程，不能以检测硬件为由绕过关闭状态。
    if (cubee_camera_allowed(s->journal)) {
        int check = cubee_capture_acquire(s->capture,CUBEE_VERIFY);
        if (!check) check = cubee_capture_release(s->capture,CUBEE_VERIFY);
        // 启动与释放都成功才对外报告可用。
        // 验证失败保留用户意愿，方便诊断或后续重新开启。
        s->current.camera = !check;
        if (check) fprintf(stderr,"camera startup verification failed (%d)\n",check);
    }
    s->active = s->current;
    // 介质可用性另由观察者读取，这里只判断本机是否具备合法的存储配置。
    // 卡暂时拔出不应移除历史管理和重试能力。
    s->storage = !cubee_recording_validate(&s->active.options);
    if (s->storage) {
        // 先恢复通知策略，再允许观察线程启动检测。无白名单时仍可发文字。
        rc = cubee_alerts_open(&s->alerts,s->capture,cfg->host_count>0);
        if (rc) return rc;
        cubee_alerts_configure(s->alerts,s->current.notification,s->current.camera,s->current.options.privacy_epoch);
        // 维护服务复制回调表，回调中的协调器指针要存活到关闭维护服务以后。
        // 恢复格式化作业可能早于下面的观察者启动。
        const struct cubee_maintenance_hooks hooks = {s,cubee_remove,cubee_pause,cubee_resume};
        rc = cubee_maintenance_open(&s->jobs,s->deletions,&cfg->recording.storage,
                                     cfg->recording.auto_mount,&hooks);
        if (rc) return rc;
        // 首次挂载、修复和录像启动交给立即运行的观察者。
        // 大卡扫描期间 MQTT 仍可连接，恢复中的格式化作业则先占有介质。
        rc = pthread_create(&s->monitor,NULL,cubee_storage_thread,s);
        if (rc) return -rc;
        // 只在 pthread_create 成功后记录需要等待的线程。
        // 后面任一环节失败均通过统一关闭入口清理。
        s->watching = true;
    } else if (s->current.options.enabled) return -EINVAL;
    // 没有存储配置的设备同样需要更新时间叠加。
    // 时钟启动与卡状态互相独立。
    rc = pthread_create(&s->clock,NULL,cubee_display_thread,s);
    if (rc) return -rc;
    s->ticking = true;
    return 0;
}

// 协调器生命周期跨越多次 MQTT 连接，主控退出时才释放硬件和存储。
// 未配置持久化路径的媒体设备禁止接受会改变硬件的命令。
int cubee_settings_open(struct cubee_settings **out, const struct cubee_config *cfg,
                        struct cubee_journal *journal, const char *localtime)
{
    if (!out || !cfg || !journal || !*cfg->control_state_file || !localtime) return -EINVAL;
    struct cubee_settings *s = calloc(1,sizeof(*s));
    if (!s) return -ENOMEM;
    // 配置、本机时区目标和控制日志均由调用者拥有。
    // 协调器只负责释放自身派生的路径与工作线程。
    s->journal = journal;
    s->cfg = cfg;
    s->localtime = localtime;
    atomic_init(&s->stopping,false);
    atomic_init(&s->complete,false);
    atomic_init(&s->changing,false);
    // 写者切换、叠加刷新、卡状态快照分别同步。
    // 慢速存储或设备操作不能要求 MQTT 线程也获取写者锁。
    pthread_mutex_t *locks[] = {&s->writer,&s->display,&s->status};
    for (int i = 0; i < 3; ++i) {
        int err = pthread_mutex_init(locks[i],NULL);
        if (!err) continue;
        // 部分初始化失败时只逆序销毁已经成功初始化的锁。
        // 此时还没有向外移交句柄。
        while (i) pthread_mutex_destroy(locks[--i]);
        free(s);
        return -err;
    }
    // 三把锁都已可用，任何后续初始化错误都能走完整关闭路径。
    // 启动尚未完成前调用方不能并发访问此实例。
    *out = s;
    int rc = -ENOMEM;
    // 与旧版本使用相同的旁路文件名。
    // 属性快照和维护日志分别原子提交，不混入实时观看回执。
    if (asprintf(&s->path,"%s.properties",cfg->control_state_file)>=0 &&
        asprintf(&s->deletions,"%s.deletions",cfg->control_state_file)>=0)
        rc = cubee_start(s);
    if (rc) cubee_settings_close(out);
    return rc;
}

// 先停止观察者及异步作业，再回收录像器和采集服务。
// 主线程已退出所有直播和回放工作，不能在这里争用未释放的观看租约。
int cubee_settings_close(struct cubee_settings **out)
{
    if (!out || !*out) return 0;
    struct cubee_settings *s = *out;
    atomic_store(&s->stopping,true);
    // FAT 检查可能由录像器和观察者中的任一路发起，先请求取消再等待线程。
    cubee_maintenance_cancel(s->jobs);
    // 时钟和存储观察者先退出，之后不再获取新的显示快照或发起插卡恢复。
    // 已经接单的设备工作仍须等待返回。
    if (s->ticking) pthread_join(s->clock,NULL);
    if (s->watching) pthread_join(s->monitor,NULL);
    if (s->running) pthread_join(s->action,NULL);
    // 录像器在介质中断时会再次借用维护实例，必须在销毁任务表之前停止。
    int rc = cubee_pause(s);
    cubee_maintenance_close(&s->jobs);
    // 录像、维护和观看都归还租约后才释放采集服务。
    // 即使录像收尾失败，也必须继续尝试停止采集。
    // 观察者和录像器不再入队，等待正在进行的截图归还采集引用。
    cubee_alerts_close(s->alerts);
    int stopped = cubee_capture_free(&s->capture);
    pthread_mutex_destroy(&s->status);
    pthread_mutex_destroy(&s->writer);
    pthread_mutex_destroy(&s->display);
    // 观察者已经结束，无需再复制或锁住最后一次卡状态。
    // 路径一直保留到最后一个持久化使用者退出。
    free(s->card);
    free(s->path);
    free(s->deletions);
    free(s);
    *out = NULL;
    // 两种停止操作均已执行，优先保留最早发生的错误。
    return rc ? rc : stopped;
}

// 重投在解析候选值前完成判定，禁止再次执行摄像头或媒体操作。
// 同时只能有一个属性操作处于接单或执行阶段。
int cubee_settings_command(struct cubee_settings *s, const struct cubee_message *msg)
{
    if (!s) return -EINVAL;
    if (s->failure) return s->failure;
    struct cubee_command cmd;
    // 使用统一的信封校验与请求指纹，拒绝把其他操作投递给属性线程。
    // 命令字段在当前调用内已复制到固定容量结构。
    int rc = cubee_command_read(&cmd,msg);
    if (rc) return rc;
    if (strcmp(cmd.kind,"writeProperty")) return -ENOMSG;
    // 相同请求号和正文只重放原结果，载荷冲突交给上层拒绝。
    // 即使设备正忙，重投也不能改变前一次执行结论。
    rc = cubee_journal_replay(s->journal,&cmd);
    if (rc) return rc==1 ? 0 : rc;
    yyjson_doc *d = yyjson_read((const char *)msg->payload,msg->size,0);
    if (!d) return -ENOMEM;
    // 从最近一次确认的完整设置复制，仅修改请求指定的一项。
    // 候选值不借用解析文档中的字符串，工作线程可以晚于消息释放运行。
    struct cubee_properties candidate = s->current;
    enum cubee_change kind;
    rc = cubee_properties_patch(&candidate,yyjson_obj_get(yyjson_doc_get_root(d),"payload"),&kind);
    yyjson_doc_free(d);
    // 暂不支持的模式与类型错误返回不同的业务码。
    // 格式化作业使用同一录像目录，必须排除并行配置切换。
    const char *error = rc == -ENOTSUP ? "UNSUPPORTED" : rc ? "BAD_PAYLOAD" : NULL;
    if (!error && (*s->id || (s->jobs && cubee_maintenance_formatting(s->jobs)))) error = "BUSY";
    if (error) return cubee_journal_record(s->journal,&cmd,NULL,false,error);
    // 先持久化接单结果，写入失败时不发布任何工作。
    // 接单业务回执尚未确认时，执行槽也已经被占用。
    rc = cubee_journal_record(s->journal,&cmd,NULL,true,"ACCEPTED");
    if (!rc) {
        // 观察者只需知道存在未提交的变更，无需读取主线程持有的请求详情。
        // 执行线程在创建时即可读取完整候选值。
        atomic_store(&s->changing,true);
        s->candidate = candidate;
        s->kind = kind;
        strcpy(s->id,cmd.id);
    }
    return rc;
}

// 确认接单后先持久化权限撤销，意外掉电时不能重新启用已关闭的设备。
// 允许重新开启则采用相反顺序，以实际执行成功作为提交条件。
static int cubee_advance(struct cubee_settings *s, bool live_active)
{
    if (!s || !*s->id) return 0;
    int rc = 0;
    if (!s->running) {
        // 操作以业务接单回执送达为起点。
        // 网络重连后若仍有待发回执，就继续等待队列推进。
        if (cubee_journal_waiting(s->journal,s->id)) return 0;
        // 观看线程已经停止推流并归还媒体租约后才允许更换隐私代际。
        if (s->kind==CUBEE_PRIVACY && live_active) return 0;
        if (s->kind==CUBEE_CAMERA && !s->candidate.camera) {
            // 自检失败时实际相机已关闭，旧日志仍可能允许启动。
            // 不能用本次运行状态跳过持久撤销，重复设置同值由日志内部消除。
            rc = cubee_camera_set(s->journal,false);
            s->current.camera = false;
            // 撤销相机许可立即取消旧图，不能等待直播停止或录像收尾。
            cubee_alerts_configure(s->alerts,s->current.notification,false,s->current.options.privacy_epoch);
            // 直播租约尚未释放时只有关闭意图已经提交。
            // 下一次轮询继续等候，不提前停掉共享录像服务。
            if (rc || live_active) return rc;
        }
        if (s->kind==CUBEE_MIC && !s->candidate.microphone) {
            // 撤销全局拾音许可与关闭某次监听不同。
            // 必须在重建录像音轨之前使新的持久状态生效。
            rc = cubee_microphone_set(s->journal,false);
            s->current.microphone = false;
            if (rc) return rc;
        }
        // 一个请求至多创建一个工作线程。
        // 清除上一轮完成标记后才能启动新线程。
        atomic_store(&s->complete,false);
        rc = pthread_create(&s->action,NULL,cubee_property_thread,s);
        if (!rc) {
            s->running = true;
            return 0;
        }
        // 没有工作者执行关闭时不能继续保留原有音频或录像租约。
        // 向主控报告致命错误，由统一退出路径停止采集。
        if ((s->kind==CUBEE_CAMERA && !s->candidate.camera) ||
            (s->kind==CUBEE_MIC && !s->candidate.microphone)) return -rc;
        // 普通操作无法创建工作者时没有执行任何硬件修改，按媒体错误完成当前命令。
        s->result = -rc;
    } else {
        // 完成标志发布后工作者不再进行设备 I/O。
        // 主线程此时才等待线程退出，避免阻塞控制消息处理。
        if (!atomic_load(&s->complete)) return 0;
        rc = pthread_join(s->action,NULL);
        if (rc) return -rc;
        s->running = false;
    }
    // 回滚本身失败意味着无法再确定磁盘或硬件采用哪份设置。
    // 交由外层安全退出，不能伪造业务成功。
    if (s->result==-EUCLEAN) return -EUCLEAN;
    if (!s->result) {
        // 只有已完成操作才能成为下一次设置的基础。
        // 许可重新开启时在此提交用户意愿，前面的媒体自检不能代替日志。
        s->current = s->candidate;
        if (s->kind==CUBEE_CAMERA && s->current.camera) rc = cubee_camera_set(s->journal,true);
        if (!rc && s->kind==CUBEE_CAMERA && s->current.camera)
            cubee_alerts_configure(s->alerts,s->current.notification,true,s->current.options.privacy_epoch);
        if (s->kind==CUBEE_MIC && s->current.microphone) rc = cubee_microphone_set(s->journal,true);
        if (rc) return rc;
    }
    // 设备内部错误码只用于本地诊断。
    // 对外回执仅携带合同定义的执行结果。
    const char *code = !s->result ? "DONE" :
        (s->result==-ENOTSUP || s->result==-ENOSYS) ? "UNSUPPORTED" : "MEDIA_ERROR";
    rc = cubee_journal_finish(s->journal,s->id,!s->result,code);
    if (!rc) {
        *s->id = 0;
        // 持久终态完成后再允许观察者恢复最新录像策略。
        atomic_store(&s->changing,false);
    }
    return rc;
}

// 日志或线程收尾错误必须保持到关闭，不能因重入 poll 再次启动同一项硬件操作。
// 业务失败已由终态回执表达，不会进入此处的致命错误状态。
int cubee_settings_poll(struct cubee_settings *s, bool live_active)
{
    if (!s) return 0;
    if (!s->failure) s->failure = cubee_advance(s,live_active);
    return s->failure;
}

// 主线程借用的访问器不跨线程持有活动录像器指针。
struct cubee_alerts *cubee_settings_alerts(struct cubee_settings *s) { return s ? s->alerts : NULL; }
struct cubee_capture *cubee_settings_capture(struct cubee_settings *s) { return s ? s->capture : NULL; }
struct cubee_maintenance *cubee_settings_jobs(struct cubee_settings *s) { return s ? s->jobs : NULL; }
// 返回的是只读设备路径，与当前是否插卡分别判断。
// 回放或导出仍需各自验证实际目录与卷身份。
const struct cubee_storage_options *cubee_settings_storage(struct cubee_settings *s)
{
    return s && s->storage ? &s->cfg->recording.storage : NULL;
}

// 关闭相机前等接单确认，不能仅凭收到消息就中止观看。
bool cubee_settings_stopping(struct cubee_settings *s)
{
    return s && *s->id && s->kind==CUBEE_CAMERA && !s->candidate.camera &&
           !cubee_journal_waiting(s->journal,s->id);
}
// 业务忙状态覆盖等待确认、硬件执行和提交最终状态的整个阶段。
// 与平台接单送达保持相同边界。终态提交失败时继续阻断旧会话。
bool cubee_settings_privacy_changing(struct cubee_settings *s)
{
    return s && *s->id && s->kind==CUBEE_PRIVACY && !cubee_journal_waiting(s->journal,s->id);
}
bool cubee_settings_busy(struct cubee_settings *s) { return s && *s->id; }
// 只有已提交的录像与检测策略才能决定下一次直播的默认档位。
// 读主线程持有的快照，避免与工作线程尚未落盘的设置交叉。
// 若观看端或采集链不具备复用条件，直播模块仍会回退。
bool cubee_settings_prefer_primary(const struct cubee_settings *s)
{
    return s && s->current.options.enabled && s->current.options.policy.present &&
           s->current.options.policy.enabled;
}

// 上报本次运行的实际许可状态，不能直接使用配置或旧日志推断。
bool cubee_settings_enabled(struct cubee_settings *s) { return s && s->current.camera; }
// 只编码主线程维护的快照。
// 未安装属性协调器时返回可释放的空对象。
char *cubee_settings_json(struct cubee_settings *s)
{
    return s ? cubee_properties_json(&s->current,true) : strdup("{}");
}
