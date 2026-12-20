// 存储作业服务，控制线程仅处理接单和发布确认，介质访问交给后台工作者。
// 删除预检可以和已完成接单的批量任务并行，格式化必须独占介质。
#define _GNU_SOURCE
// 录像删除使用独立卡外日志，平台断开和卡被移除后仍可归档真实执行结果。
// 单段 ACK 是实际结算依据，多段 DONE 只发布持久接单事实。
// 批量进度可以离线生成，网络工作者只负责按原身份重放。
// 物理写锁和录制生命周期由录像器独占，此处只持有业务清单和确认。
// 对卷的接单快照不能替代实际删除前逐项重新核对。
// 执行结果清单对应原始请求顺序，不能根据文件名或时间重新推断。
#include "jobs.h"
#include <stdio.h>
#include <strings.h>

// 持锁检查格式化是否处于操作阶段，终态报告待发不再阻止正常录像。
// formatActive 返回已提交且未结束的格式化操作。调用者持任务锁。
// 队列里的拒绝回执没有任务对象，不参与互斥。
// 任务结束后的进度重投也不需要占用磁盘。
static bool cubee_format_active(struct cubee_maintenance *s)
{
    size_t i, n;
    yyjson_val *cmd;
    yyjson_arr_foreach(cubee_section(s->journal,"commands"),i,n,cmd) {
        yyjson_val *job = yyjson_obj_get(cmd,"format");
        if (job && !cubee_job_done(job,true)) return true;
    }
    return false;
}

// 录像启动、回放和配置写入应在准入前查询。
// 格式化与普通命令处理共享日志状态。
// 调用者不需要了解工单的内部 JSON 结构。
bool cubee_maintenance_formatting(struct cubee_maintenance *s)
{
    if (!s) return false;
    pthread_mutex_lock(&s->mu);
    bool active = cubee_format_active(s);
    pthread_mutex_unlock(&s->mu);
    return active;
}

// 仅更新同一张卡且分区几何不变时的卷号。更换 TF 卡不能继承旧卡的格式化授权。
void cubee_maintenance_mount(struct cubee_maintenance *s, struct cubee_mount_identity *configured)
{
    if (!s || !configured) return;
    pthread_mutex_lock(&s->mu);
    // CID 标识卡，卷序列标识格式化代际，分区起点和长度约束介质上的确切范围。
    // 四项必须同时匹配，避免同一插槽换卡或旧配置指向新文件系统。
    // 不匹配的卡保持调用者提供的原始预设，交由设备核验明确拒绝。
    struct cubee_mount_identity fresh;
    if (cubee_job_mount(cubee_section(s->journal,"formattedMount"),&fresh) &&
        !strcasecmp(configured->card_cid,fresh.card_cid) &&
        configured->start_sector == fresh.start_sector && configured->sectors == fresh.sectors)
        memcpy(configured->volume_id,fresh.volume_id,9);
    pthread_mutex_unlock(&s->mu);
}

// 启动扫描和格式化共用互斥门，日志锁只保护短时间读取身份的过程。
int cubee_maintenance_prepare(struct cubee_maintenance *s, bool *mounted, const char **reason)
{
    if (!s || !mounted || !reason) return -EINVAL;
    *reason = NULL;
    *mounted = false;
    // 未登记身份时仍允许普通只读诊断。
    // 缺少挂载授权时不得自动从设备节点推导新卡身份。
    if (!s->configured) return -ENODEV;
    // 普通挂载成功或确认缺卡后清除旧原因，后续观测按实际介质刷新。
    // 对已挂载可写卷直接复用原有约束，运行时不打开块设备写描述符。
    // 扫描时间预算覆盖两次全扫，控制与观看无需等待这段 I/O。
    pthread_mutex_lock(&s->gate);
    struct cubee_mount_identity id = s->identity;
    cubee_maintenance_mount(s,&id);
    // 持有启动门后重新判断，防止排队期间另一个线程已开始格式化。
    // 失败原因只用于描述本轮检查，调用者不负责释放。
    int rc = cubee_maintenance_formatting(s) ? -EBUSY : cubee_storage_startup(&s->startup,&s->options,&id,mounted);
    if (rc && rc != -EBUSY) *reason = s->startup.reason;
    pthread_mutex_unlock(&s->gate);
    return rc;
}

// 同一请求重投优先重放最新业务结果，即使此时设备忙。
// 受理记录中只保留指定任务的载荷，拒绝任何媒体凭据。
static int cubee_register(struct cubee_maintenance *s, const struct cubee_command *cmd,
                          yyjson_val *root, bool busy)
{
    if (s->failure) return s->failure;
    // 为所有命令复用已确认的持久状态。
    // 即使新请求载荷有误也先尊重该服务的故障边界。
    // 命令重投先匹配请求身份，载荷冲突时保留原任务的证据。
    // 沿用控制日志的指纹规则，重试的发出时间不会改变操作身份。
    // 最新已保存阶段的时间、代码和成功位一起重用。
    // 已经存在待发阶段时重投直接使用该次补发，不增加额外派发工作。
    int rc = cubee_journal_replay(s->journal,cmd);
    if (rc) return rc > 0 ? 0 : rc;
    bool deletion = !strcmp(cmd->kind,"deleteRecording");
    if (!deletion && strcmp(cmd->kind,"formatStorage")) return -EINVAL;
    // 已经接受格式化操作时禁止新删除。
    // 即使平台尚未确认第一条回执，也不能抢占它的介质。
    if (deletion && cubee_format_active(s)) return -EBUSY;
    // 无效载荷或未支持槽位只登记失败 ACK。
    // 任务槽位用尽时拒绝新的任务，旧进度及结果按原预算完整保留。
    // 无需在 MQTT 命令处理锁中等待物理卡探测。
    // 删除不携带媒体会话凭据。字段非法时保持平台原 reqId 以便明确回绝。
    // 槽位必须使用设备实际支持的物模型身份，无法映射时直接失败。
    yyjson_val *payload = yyjson_obj_get(root,"payload");
    const char *reject = NULL;
    if (yyjson_obj_get(root,"mediaConnection") || !cubee_job_payload(payload,deletion)) reject = "BAD_PAYLOAD";
    else if (!yyjson_equals_str(yyjson_obj_get(payload,"storageId"),"sd0")) reject = "STORAGE_UNAVAILABLE";
    if (reject) return cubee_journal_record(s->journal,cmd,NULL,false,reject);
    if (!deletion && busy) return -EBUSY;
    size_t i, n;
    yyjson_val *v;
    // 同时可处理 128 + 1 的平台分包。继续接单前须有足够空间保留实际结果。
    // 已完成但结果尚未确认的批次仍占任务槽，释放额度以网络出队提交为准。
    // 新增动作必须为未来实际结果留空间，避免完成物理操作后无法恢复上报。
    // 满队列回执不占用为正在删除的任务保留的结果空间。
    unsigned jobs = 0;
    yyjson_arr_foreach(cubee_section(s->journal,"commands"),i,n,v) {
        yyjson_val *d = yyjson_obj_get(v,"deletion");
        if (!deletion && (yyjson_obj_get(v,"format") || (d && !cubee_job_done(d,false)))) return -EBUSY;
        if (deletion && d && ++jobs >= 2) return -EBUSY;
    }
    // 提交卡外日志是接单边界，任务范围与 ACCEPTED 同时落盘。
    // 发送器之后负责 QoS 1 投递，回执传输前不会启动写卡。
    return cubee_job_record(s->journal,cmd,NULL,true,"ACCEPTED",payload);
}

// 命令身份由公共协议层提供，核实传入正文的身份一致后再接受。
int cubee_maintenance_command(struct cubee_maintenance *s, const struct cubee_command *cmd,
                              const struct cubee_message *msg, bool busy)
{
    if (!s || !cmd || !msg || !msg->payload || !msg->size || msg->size > 16384 ||
        msg->topic != CUBEE_COMMAND || !msg->packet) return -EINVAL;
    // 入站正文只在本次调用期间可用。
    // 合法删除清单由事务写入自己的文档，不能把传输层指针带入后台。
    yyjson_doc *doc = yyjson_read((const char *)msg->payload,msg->size,0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    int rc = -EBADMSG;
    // 请求号和命令种类必须与指纹来源相同。
    // 通过控制线程后不保留令牌或原始 MQTT 缓冲区。
    if (yyjson_equals_str(yyjson_obj_get(root,"reqId"),cmd->id) &&
        yyjson_equals_str(yyjson_obj_get(root,"type"),cmd->kind)) {
        pthread_mutex_lock(&s->mu);
        rc = cubee_register(s,cmd,root,busy);
        pthread_mutex_unlock(&s->mu);
    }
    yyjson_doc_free(doc);
    return rc;
}

// 待发业务回执优先于事件。同一时刻只允许一份消息等待 PUBACK。
int cubee_maintenance_next(struct cubee_maintenance *s, char **wire, size_t *size, bool *event)
{
    if (!s || !wire || *wire || !size || !event) return -EINVAL;
    pthread_mutex_lock(&s->mu);
    // 所有旧 ACK 先于实际进度，以便同一请求早 DONE 先被平台确认。
    // 发布在锁外进行，期间新状态最多追加到原队列，不改变本次已经取出的队首项。
    // 同一设备只有一个删除发送者会执行出队。
    // 已保留的 ACK 阶段包含原始业务时间及同一个请求身份。
    // 在其成功前不取该任务的下一阶段结果。
    *event = false;
    int rc = s->failure ? s->failure : *s->event ? -EALREADY : cubee_journal_next(s->journal,wire,size);
    if (!rc) {
        size_t i, n;
        yyjson_val *cmd;
        yyjson_arr_foreach(cubee_section(s->journal,"commands"),i,n,cmd) {
            yyjson_val *job = yyjson_obj_get(cmd,"format");
            if (!job) job = yyjson_obj_get(cmd,"deletion");
            // reqID 仅用于定位进度队列，ACK 使用全局命令出队顺序。
            // 业务成功位不参与消息 QoS 的选择。
            // 没有等待确认的报告时，发送窗口留给下一个任务。
            yyjson_val *v = yyjson_arr_get_first(yyjson_obj_get(job,"reports"));
            if (!v) continue;
            // 复制只读文档中的队首，锁外由发送方释放。
            // 进行中的磁盘提交可能销毁当前快照。
            *wire = yyjson_val_write(v,0,size);
            rc = *wire ? 1 : -ENOMEM;
            if (*wire) {
                const char *id = cubee_text(cmd,"id",256);
                memcpy(s->event,id,strlen(id)+1);
                *event = true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&s->mu);
    return rc;
}

// 对应接单回执确认后唤醒工作者，接单消息未被 MQTT 接收时禁止开始写操作。
int cubee_maintenance_confirm(struct cubee_maintenance *s, const struct cubee_message *msg)
{
    if (!s || !msg || msg->packet) return -EPROTO;
    pthread_mutex_lock(&s->mu);
    int rc = s->failure;
    if (!rc) {
        // ACK 和进度有不同的主题和确认队列。
        // 收到非目标 PUBACK 时不改变在途状态。
        if (*s->event) rc = msg->topic == CUBEE_EVENT ? cubee_progress_confirm(s) : -EPROTO;
        else rc = cubee_journal_confirm(s->journal,msg);
    }
    // 只读取已持久化的实际待发状态。
    // PUBACK 后如果出队提交尚未完成，重启仍应重放对应阶段。
    // 后台通过缺少该请求的待发回执判断必要阶段已经交付。
    // 只有持久化的 ACK 出队状态才能放行后续实际操作。
    // 两个工作者根据阶段各自检查需要启动的任务，确认信号本身不传递业务结果。
    if (!rc) pthread_cond_broadcast(&s->wake);
    pthread_mutex_unlock(&s->mu);
    return rc;
}

// 断线只重置发送标志。持久任务和已经生成的原始进度仍可重发。
void cubee_maintenance_disconnect(struct cubee_maintenance *s)
{
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    cubee_journal_disconnect(s->journal);
    // 下次连接从现存队首恢复，不重新创建消息和执行代次。
    // Publish 失败就退出本连接，传输错误时不推进持久队列。
    *s->event = 0;
    pthread_mutex_unlock(&s->mu);
}

// 对实际执行的任务创建独立快照，避免在阻塞 I/O 期间持有业务日志锁。
static int cubee_take(struct cubee_work *w, bool preparing)
{
    // 即使前一条清单仍在删文件，后一条多段命令也能及时核对并登记早回执。
    // 准备与写入的候选条件互斥，避免一条任务同时交给两个工作者。
    // 已经早 DONE 的批次或单段仅由唯一 I/O 工作者接管。
    struct cubee_journal *j = w->s->journal;
    size_t i, n;
    yyjson_val *cmd;
    yyjson_arr_foreach(cubee_section(j,"commands"),i,n,cmd) {
        yyjson_val *job = yyjson_obj_get(cmd,"format");
        bool format = job != NULL;
        if (!job) job = yyjson_obj_get(cmd,"deletion");
        if (!job || cubee_job_done(job,format)) continue;
        bool pending = yyjson_is_true(yyjson_obj_get(cmd,"pending"));
        yyjson_val *ids = yyjson_obj_get(yyjson_obj_get(job,"payload"),"recordingIds");
        // 单条删除的最终业务结果依赖真实删除。
        // 批量删除先检查整批的物理卷，再交给另一工作者逐项执行。
        if (preparing != (!format && pending && yyjson_arr_size(ids) > 1)) continue;
        const char *id = cubee_text(cmd,"id",256);
        // 当相应阶段仍未收到传输确认，直接交回工作槽等待发送器。
        // 仅用持久日志决定能否执行，避免单纯依赖 MQTT 库回调时序。
        if (cubee_journal_waiting(j,id)) continue;
        size_t size;
        // TF 读写期间不持有控制日志锁，避免设备忙时拖慢正常接单。
        // 返回后以 reqId 重新寻找条目，期间底层命令切片可能被新任务替换。
        // 任务快照只保留当前条目，避免复制整个控制表。
        char *json = yyjson_val_write(cmd,0,&size);
        if (!json) return -ENOMEM;
        w->doc = yyjson_read(json,size,0);
        free(json);
        if (!w->doc) return -ENOMEM;
        memcpy(w->id,id,strlen(id)+1);
        w->pending = pending;
        return 1;
    }
    return 0;
}

// 最终回执和清除任务清单不可拆分，单条删除无需另外发送进度。
static int cubee_finish(struct cubee_work *w, const char *code, bool drop)
{
    struct cubee_maintenance *s = w->s;
    // 单段晚回执依赖唯一录像工作者实际完成。
    // 根取消时保留原接单日志，重启可重新核对当前介质和索引。
    // 取消后保留已提交的任务状态。
    // 重启恢复会根据最新的持久阶段处理。
    if (atomic_load(&s->stop)) return 0;
    pthread_mutex_lock(&s->mu);
    // 单段执行结束或多段预检失败后只保留最终 ACK。
    // 批量预检通过仍要保留清单，等早 DONE 的 PUBACK 出队后才开始磁盘工作。
    // 最终回执和其排队状态作为同一文件写出。
    // 写失败由主控错误路径收口，本次 failure 在磁盘恢复前不清除。
    int rc = s->failure ? s->failure : cubee_job_finish(s->journal,w->id,!*code,*code ? code : "DONE",drop);
    pthread_mutex_unlock(&s->mu);
    return rc;
}

// 批量预检先核对挂载卷，允许空间耗尽时删除以回收容量。
// 真正删除时仍由录像器逐段检查卷号和当前写入状态。
static int cubee_delete(struct cubee_work *w, yyjson_val *job, bool preparing)
{
    struct cubee_maintenance *s = w->s;
    yyjson_val *payload = yyjson_obj_get(job,"payload"), *ids = yyjson_obj_get(payload,"recordingIds");
    const char *volume = cubee_text(payload,"volumeId",8);
    // 批量预检独立运行，上一清单的文件操作耗时不会阻住新早回执。
    // 探测错误或换卷会回失败。
    // 预检之后仍可能发生拔卡，所以真正执行前必须再验当前目录。
    if (preparing) {
        struct cubee_storage_report report;
        int rc = cubee_storage_probe(&s->options,&report);
        // 挂载目录无法确认卷号时返回介质不可用。
        // 已确认卷号与请求不一致则单独上报换卡。
        const char *code = rc || !*report.volume_id ? "STORAGE_UNAVAILABLE" :
                           strcasecmp(volume,report.volume_id) ? "VOLUME_MISMATCH" : "";
        return cubee_finish(w,code,*code != 0);
    }
    // 从最后一次已持久保存的结果之后继续。
    // 待发送的结果即使 MQTT 离线也继续写入卡外日志。
    // 单个处理中分包的失败码在本地受固定上限控制。
    unsigned offset = (unsigned)yyjson_get_uint(yyjson_obj_get(job,"processed"));
    unsigned total = (unsigned)yyjson_arr_size(ids);
    const char *codes[16];
    unsigned n = 0;
    for (unsigned i = offset; i < total; ++i) {
        // 取消发生时不将关机本身写成录像删除失败。
        // 已提交包完整保留，未提交位置在恢复后重新核实。
        if (atomic_load(&s->stop)) return 0;
        const char *id = yyjson_get_str(yyjson_arr_get(ids,i));
        // 回调实现负责串行化实卡写入，服务只提交一条逻辑身份。
        // 任何返回的非空错误码都按原样关联当前条目。
        const char *code = s->hooks.remove ? s->hooks.remove(s->hooks.ctx,volume,id) : "STORAGE_UNAVAILABLE";
        if (!code) return -EIO;
        if (total == 1) return cubee_finish(w,code,true);
        codes[n++] = code;
        // 凑满一包或达到结束位置立即提交。
        // 提交成功才能进入下一包，保持恢复水位和实际进度一致。
        // 进度与待发送字节共用提交点。
        // 写入失败留下此前有效的磁盘状态，恢复后按原任务重新核对可重复执行的项。
        if (n == 16 || i+1 == total) {
            int rc = cubee_progress_delete(w,offset,codes,n);
            if (rc) return rc;
            offset += n;
            n = 0;
        }
    }
    return 0;
}

// DONE 仅表示已接手维护。成功必须依靠实际重挂载和核验后的终态进度。
// 重启时格式化中的任务只允许报中断，已经保存新卷的任务仅执行验证。
static int cubee_format(struct cubee_work *w, yyjson_val *job)
{
    struct cubee_maintenance *s = w->s;
    // 重启可能发生在任何一条磁盘指令后。只有已登记的新卷可继续验证。
    // 只有验证阶段拥有已经落盘的新卷身份。
    // 不确定结果必须上报中断，不能重新运行格式化程序。
    if (!w->pending && !yyjson_equals_str(yyjson_obj_get(job,"stage"),"verifying"))
        return cubee_progress_finish(w,"INTERRUPTED");
    // 开始操作时先提交最终业务回执，后续实际结果通过 storageFormatProgress 发送。
    // 断电后读取到已结算命令，禁止再次执行有破坏性的阶段。
    if (w->pending) {
        int rc = cubee_finish(w,"",false);
        if (rc || atomic_load(&s->stop)) return rc;
    }
    struct cubee_storage_report report;
    struct cubee_mount_identity id = s->identity;
    // 未提供录像暂停或恢复能力的配置不能执行格式化。
    // 没有正在录制也要先释放所有占用挂载点的待机句柄。
    struct cubee_format_job task = {w,cubee_progress_format,&s->stop};
    // 暂停期间不持有挂载门，等待中的录像初始化仍可正常退回。
    // 停止失败由外层执行者负责恢复已改变的状态。
    // 恢复回调不能保留栈上报告。
    // 验证成功才提供新卷容量，失败时让周期观察者重新探测。
    int rc = s->hooks.pause && s->hooks.resume ? s->hooks.pause(s->hooks.ctx) : -ENOTSUP;
    if (!rc) {
        // 同时只允许一个工作者准备或验证介质。
        // 原卡在等待时可能已经被移除，操作入口将再次检查卷和分区。
        pthread_mutex_lock(&s->gate);
        if (w->pending) {
            cubee_maintenance_mount(s,&id);
            rc = cubee_storage_format(&s->options,s->configured ? &id : NULL,&task,&report);
        } else {
            rc = cubee_job_mount(yyjson_obj_get(job,"newMount"),&id) ?
                 cubee_storage_verify(&s->options,&id,&report) : -EINVAL;
        }
        pthread_mutex_unlock(&s->gate);
        // 先提交已核实的卷号并解除格式化限制，再让录像器进入正常挂载检查。
        // 日志失败或已请求退出时不得重开写入者。
        if (atomic_load(&s->stop)) return 0;
        int saved = cubee_progress_finish(w,!rc ? NULL : w->pending ? "FORMAT_FAILED" : "VERIFY_FAILED");
        if (!saved && !atomic_load(&s->stop)) s->hooks.resume(s->hooks.ctx,rc ? NULL : &report);
        return saved;
    }
    if (atomic_load(&s->stop)) return 0;
    return cubee_progress_finish(w,w->pending ? "FORMAT_FAILED" : "VERIFY_FAILED");
}

// 两个工作者分别处理批量删除预检与介质操作；没有任务时等待条件变量。
// 线程错误停止后续作业，控制循环能从 next 取得实际失败码。
// MQTT 断线只影响发送者，已准许的磁盘工作用同一根上下文继续。
// 信号是边缘提示，本轮可以消费已在启动时读到的恢复记录。
// 同一个唤醒可能覆盖多次提交，连续处理到当前队列没有可执行项。
// 失去 MQTT 确认时工作者等待通知，避免高频轮询和不断创建替代线程。
static void *cubee_run(struct cubee_maintenance *s, bool preparing)
{
    pthread_mutex_lock(&s->mu);
    while (!s->failure && !atomic_load(&s->stop)) {
        struct cubee_work w = {.s=s};
        // 条件变量允许虚假唤醒，所以每次都重新读取持久状态。
        // 仅在服务关闭或日志失败时退出工作循环。
        int rc = cubee_take(&w,preparing);
        if (!rc) {
            pthread_cond_wait(&s->wake,&s->mu);
            continue;
        }
        // 媒体调用和磁盘扫描不能阻塞 MQTT 线程获取下一条回执。
        // 任务持有独立 DOM，使用结束后由当前线程归还。
        if (rc > 0) {
            pthread_mutex_unlock(&s->mu);
            yyjson_val *cmd = yyjson_doc_get_root(w.doc), *job = yyjson_obj_get(cmd,"format");
            rc = job ? cubee_format(&w,job) : cubee_delete(&w,yyjson_obj_get(cmd,"deletion"),preparing);
            yyjson_doc_free(w.doc);
            pthread_mutex_lock(&s->mu);
        }
        // 本地同步失败必须向上返回，由下次启动重新验证完整日志。
        // 失败后禁止纯内存游标继续推进。
        if (rc) s->failure = rc;
    }
    pthread_mutex_unlock(&s->mu);
    return NULL;
}
// 普通作业线程顺序执行删除和格式化。
static void *cubee_worker(void *p) { return cubee_run(p,false); }
// 预检线程只处理多项删除，不能抢占已进入执行阶段的任务。
static void *cubee_preflight(void *p) { return cubee_run(p,true); }

// 关闭时先停止取新任务，等待正在执行的回调结束，再释放配置和日志。
void cubee_maintenance_cancel(struct cubee_maintenance *s)
{
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    // 停止标志同时供 FAT 扫描和格式化工具等待路径检查。
    // 广播同时唤醒空闲的预检与执行线程。
    atomic_store(&s->stop,true);
    pthread_cond_broadcast(&s->wake);
    pthread_mutex_unlock(&s->mu);
}

// 资源由成功的 open 统一移交给 close。
// 部分创建失败也通过此入口释放动态分配对象。
static void cubee_release(struct cubee_maintenance *s)
{
    cubee_journal_close(&s->journal);
    free((char *)s->startup.path);
    free(s);
}

// 应先停止外部的存储观察，再关闭维护实例。
// 销毁同步原语之前必须回收两路工作者。
void cubee_maintenance_close(struct cubee_maintenance **service)
{
    if (!service || !*service) return;
    struct cubee_maintenance *s = *service;
    cubee_maintenance_cancel(s);
    // 工作者完成当前原子日志事务后才退出。
    // 关闭过程中不清空尚未确认的离线包。
    pthread_join(s->worker,NULL);
    pthread_join(s->prepare,NULL);
    pthread_cond_destroy(&s->wake);
    pthread_mutex_destroy(&s->gate);
    pthread_mutex_destroy(&s->mu);
    cubee_release(s);
    *service = NULL;
}

// 启动只接管删除与格式化专用日志。不能把观看状态误当作可执行任务。
static int cubee_load(struct cubee_maintenance *s, const char *path)
{
    // 外层日志已校验状态版本和原 ACK。还需核对独立删除任务的数据结构。
    // 历史已结算记录可以只保留最新回执，在途任务则必须重新验证原始清单。
    // 开机期间发现损坏或超限直接交给设备持久状态错误路径。
    // 删除日志读取时同时限制未完成工作和未确认进度，不受消息重投次数影响。
    // 一次仅恢复至多两个任务，设备可以处理同一次选择产生的跨 128 上限尾包。
    int rc = cubee_journal_open(&s->journal,path);
    if (rc) return rc;
    size_t i, n;
    yyjson_val *cmd;
    yyjson_arr_foreach(cubee_section(s->journal,"commands"),i,n,cmd) {
        // 已经结束的拒绝命令可以只保留最后回执。
        // 尚未结算的命令一定要有能够恢复的任务对象。
        yyjson_val *kind = yyjson_obj_get(cmd,"kind");
        if (!yyjson_equals_str(kind,"deleteRecording") && !yyjson_equals_str(kind,"formatStorage")) return -EBADMSG;
        if (yyjson_is_true(yyjson_obj_get(cmd,"pending")) && !yyjson_obj_get(cmd,"format") &&
            !yyjson_obj_get(cmd,"deletion")) return -EBADMSG;
    }
    // 旧版本的 FAT 修复日志与删除日志共用基础文件名。
    // 不能将恢复文件建立在 TF 卡录像树中。
    size_t length = strlen(path);
    if (length >= 10 && !strcmp(path+length-10,".deletions")) length -= 10;
    char *backup = NULL;
    if (asprintf(&backup,"%.*s.fat-repair",(int)length,path) < 0) return -ENOMEM;
    s->startup.path = backup;
    s->startup.stop = &s->stop;
    return 0;
}

// 只在全部资源准备好之后交出服务句柄，部分启动失败按逆序释放。
int cubee_maintenance_open(struct cubee_maintenance **out, const char *path,
                           const struct cubee_storage_options *o, const struct cubee_mount_identity *id,
                           const struct cubee_maintenance_hooks *hooks)
{
    // 未配置录像时仍需恢复拒绝结果并允许幂等重放。
    // 自动挂载身份一旦提供，就必须先校验完整路径。
    if (!out || *out || !hooks || (id && cubee_storage_validate(o,id))) return -EINVAL;
    struct cubee_maintenance *s = calloc(1,sizeof(*s));
    if (!s) return -ENOMEM;
    atomic_init(&s->stop,false);
    // 设备层配置的字符串和回调上下文借用至 close。
    // 复制身份数组避免格式化后意外改写原始配置。
    s->hooks = *hooks;
    if (o) s->options = *o;
    if (id) {
        s->configured = true;
        s->identity = *id;
    }
    // 启动线程前装载并校验持久记录。
    // 文件不可读时禁止退到空队列，避免相同请求被重复执行。
    int rc = cubee_load(s,path);
    if (rc || (rc = -pthread_mutex_init(&s->mu,NULL))) goto done;
    if ((rc = -pthread_mutex_init(&s->gate,NULL))) goto mu;
    if ((rc = -pthread_cond_init(&s->wake,NULL))) goto gate;
    // pthread 接口直接返回错误码，统一转换为负 errno。
    // 若第二个线程启动失败，先停止已经启动的工作者。
    if ((rc = -pthread_create(&s->worker,NULL,cubee_worker,s))) goto wake;
    if (!(rc = -pthread_create(&s->prepare,NULL,cubee_preflight,s))) {
        *out = s;
        return 0;
    }
    cubee_maintenance_cancel(s);
    pthread_join(s->worker,NULL);
wake:
    pthread_cond_destroy(&s->wake);
gate:
    pthread_mutex_destroy(&s->gate);
mu:
    pthread_mutex_destroy(&s->mu);
done:
    cubee_release(s);
    return rc;
}
