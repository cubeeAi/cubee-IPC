// 业务接单、执行完成和网络交付是三个独立阶段。
// 同一状态只能由主控线程修改。媒体工作者只报告结果，不直接写文件。
#include "journal_internal.h"

// cubee_contains 查找已结束的会话或旧版退役身份。
// 两者都有独立的容量上限，不保存跨事务索引。
static bool cubee_contains(yyjson_val *arr, const char *value)
{
    size_t i, n;
    yyjson_val *v;
    // 身份匹配区分大小写。
    // 只读数组中的文本已经在加载阶段检查过长度。
    yyjson_arr_foreach(arr,i,n,v) if (yyjson_equals_str(v,value)) return true;
    return false;
}

// cubee_camera_allowed 仅在上次持久化明确允许时启动摄像头。
// 目录同步异常时，任何继续启动的操作都必须失败。
bool cubee_camera_allowed(const struct cubee_journal *j)
{
    return j && !j->failed && yyjson_is_true(cubee_section(j,"cameraAllowed"));
}

// 旧版缺省值表示允许拾音；日志失效时禁止继续使用。
bool cubee_microphone_allowed(const struct cubee_journal *j)
{
    return j && !j->failed && !yyjson_is_false(cubee_section(j,"microphoneAllowed"));
}

// 用户许可和既有回执、关闭记录使用同一事务，写盘失败不更改内存快照。
static int cubee_permission(struct cubee_journal *j, const char *key, bool allowed)
{
    // 目录同步异常后，磁盘文件可能已经替换，旧内存快照不能再作为写入依据。
    // 异常状态下不允许通过设置开关恢复日志。
    // 失败结果必须传递给平台。
    if (!j || j->failed) return -EINVAL;
    yyjson_val *v = cubee_section(j,key);
    if (yyjson_is_bool(v) && yyjson_get_bool(v) == allowed) return 0;
    struct cubee_edit e;
    int rc = cubee_edit_begin(j,&e);
    if (rc) return rc;
    // 只替换用户要求的一个许可位。
    // 操作成功后仍由调用方决定实际媒体生命周期。
    yyjson_mut_obj_remove_key(e.root,key);
    rc = yyjson_mut_obj_add_bool(e.doc,e.root,key,allowed) ? cubee_edit_commit(j,&e,false) : -ENOMEM;
    yyjson_mut_doc_free(e.doc);
    return rc;
}

// 相机许可不替代启动验证。
int cubee_camera_set(struct cubee_journal *j, bool allowed)
{
    return cubee_permission(j,"cameraAllowed",allowed);
}

// 麦克风许可独立于本轮观看的音频开关。
int cubee_microphone_set(struct cubee_journal *j, bool allowed)
{
    return cubee_permission(j,"microphoneAllowed",allowed);
}

// 仅在导出请求的会话范围内去重；直播会话使用自己的关闭记录。
bool cubee_export_used(const struct cubee_journal *j, const char *session)
{
    if (!j || j->failed || !session || !*session) return true;
    size_t i, n;
    yyjson_val *v;
    yyjson_arr_foreach(cubee_section(j,"commands"),i,n,v)
        if (yyjson_equals_str(yyjson_obj_get(v,"kind"),"startRecordingExport") &&
            yyjson_equals_str(yyjson_obj_get(v,"session"),session)) return true;
    return false;
}

// cubee_session_closed 先排除异常句柄和无效身份。
// 不能因为状态不可用而重新接纳已经结束的观看。
bool cubee_session_closed(const struct cubee_journal *j, const char *session)
{
    return !j || j->failed || !session || !*session || cubee_contains(cubee_section(j,"closed"),session);
}

// cubee_find 返回快照中的位置，后续只在对应的独立副本上修改。
// 新插入或删除元素会改变位置，调用者不能跨越提交保留该值。
int cubee_find(const struct cubee_journal *j, const char *id)
{
    size_t i, n;
    yyjson_val *v;
    // 上限为 128 项，初次接单和重放都在控制线程执行。
    // 使用下标关联候选副本，避免拷贝整条命令。
    yyjson_arr_foreach(cubee_section(j,"commands"),i,n,v)
        if (yyjson_equals_str(yyjson_obj_get(v,"id"),id)) return (int)i;
    return -1;
}

// cubee_view 判断哪些命令会占用观看容量。
// 兼容已有回放记录，即使当前工作者只负责直播，也必须保护回放身份。
static bool cubee_view(yyjson_val *v)
{
    yyjson_val *kind = yyjson_obj_get(v,"kind");
    return yyjson_equals_str(kind,"startLive") || yyjson_equals_str(kind,"startPlayback");
}

// cubee_journal_waiting 检查是否还有对应的业务结果等待平台接收。
// MQTT 包号在重连后更换，持久化身份始终为 reqId。
bool cubee_journal_waiting(const struct cubee_journal *j, const char *id)
{
    if (!j || j->failed || !id) return true;
    yyjson_val *v;
    size_t i, n;
    // 入队后直到出队提交前都属于未确认状态。
    // 发送标志只覆盖其中很短的一段时间。
    yyjson_arr_foreach(cubee_section(j,"outbox"),i,n,v)
        if (yyjson_equals_str(yyjson_obj_get(v,"reqId"),id)) return true;
    return false;
}

// cubee_evict 仅在命令表已满时寻找早于本次签发的最旧已完成项。
// 不能为了接单删除活动会话、未确认的 ACK 或仍在执行的动作。
static int cubee_evict(const struct cubee_journal *j, struct cubee_edit *e, uint64_t issued)
{
    // 即使条目数量未达上限，后续编码也可能超过字节预算。
    // 完整检查由提交阶段统一执行。
    if (yyjson_mut_arr_size(e->commands) < CUBEE_COMMAND_LIMIT) return 0;
    size_t idx = CUBEE_COMMAND_LIMIT, i, n;
    uint64_t oldest = issued;
    yyjson_val *v;
    // 一次扫描保留最小签发时间的候选。
    // 同一秒的并列项按原始插入顺序淘汰。
    yyjson_arr_foreach(cubee_section(j,"commands"),i,n,v) {
        uint64_t ts = yyjson_get_uint(yyjson_obj_get(v,"issuedAt"));
        if (ts >= oldest || yyjson_is_true(yyjson_obj_get(v,"pending"))) continue;
        // 已发送 DONE 的存储作业还可能有待发进度，禁止淘汰。
        if (yyjson_obj_get(v,"deletion") || yyjson_obj_get(v,"format")) continue;
        // 已成功准备的观看可能仍在发送媒体。
        // 只有存在明确的关闭证据才允许回收它的操作记录。
        if (cubee_view(v) && yyjson_is_true(yyjson_obj_get(yyjson_obj_get(v,"ack"),"ok")) &&
            !cubee_session_closed(j,cubee_text(v,"session",128))) continue;
        // 最后检查队列，避免对时间或会话条件已不满足的元素重复遍历。
        if (cubee_journal_waiting(j,cubee_text(v,"id",256))) continue;
        oldest = ts;
        idx = i;
    }
    // 没有安全的候选时不修改原表，上层可直接回复 BUSY。
    if (idx == CUBEE_COMMAND_LIMIT) return -ENOSPC;
    // 检查使用原始快照的下标，实际删除仅在候选工作区生效。
    // 后续失败时直接放弃整个副本。
    yyjson_mut_val *removed = yyjson_mut_arr_remove(e->commands,idx);
    if (!removed) return -EBADMSG;
    if (!oldest) {
        // 第一版没有签发秒数，单独保存退役身份。
        // 仍由本次候选事务持有被移除项的内存。
        const char *id = yyjson_mut_get_str(yyjson_mut_obj_get(removed,"id"));
        return yyjson_mut_arr_add_str(e->doc,e->legacy,id) ? 0 : -ENOMEM;
    }
    // 水位单调向前，避免淘汰历史操作后重新执行旧消息。
    // 签发时间早于已有水位的操作已被覆盖。
    // 保留较大的旧值可防止重放窗口随乱序请求倒退。
    if (oldest <= yyjson_get_uint(cubee_section(j,"retiredThrough"))) return 0;
    yyjson_mut_obj_remove_key(e->root,"retiredThrough");
    return yyjson_mut_obj_add_uint(e->doc,e->root,"retiredThrough",oldest) ? 0 : -ENOMEM;
}

// cubee_journal_replay 先核对原始内容，再考虑是否已经有同一阶段等待发送。
// 本步骤不使用授权，不创建硬件工作者，也不刷新结果时间戳。
int cubee_journal_replay(struct cubee_journal *j, const struct cubee_command *cmd)
{
    if (!j || j->failed || !cmd) return -EINVAL;
    int pos = cubee_find(j,cmd->id);
    if (pos < 0) return 0;
    // 先查重再检查身份内容。
    // 存在但内容不同的请求必须报告冲突，不能再启动工作者。
    yyjson_val *saved = yyjson_arr_get(cubee_section(j,"commands"),(size_t)pos);
    if (!yyjson_equals_str(yyjson_obj_get(saved,"fingerprint"),cmd->fingerprint)) return -EEXIST;
    yyjson_val *ack = yyjson_obj_get(saved,"ack"), *v;
    size_t i, n;
    // 同一命令的 ACCEPTED 和 DONE 可以同时存在，不可仅按身份去重。
    yyjson_arr_foreach(cubee_section(j,"outbox"),i,n,v)
        if (yyjson_equals(v,ack)) return 1;
    // 队头正在交付时，原始结果可能仍在缓存中。
    // 重放采用追加事务，不触碰已发送的包号。
    struct cubee_edit e;
    int rc = cubee_edit_begin(j,&e);
    if (rc) return rc;
    // 复制完整回执，包括原来的生成秒数。
    // 重放依然要为同一日志中的其他异步动作留下空间。
    yyjson_mut_val *copy = yyjson_val_mut_copy(e.doc,ack);
    rc = copy && yyjson_mut_arr_append(e.outbox,copy) ? cubee_edit_commit(j,&e,true) : -ENOMEM;
    yyjson_mut_doc_free(e.doc);
    // 只有持久化成功才通知上层跳过执行。
    // 失败由控制线程处理连接和重试。
    return rc ? rc : 1;
}

// cubee_result 写入命令表和出站队列两处，保证重放取到同一阶段。
// ACK 仅保存正式字段，不能带入原始授权、拒绝原因详情或内部地址。
static int cubee_result(struct cubee_edit *e, yyjson_mut_val *item, const char *id,
                        bool ok, const char *code)
{
    // 生成时间用于过期检查。
    // 时钟不可用时不能创建永不过期的确认。
    time_t now = time(NULL);
    if (now <= 0) return -EIO;
    // 只有成功接单才占用未来结果槽。
    // 失败和同步完成的操作在首次提交时已有终态。
    bool pending = ok && !strcmp(code,"ACCEPTED");
    yyjson_mut_val *ack = yyjson_mut_obj(e->doc);
    // 业务版本与日志版本相互独立。
    // 重启或升级都不能改变平台接收的信封版本。
    if (!ack || !yyjson_mut_obj_add_uint(e->doc,ack,"schemaVersion",1) ||
        !yyjson_mut_obj_add_strcpy(e->doc,ack,"reqId",id) ||
        !yyjson_mut_obj_add_bool(e->doc,ack,"ok",ok) ||
        !yyjson_mut_obj_add_strcpy(e->doc,ack,"code",code) ||
        !yyjson_mut_obj_add_uint(e->doc,ack,"ts",(uint64_t)now)) return -ENOMEM;
    // 允许最终失败的错误码比接单阶段更长。
    // 对超长转义后的 reqId，在首次执行前拒绝。
    size_t len = 0;
    char *wire = yyjson_mut_val_write(ack,0,&len);
    if (!wire) return -ENOMEM;
    free(wire);
    if (len + (pending ? 64 : 0) > CUBEE_ACK_LIMIT) return -ENOSPC;
    // yyjson 对象只能挂在一个容器内，为队列复制独立节点。
    yyjson_mut_val *copy = yyjson_mut_val_mut_copy(e->doc,ack);
    if (!copy || !yyjson_mut_arr_append(e->outbox,copy)) return -ENOMEM;
    // 旧值即使被移除也仍归可变文档持有。
    // 工作副本构造失败不会影响外部的当前快照。
    yyjson_mut_obj_remove_key(item,"pending");
    yyjson_mut_obj_remove_key(item,"updated");
    yyjson_mut_obj_remove_key(item,"ack");
    if (!yyjson_mut_obj_add_bool(e->doc,item,"pending",pending) ||
        !yyjson_mut_obj_add_uint(e->doc,item,"updated",(uint64_t)now) ||
        !yyjson_mut_obj_add_val(e->doc,item,"ack",ack)) return -ENOMEM;
    return 0;
}

// cubee_journal_record 同时支持接单和同步拒绝。
// 申请新的日志槽位前先查询历史记录，重复指令必须走重放路径。
int cubee_journal_record(struct cubee_journal *j, const struct cubee_command *cmd,
                         const char *session, bool ok, const char *code)
{
    return cubee_job_record(j,cmd,session,ok,code,NULL);
}

// 删除和格式化独占各自的任务对象，入队前复制经过验证的最小载荷。
// 普通控制命令不能带入未检查的存储字段。
int cubee_job_record(struct cubee_journal *j, const struct cubee_command *cmd, const char *session,
                     bool ok, const char *code, yyjson_val *payload)
{
    if (!j || j->failed || !cmd || !cmd->id[0] || !code || !*code || strlen(code) > 64 ||
        (session && strlen(session) > 128)) return -EINVAL;
    // 直接重复调用记录接口不允许覆盖已完成结果。
    // 需要重新投递时使用重放入口。
    if (cubee_find(j,cmd->id) >= 0) return -EEXIST;
    // 已退役的旧版 ID 和有签发时间的水位分别校验。
    // 零时间无法参与有序淘汰，因此同样拒绝。
    if (cmd->issued <= yyjson_get_uint(cubee_section(j,"retiredThrough")) ||
        cubee_contains(cubee_section(j,"legacyRetired"),cmd->id)) return -ENOSPC;
    // 摄像头开关、会话结束记录和未处理请求分别构成准入边界。
    // 完成阶段不通过该入口，因而不会重复分配日志位置。
    if (ok && !strcmp(cmd->kind,"startLive") &&
        (!cubee_camera_allowed(j) || cubee_session_closed(j,session))) return -EACCES;
    struct cubee_edit e;
    int rc = cubee_edit_begin(j,&e);
    if (rc) return rc;
    // 淘汰、增加新命令和排队必须一起提交。
    // 任一步失败都不能使历史请求失去保护。
    rc = cubee_evict(j,&e,cmd->issued);
    if (!rc) {
        yyjson_mut_val *item = yyjson_mut_obj(e.doc);
        // 这里借用调用参数到本次编码结束。
        // 提交后重新解析的快照拥有独立字符串，不依赖调用栈。
        if (!item || !yyjson_mut_arr_append(e.commands,item) ||
            !yyjson_mut_obj_add_str(e.doc,item,"id",cmd->id) ||
            !yyjson_mut_obj_add_str(e.doc,item,"kind",cmd->kind) ||
            !yyjson_mut_obj_add_str(e.doc,item,"fingerprint",cmd->fingerprint) ||
            !yyjson_mut_obj_add_uint(e.doc,item,"issuedAt",cmd->issued) ||
            (session && *session && !yyjson_mut_obj_add_str(e.doc,item,"session",session)))
            rc = -ENOMEM;
        // 命令表和回执都完整后才执行容量检查。
        // 预留不足时未执行操作可安全地向上层报告繁忙。
        if (!rc && payload) {
            bool deletion = !strcmp(cmd->kind,"deleteRecording");
            yyjson_mut_val *job = yyjson_mut_obj_add_obj(e.doc,item,deletion ? "deletion" : "format");
            if (!job) rc = -ENOMEM;
            // 格式化没有模板进度；空对象表示未进入任何破坏性阶段。
            if (!rc && deletion && (!yyjson_mut_obj_add_uint(e.doc,job,"processed",0) ||
                !yyjson_mut_obj_add_val(e.doc,job,"payload",yyjson_val_mut_copy(e.doc,payload)))) rc = -ENOMEM;
        }
        if (!rc) rc = cubee_result(&e,item,cmd->id,ok,code);
        if (!rc) rc = cubee_edit_commit(j,&e,true);
    }
    yyjson_mut_doc_free(e.doc);
    return rc;
}

// cubee_journal_finish 只终结尚未完成的项。
// 晚到的第二次工作者通知不能推翻已经提交的正式结果。
int cubee_journal_finish(struct cubee_journal *j, const char *id, bool ok, const char *code)
{
    return cubee_job_finish(j,id,ok,code,false);
}

// 单条删除或批量预检失败时，回执和清除清单必须原子完成。
int cubee_job_finish(struct cubee_journal *j, const char *id, bool ok, const char *code, bool drop)
{
    if (!j || j->failed || !id || !code || !*code || strlen(code) > 64 ||
        !strcmp(code,"ACCEPTED")) return -EINVAL;
    int pos = cubee_find(j,id);
    if (pos < 0) return -ENOENT;
    // 查不到命令与命令已完成是两类结果。
    // 前者需要排查工作者是否交付了错误的请求身份。
    yyjson_val *v = yyjson_arr_get(cubee_section(j,"commands"),(size_t)pos);
    if (!yyjson_is_true(yyjson_obj_get(v,"pending"))) return 0;
    struct cubee_edit e;
    int rc = cubee_edit_begin(j,&e);
    if (rc) return rc;
    // 终态使用接单时预留的位置。
    // 不会因为其他命令占用了普通配额而再次扣除一份预算。
    yyjson_mut_val *item = yyjson_mut_arr_get(e.commands,(size_t)pos);
    // 单项错误和终态同时持久化。
    // 批量任务在最后一包事件确认前不能丢失原始清单。
    if (drop) yyjson_mut_obj_remove_key(item,"deletion");
    rc = cubee_result(&e,item,id,ok,code);
    if (!rc) rc = cubee_edit_commit(j,&e,false);
    yyjson_mut_doc_free(e.doc);
    return rc;
}

// cubee_mark_closed 新会话结束时记录其身份。最多保留最近 512 个。
// 恢复过程中多个请求可以指向同一会话，因此要查询已修改的副本。
static int cubee_mark_closed(struct cubee_edit *e, const char *session)
{
    size_t i, n;
    yyjson_mut_val *v;
    // 新的结束记录可能来自启动恢复或当前观看停止。
    // 重复标记不能挤掉另一个会话的保护窗口。
    yyjson_mut_arr_foreach(e->closed,i,n,v)
        if (yyjson_mut_equals_str(v,session)) return 0;
    // 数组以提交顺序排列，最早结束的会话首先退出窗口。
    // 移除节点的存储由本次工作区统一回收。
    if (yyjson_mut_arr_size(e->closed) == CUBEE_CLOSED_LIMIT)
        yyjson_mut_arr_remove_first(e->closed);
    return yyjson_mut_arr_add_strcpy(e->doc,e->closed,session) ? 0 : -ENOMEM;
}

// cubee_journal_end 在释放观看槽之前提交结束身份。
// 结束的观看不能被延迟的 startLive 消息重新打开。
int cubee_journal_end(struct cubee_journal *j, const char *session)
{
    if (!j || j->failed || !session || !*session || strlen(session) > 128) return -EINVAL;
    // 已经关闭的会话无需重复写闪存。
    // 开播和关播都在同一个控制线程内排序。
    if (cubee_session_closed(j,session)) return 0;
    struct cubee_edit e;
    int rc = cubee_edit_begin(j,&e);
    if (rc) return rc;
    // 只有落盘成功后上层才可以依赖会话屏障。
    // 写入失败时当前调用者仍须停止媒体。
    rc = cubee_mark_closed(&e,session);
    if (!rc) rc = cubee_edit_commit(j,&e,false);
    yyjson_mut_doc_free(e.doc);
    return rc;
}

// cubee_journal_recover 不能凭过去的签发信息重新连接。
// 一次事务把失去工作者的会话和所有等待终态的命令收口。
int cubee_journal_recover(struct cubee_journal *j)
{
    struct cubee_edit e;
    int rc = cubee_edit_begin(j,&e);
    if (rc) return rc;
    size_t i, n;
    yyjson_val *v;
    bool changed = false;
    // 遍历使用提交前的不可变命令表。
    // 所有写入进入副本，处理多个未完成操作时下标不变。
    yyjson_arr_foreach(cubee_section(j,"commands"),i,n,v) {
        bool pending = yyjson_is_true(yyjson_obj_get(v,"pending"));
        yyjson_val *ack = yyjson_obj_get(v,"ack");
        const char *session = cubee_text(v,"session",128);
        // 完成建轨的命令虽然不再等待回执，原媒体连接也已丢失。
        // 关闭会话不修改之前已完成的业务结果。
        if (cubee_view(v) && session && *session && !cubee_session_closed(j,session) &&
            (pending || yyjson_is_true(yyjson_obj_get(ack,"ok")))) {
            rc = cubee_mark_closed(&e,session);
            if (rc) break;
            changed = true;
        }
        // 只有等待终态的操作需要生成新的回执。
        // 完成时间使用本次恢复发生的时间。
        if (!pending) continue;
        // 原 ACK 排在终态之前，保留旧阶段的时间和发送顺序。
        rc = cubee_result(&e,yyjson_mut_arr_get(e.commands,i),cubee_text(v,"id",256),
                          false,"SESSION_ENDED");
        if (rc) break;
        changed = true;
    }
    // 没有待恢复命令时，启动只读日志。
    // 避免每次启动都执行无效的闪存更新。
    if (changed && !rc) rc = cubee_edit_commit(j,&e,false);
    yyjson_mut_doc_free(e.doc);
    return rc;
}

// cubee_journal_next 只交付最早一条回执，具体发送方式由调用方选择。
// 同一连接内的其他业务事件不能冒充这次发布的传输确认。
int cubee_journal_next(struct cubee_journal *j, char **wire, size_t *size)
{
    if (!j || j->failed || !wire || *wire || !size) return -EINVAL;
    // 允许一个等待传输确认的队头。
    // 立即再次调用不能重复占用 MQTT 的发送窗口。
    if (j->sending) return -EALREADY;
    yyjson_val *ack = yyjson_arr_get_first(cubee_section(j,"outbox"));
    if (!ack) return 0;
    // 超出原有 24 小时发送窗口时报告过期，不伪造新的业务时间。
    time_t now = time(NULL);
    uint64_t ts = yyjson_get_uint(yyjson_obj_get(ack,"ts"));
    if (now <= 0 || !ts || (uint64_t)now > ts + 86400) return -ETIMEDOUT;
    // 调用者持有独立的编码结果。后续日志事务不会使该引用失效。
    // 在途标记限制同一队头只有一次未结束的交付。
    *wire = yyjson_val_write(ack,0,size);
    if (!*wire) return -ENOMEM;
    j->sending = true;
    return 1;
}

// cubee_journal_confirm 仅在相应的 PUBACK 抵达后删除队头。
// 落盘前发生掉电可能重发，平台按原 reqId 和原结果幂等接收。
int cubee_journal_confirm(struct cubee_journal *j, const struct cubee_message *msg)
{
    // 此入口只接受 MQTT 模块确认过包号的出站事件。
    // 下行消息具有非零 packet，一律不能引发出队。
    if (!j || !j->sending || !msg || msg->packet || msg->topic != CUBEE_ACK) return -EPROTO;
    struct cubee_edit e;
    int rc = cubee_edit_begin(j,&e);
    if (rc) return rc;
    // 事务失败时仍保留发送标志。
    // 调用者必须收口这条异常连接，再重新加载或补发。
    rc = yyjson_mut_arr_remove_first(e.outbox) ? cubee_edit_commit(j,&e,false) : -EBADMSG;
    yyjson_mut_doc_free(e.doc);
    if (!rc) j->sending = false;
    return rc;
}

// cubee_journal_disconnect 清理仅对本次连接有效的在途标记。
// 新连接不能继承旧连接中的包号和等待期限。
void cubee_journal_disconnect(struct cubee_journal *j)
{
    if (j) j->sending = false;
}
