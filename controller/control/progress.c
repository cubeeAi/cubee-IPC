// 进度的累计位置和可重发字节同事务落盘，重启时按原顺序补发。
#define _POSIX_C_SOURCE 200809L
// 删除操作每 16 项产生一个进度包，格式化按阶段产生进度。
// 两类事件都保留在命令对象内，避免离线状态下挤占 ACK 队列。
// 操作阶段的推进和消息构造共用一份临时副本。
#include "jobs.h"
#include <stdio.h>

// 任务可能同时失去已确认的旧报告，因此每次都在最新快照定位。
// 持有维护锁，不能跨提交复用可变节点。
static int cubee_job_edit(struct cubee_maintenance *s, const char *id, const char *key,
                          struct cubee_edit *e, yyjson_mut_val **job)
{
    // mu 串行化任务读取、接单和出队提交。
    // 临时指针只在锁中使用，跨锁工作携带独立的任务快照。
    if (s->failure) return s->failure;
    // TF 读写期间不持有控制日志锁，避免设备忙时拖慢正常接单。
    // 返回后以 reqId 重新寻找条目，期间底层命令切片可能被新任务替换。
    int pos = cubee_find(s->journal,id);
    if (pos < 0) return -ENOENT;
    int rc = cubee_edit_begin(s->journal,e);
    if (rc) return rc;
    *job = yyjson_mut_obj_get(yyjson_mut_arr_get(e->commands,(size_t)pos),key);
    if (*job) return 0;
    yyjson_mut_doc_free(e->doc);
    return -EBADMSG;
}

// 同一请求在失败重投时保留第一次生成的消息 ID 和时间。
// 前缀和位置由平台合同定义，时间戳单位为毫秒。
static yyjson_mut_val *cubee_event(struct cubee_edit *e, yyjson_mut_val *job, const char *id,
                                   const char *stage, unsigned processed, struct timespec now)
{
    // Reports 是未确认原包，已处理计数与这些原包在同一事务提交。
    // Reports 按已生成顺序保留网络未确认的完整字节，发布后只移除首项。
    // 事件类型按作业区分为 recordingDeletionProgress 或 storageFormatProgress。
    // MessageID 使用独立于 MQTT 包号的身份，断开后继续沿用。
    yyjson_mut_val *reports = yyjson_mut_obj_get(job,"reports");
    if (!reports) reports = yyjson_mut_obj_add_arr(e->doc,job,"reports");
    yyjson_mut_val *v = yyjson_mut_obj(e->doc);
    // Type 使用产品模型声明的 info。
    // Timestamp 是生成进度的 Unix 毫秒时间，重发时不刷新。
    // Params 将命令关联、累计计数和本次实际增量放在同一信封。
    char message[96];
    if (!v || !reports || !yyjson_mut_arr_append(reports,v) ||
        cubee_progress_id(message,id,stage,processed) ||
        !yyjson_mut_obj_add_str(e->doc,v,"eventId",stage ? "storageFormatProgress" : "recordingDeletionProgress") ||
        !yyjson_mut_obj_add_strcpy(e->doc,v,"messageId",message) ||
        !yyjson_mut_obj_add_str(e->doc,v,"eventType","info") ||
        !yyjson_mut_obj_add_uint(e->doc,v,"timestamp",(uint64_t)now.tv_sec*1000+now.tv_nsec/1000000)) return NULL;
    return yyjson_mut_obj_add_obj(e->doc,v,"params");
}

// 旧卷截止时间按 UTC 固定三位毫秒，避免把本地时区写入平台数据。
static int cubee_begin_format(struct cubee_edit *e, yyjson_mut_val *job,
                               const struct cubee_mount_identity *id, struct timespec now)
{
    // 时间与旧卷必须来自同一次开始操作。
    // 截止点用于区分格式化前的历史录像和新卷产生的内容。
    struct tm tm;
    char text[25];
    // 时钟转换失败时不进入卸载流程。
    // 固定的三位小数保证平台按 UTC 毫秒解析。
    if (!id || !gmtime_r(&now.tv_sec,&tm) || strftime(text,20,"%Y-%m-%dT%H:%M:%S",&tm) != 19 ||
        snprintf(text+19,6,".%03ldZ",now.tv_nsec/1000000) != 5) return -EINVAL;
    return yyjson_mut_obj_add_strcpy(e->doc,job,"oldVolumeId",id->volume_id) &&
           yyjson_mut_obj_add_strcpy(e->doc,job,"formatCutoffAt",text) ? 0 : -ENOMEM;
}

// 新卷准备重新挂载前就要保存身份。掉电后可直接进入验证，无须重做格式化。
static int cubee_new_mount(struct cubee_edit *e, yyjson_mut_val *job,
                            const struct cubee_mount_identity *id)
{
    // CID 标识卡，卷序列标识格式化代际，分区起点和长度约束介质上的确切范围。
    // 四项必须同时匹配，避免同一插槽换卡或旧配置指向新文件系统。
    // start_sector 与 sectors 使用 sysfs 约定的 512 字节扇区，不以容量估算替代。
    yyjson_mut_val *fresh = yyjson_mut_obj_add_obj(e->doc,job,"newMount");
    if (!id || !fresh || !yyjson_mut_obj_add_strcpy(e->doc,fresh,"card_cid",id->card_cid) ||
        !yyjson_mut_obj_add_strcpy(e->doc,fresh,"volume_id",id->volume_id) ||
        !yyjson_mut_obj_add_uint(e->doc,fresh,"start_sector",id->start_sector) ||
        !yyjson_mut_obj_add_uint(e->doc,fresh,"sectors",id->sectors)) return -ENOMEM;
    // 新身份必须同时写入任务和全局挂载记录。
    // 任务消息确认后会清理，但后续启动仍然需要格式化后的真实卷号。
    yyjson_mut_obj_remove_key(e->root,"formattedMount");
    yyjson_mut_val *copy = yyjson_mut_val_mut_copy(e->doc,fresh);
    return copy && yyjson_mut_obj_add_val(e->doc,e->root,"formattedMount",copy) ? 0 : -ENOMEM;
}

// 只有成功报告允许携带新卷和截止时间。错误原因不包含底层设备路径。
static int cubee_format_event(struct cubee_work *w, const char *stage,
                              const struct cubee_mount_identity *id, const char *failure)
{
    // 进度回调只在本次作业中同步调用。
    // w->id 由快照持有，序列化完成之前始终有效。
    struct cubee_maintenance *s = w->s;
    struct cubee_edit e;
    yyjson_mut_val *job;
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME,&now)) return -errno;
    int rc = cubee_job_edit(s,w->id,"format",&e,&job);
    if (rc) return rc;
    // 开始阶段记录真实旧卷并冻结截止时间。
    // 验证阶段沿用原始截止时间，不采用再次启动的本机时间。
    if (!strcmp(stage,"formatting")) rc = cubee_begin_format(&e,job,id,now);
    if (!strcmp(stage,"verifying")) rc = cubee_new_mount(&e,job,id);
    // 只在事务副本中替换阶段。
    // 写入失败不会使其他工作线程看到尚未持久化的状态。
    yyjson_mut_obj_remove_key(job,"stage");
    const char *old = yyjson_mut_get_str(yyjson_mut_obj_get(job,"oldVolumeId"));
    yyjson_mut_val *p = cubee_event(&e,job,w->id,stage,0,now);
    if (!rc && (!p || !yyjson_mut_obj_add_str(e.doc,job,"stage",stage) ||
        !yyjson_mut_obj_add_str(e.doc,p,"operationId",w->id) ||
        !yyjson_mut_obj_add_str(e.doc,p,"storageId","sd0") ||
        !yyjson_mut_obj_add_str(e.doc,p,"stage",stage) ||
        (old && !yyjson_mut_obj_add_str(e.doc,p,"oldVolumeId",old)) ||
        (failure && !yyjson_mut_obj_add_str(e.doc,p,"failureReason",failure)))) rc = -ENOMEM;
    // 验证后仍要确认新身份和旧时间存在。
    // 缺任一证据都会中止成功报告。
    if (!rc && !strcmp(stage,"succeeded")) {
        yyjson_mut_val *fresh = yyjson_mut_obj_get(job,"newMount");
        const char *volume = yyjson_mut_get_str(yyjson_mut_obj_get(fresh,"volume_id"));
        const char *cutoff = yyjson_mut_get_str(yyjson_mut_obj_get(job,"formatCutoffAt"));
        if (!volume || !cutoff || !yyjson_mut_obj_add_str(e.doc,p,"newVolumeId",volume) ||
            !yyjson_mut_obj_add_str(e.doc,p,"formatCutoffAt",cutoff)) rc = -EBADMSG;
    }
    if (!rc) rc = cubee_edit_commit(s->journal,&e,false);
    yyjson_mut_doc_free(e.doc);
    return rc;
}

// 只有阶段提交成功才允许格式化函数继续；持久化失败永久停止本轮服务。
int cubee_progress_format(void *ctx, const char *stage, const struct cubee_mount_identity *id)
{
    struct cubee_work *w = ctx;
    pthread_mutex_lock(&w->s->mu);
    // failure 保留本进程无法继续保证持久语义的错误。
    // 后续接单及执行看到该错误后退出，避免状态不明时继续写 TF。
    // 出错后不再允许继续擦除或发送半份结果。
    int rc = cubee_format_event(w,stage,id,NULL);
    if (rc) w->s->failure = rc;
    pthread_mutex_unlock(&w->s->mu);
    return rc;
}

// 成功、失败都使用同一套持久进度顺序。
int cubee_progress_finish(struct cubee_work *w, const char *failure)
{
    pthread_mutex_lock(&w->s->mu);
    // 错误由操作类别映射为稳定协议码。
    // 只有调用方传入空原因才表示核验成功。
    int rc = cubee_format_event(w,failure ? "failed" : "succeeded",NULL,failure);
    pthread_mutex_unlock(&w->s->mu);
    return rc;
}

// 每次最多提交 16 个结果。单条失败不覆盖同批已成功的条目。
int cubee_progress_delete(struct cubee_work *w, unsigned offset, const char **codes, unsigned n)
{
    // 执行器调用者负责提供连续的游标位置，包头只描述本条命令。
    // 没有到达尾部时，内容依然可单独被平台确认。
    // 错误码是对当前目标的一次明确结论。
    // 源数组按同一索引迭代，防止成功项和失败项对错文件。
    yyjson_val *cmd = yyjson_doc_get_root(w->doc);
    yyjson_val *payload = yyjson_obj_get(yyjson_obj_get(cmd,"deletion"),"payload");
    yyjson_val *ids = yyjson_obj_get(payload,"recordingIds");
    // Total 创建任务后固定，等于下发的 ID 数组长度。
    // Deleted 中每项都是已确认的实际成功。空时也编码为数组。
    // Failures 中每项都属于本包且与 Deleted 互斥。
    unsigned total = (unsigned)yyjson_arr_size(ids), end = offset+n;
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME,&now)) return -errno;
    struct cubee_edit e;
    yyjson_mut_val *job;
    pthread_mutex_lock(&w->s->mu);
    // 事件可能在断线期间生成，因此不依赖 MQTT 客户端存在。
    // 先定位作业，再用原始清单确定每一项身份。
    int rc = cubee_job_edit(w->s,w->id,"deletion",&e,&job);
    if (!rc) {
        // 进度与待发送字节共用提交点。
        // 写入失败留下此前有效的磁盘状态，恢复后按原任务重新核对可重复执行的项。
        yyjson_mut_obj_remove_key(job,"processed");
        yyjson_mut_val *p = cubee_event(&e,job,w->id,NULL,end,now);
        if (!p || !yyjson_mut_obj_add_uint(e.doc,job,"processed",end) ||
            !yyjson_mut_obj_add_str(e.doc,p,"commandReqId",w->id) ||
            !yyjson_mut_obj_add_str(e.doc,p,"stage",total == end ? "finished" : "running") ||
            !yyjson_mut_obj_add_uint(e.doc,p,"totalCount",total) ||
            !yyjson_mut_obj_add_uint(e.doc,p,"processedCount",end)) rc = -ENOMEM;
        // 即使没有成功项或失败项，也保留两个数组。
        // 旧消费者据此区分空结果和缺字段。
        yyjson_mut_val *ok = yyjson_mut_obj_add_arr(e.doc,p,"deletedIds");
        yyjson_mut_val *bad = yyjson_mut_obj_add_arr(e.doc,p,"failures");
        if (!ok || !bad) rc = -ENOMEM;
        // 返回码数组和原始清单共享同一偏移。
        // 不能在此按成功与失败排序后再回填 ID。
        for (unsigned i = 0; !rc && i < n; ++i) {
            const char *id = yyjson_get_str(yyjson_arr_get(ids,offset+i));
            if (!*codes[i]) {
                if (!yyjson_mut_arr_add_str(e.doc,ok,id)) rc = -ENOMEM;
            } else {
                yyjson_mut_val *item = yyjson_mut_obj(e.doc);
                if (!item || !yyjson_mut_arr_append(bad,item) ||
                    !yyjson_mut_obj_add_str(e.doc,item,"recordingId",id) ||
                    !yyjson_mut_obj_add_str(e.doc,item,"reason",codes[i])) rc = -ENOMEM;
            }
        }
        // 事件时间使用毫秒，回执沿用通用日志的秒。
        // 检查的是完整 JSON 字节总量，超限属于持久状态错误。
        // 冻结字节交给发件箱，后续无须用当前任务状态重新计算报文。
        // 本地同步失败必须向上返回，由下次启动重新验证完整日志。
        // 失败后禁止纯内存游标继续推进。
        if (!rc) rc = cubee_edit_commit(w->s->journal,&e,false);
        yyjson_mut_doc_free(e.doc);
    }
    pthread_mutex_unlock(&w->s->mu);
    return rc;
}

// 在途期间工作者只会追加新包，确认只移除对应任务的头包。
// 最后一次确认仅移除任务清单，保留请求指纹和最后回执以供重投。
int cubee_progress_confirm(struct cubee_maintenance *s)
{
    // 同一个连接处理队首时没有第二个网络工作者并行出队。
    // 追加的下一包仍在原顺序中，出队提交不会跳过它。
    // 进度只从同一已选任务移除头包。
    // 最后一包确认后可以释放活动槽位，幂等缓存仍重放之前的 ACK。
    // PUBACK 与出队提交中间崩溃允许相同进度再次发送。
    int pos = cubee_find(s->journal,s->event);
    if (pos < 0) return -EBADMSG;
    yyjson_val *cmd = yyjson_arr_get(cubee_section(s->journal,"commands"),(size_t)pos);
    bool format = yyjson_obj_get(cmd,"format") != NULL;
    const char *key = format ? "format" : "deletion";
    // 必须读取最新处理位置。
    // 早期的进度首次发送时，最后几项可能仍在录像器执行。
    bool done = cubee_job_done(yyjson_obj_get(cmd,key),format);
    struct cubee_edit e;
    yyjson_mut_val *job;
    int rc = cubee_job_edit(s,s->event,key,&e,&job);
    if (rc) return rc;
    yyjson_mut_val *reports = yyjson_mut_obj_get(job,"reports");
    // 不得由于其他请求插入新的 ACK 就移除错误的队头。
    // 仅当前在途请求的报告队列可以更新。
    if (!yyjson_mut_arr_remove_first(reports)) rc = -EBADMSG;
    else if (done && !yyjson_mut_arr_size(reports))
        yyjson_mut_obj_remove_key(yyjson_mut_arr_get(e.commands,(size_t)pos),key);
    if (!rc) rc = cubee_edit_commit(s->journal,&e,false);
    yyjson_mut_doc_free(e.doc);
    if (!rc) *s->event = 0;
    return rc;
}
