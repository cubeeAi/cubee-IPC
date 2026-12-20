// MQTT 发送只读取已冻结的消息副本。PUBACK 通过单独的进度文件持久化。
// 已回收媒体的未发消息继续保留，待确认后清理。
#include "report.h"

// 进度是十进制已发包数，不能跳出原文件的消息范围。
static int cubee_progress(struct cubee_directory *d, const char *id, unsigned count, unsigned *out)
{
    char path[80], *data;
    size_t n;
    // 本地进度以待发文件身份定位。
    // 即使业务 ID 相同，多页进度仍然分开。
    snprintf(path,sizeof(path),"%s.sent",id);
    int rc = cubee_read_file(d,path,16,&data,&n);
    // 没有进度意味着尚未确认任何一包。
    // 读取错误不能当作新任务。
    *out = 0;
    if (rc) return rc == -ENOENT ? 0 : rc;
    // 只接受无符号十进制文本。
    // 长度比对同时排除内嵌零字节。
    unsigned long v = strtoul(data,NULL,10);
    if (!n || strspn(data,"0123456789") != n || v > count) rc = -EBADMSG;
    else *out = (unsigned)v;
    free(data);
    return rc;
}

// 待发队列独立于录像容量。超出限制时拒绝新提交，不覆盖旧事实。
static int cubee_quota(struct cubee_directory *d, size_t size)
{
    // 统计未清理的待发文件，不统计索引和截图。
    // 字节预算从即将创建的文件开始累计。
    struct cubee_list l = {.suffix=".event"};
    int rc = cubee_list_files(d,&l);
    // 数量和总尺寸任一超限都停止提交。
    // 回收普通媒体不能扩大报告队列限制。
    if (!rc && l.size >= MAX_HISTORY) rc = -ENOSPC;
    for (size_t i = 0; !rc && i < l.size; ++i) {
        char name[64];
        snprintf(name,sizeof(name),"%s.event",l.ids[i]);
        struct cubee_file_stamp s;
        // 确认后发送方可并发移除已完成文件。
        // 不因这类正常竞争中断当前提交。
        rc = cubee_directory_stamp(d,name,&s);
        if (rc == -ENOENT) { rc = 0; continue; }
        // 先以剩余额度比对单个文件。
        // 累加不会因损坏的超大文件发生溢出。
        if (!rc && (s.size < 0 || (uint64_t)s.size > 67108864-size)) rc = -ENOSPC;
        if (!rc) size += (size_t)s.size;
    }
    free(l.ids);
    return rc;
}

// 同一 ID 已有状态时要求相同内容，防止断电重试覆盖原身份。
// 已完成的发送进度优先于根据历史录像重建的待发文件。
int cubee_outbox_save(struct cubee_directory *d, const char *id, const char *logical, const char *packets,
                       unsigned first, unsigned total)
{
    char name[80], *old = NULL;
    size_t old_n = 0, size = 0;
    // 生成待发信封前先计算本地包数。
    // 原始消息由索引冻结或事件合并生成。
    snprintf(name,sizeof(name),"%s.event",id);
    yyjson_doc *check = yyjson_read(packets,strlen(packets),0);
    if (!check) return -EBADMSG;
    unsigned count = yyjson_arr_size(yyjson_doc_get_root(check));
    yyjson_doc_free(check);
    // 每页超过十六包不能按既定进度格式提交。
    // 空包也不能生成占位任务。
    if (!count || count > 16) return -EFBIG;
    unsigned sent;
    // 失败恢复时复用卡上的已确认数量。
    // 若整页已发完则不重新发布。
    int rc = cubee_progress(d,id,count,&sent);
    if (rc || sent == count) return rc;
    yyjson_mut_val *v;
    yyjson_mut_doc *doc = cubee_json_object(&v);
    if (!doc) return -ENOMEM;
    // 兼容未提供首包偏移的单页文件。
    // 多页任务保留相同的全局总数。
    bool ok = (!first || NUM(doc,v,"first",first)) && (!total || NUM(doc,v,"total",total)) &&
        STR(doc,v,"recordingId",logical) && yyjson_mut_obj_add_val(doc,v,"packets",yyjson_mut_raw(doc,packets));
    char *data = ok ? yyjson_mut_write(doc,0,&size) : NULL;
    yyjson_mut_doc_free(doc);
    if (!data) return -ENOMEM;
    // 既有文件和新文件使用同一读取上限。
    // 避免比较半份正文后误判一致。
    rc = size > 262144 ? -EFBIG : cubee_read_file(d,name,262144,&old,&old_n);
    // 同名不同内容无法证明操作幂等。
    // 保留原文件和确认进度供检查。
    if (!rc && (size != old_n || memcmp(data,old,size))) rc = -EEXIST;
    if (rc == -ENOENT) {
        // 只有不存在的文件才占用新额度。
        // 写入期间拒绝覆盖同名任务。
        rc = cubee_quota(d,size);
        if (!rc) rc = cubee_save(d,name,data,size,false);
    }
    // 两份序列化内容互不借用内存。
    // 任何分支结束都释放已有分配。
    free(old);
    free(data);
    return rc;
}

// 合同只输出三位毫秒 UTC，回读时按相同规范校验真实日期和时间。
// 固定宽度允许比较字符串确定半开区间顺序。
static const char *cubee_date(yyjson_val *v, const char *name)
{
    // 时间字段必须为固定精度的字符串。
    // 额外时区后缀或长小数不符合本地格式。
    const char *s = cubee_text(v,name,24);
    if (!s || strlen(s) != 24 || s[19] != '.' || s[23] != 'Z' || strspn(s+20,"0123456789") != 3) return NULL;
    // 只接收精确的日期时间前缀。
    // 毫秒单独并入 UTC 微秒。
    struct tm tm = {0};
    if (strptime(s,"%Y-%m-%dT%H:%M:%S",&tm) != s+19) return NULL;
    char canonical[25];
    // 反向格式化确认日期具有真实日历含义。
    // 时间归一化不能把无效输入变为合法输出。
    int64_t at = (int64_t)timegm(&tm)*US+atoi(s+20)*1000;
    return !cubee_iso(canonical,at) && EQ(s,canonical) ? s : NULL;
}

// 不信任可更换卡上的原始 JSON，只放行固定事件、身份、时间和本地媒体来源。
static bool cubee_payload(yyjson_val *v, const char *logical, unsigned index, unsigned count)
{
    // 从逻辑身份和全局序号重算消息号。
    // 禁止将磁盘条目用于发送任意其他业务消息。
    char msg[64];
    snprintf(msg,sizeof(msg),"%s:p%u",logical,index);
    yyjson_val *p = GET(v,"params"), *marks = GET(p,"detections"), *media = GET(p,"media");
    // 事件与连续模式共享多数校验。
    // 仅事件允许完全没有媒体的首包。
    bool event = yyjson_equals_str(GET(p,"mode"),"events");
    const char *a = cubee_date(p,"startAt"), *b = cubee_date(p,"endAt");
    uint64_t ts = yyjson_get_uint(GET(v,"timestamp"));
    // 字段白名单限定通道、事件名和参数结构。
    // 消息时间必须在设备支持的有效年份内。
    if (!FIELDS(v,"eventId","eventType","messageId","timestamp","params") ||
        !yyjson_equals_str(GET(v,"eventId"),"recordingIndexed") || !yyjson_equals_str(GET(v,"eventType"),"info") ||
        !yyjson_equals_str(GET(v,"messageId"),msg) || ts < UTC_MIN/1000 || ts > UTC_MAX/1000 ||
        !FIELDS(p,"recordingId","channel","mode","startAt","endAt","partIndex","partCount","detections","media") ||
        !yyjson_equals_str(GET(p,"recordingId"),logical) || !yyjson_is_uint(GET(p,"channel")) ||
        yyjson_get_uint(GET(p,"channel")) || !yyjson_is_uint(GET(p,"partIndex")) ||
        yyjson_get_uint(GET(p,"partIndex")) != index || yyjson_get_uint(GET(p,"partCount")) != count ||
        (!event && !yyjson_equals_str(GET(p,"mode"),"continuous")) ||
        !a || !b || strcmp(a,b) > 0 || !yyjson_is_arr(media) || !yyjson_is_arr(marks) ||
        yyjson_arr_size(media) > 1 || yyjson_arr_size(marks) > 32) return false;
    size_t i,n;
    yyjson_val *m;
    // 每条检测都要位于当前逻辑事件区间。
    // 瞬时检测允许开始和结束相同。
    yyjson_arr_foreach(marks,i,n,m) {
        const char *id = cubee_text(m,"detectionId",64), *name = cubee_text(m,"target",7);
        const char *start = cubee_date(m,"startAt"), *end = cubee_date(m,"endAt");
        // 目标类型仅允许已知检测类别。
        // 未知标识即使能被 JSON 接受也不能转发。
        if (!FIELDS(m,"detectionId","target","behavior","startAt","endAt","ruleId") || !id ||
            !cubee_rule_valid(id) || !name || (!EQ(name,"person") && !EQ(name,"pet") && !EQ(name,"motion") && !EQ(name,"vehicle")) ||
            !start || !end || strcmp(start,a)<0 || strcmp(end,b)>0 || strcmp(start,end)>0) return false;
        // 行为与规则必须成对出现。
        // 纯移动没有空间位置，不能上报越线行为。
        if (GET(m,"behavior") || GET(m,"ruleId")) {
            const char *rule = cubee_text(m,"ruleId",64), *behavior = cubee_text(m,"behavior",19);
            if (!rule || !cubee_rule_valid(rule) || !behavior || EQ(name,"motion") ||
                (!EQ(behavior,"lineCrossing") && !EQ(behavior,"regionIntrusion"))) return false;
        }
    }
    // 没有媒体范围的包必须带有检测事实。
    // 多包后续页可能只剩检测。
    if (!yyjson_arr_size(media)) return yyjson_arr_size(marks) && (event || index);
    yyjson_val *src = yyjson_arr_get_first(media), *ranges = GET(src,"ranges");
    char codec[5] = "", volume[9] = "";
    // 录像来源只允许当前设备的本地 SD 存储。
    // 可选编码与卷号仍须满足既有枚举和格式。
    if (!FIELDS(src,"source","storageId","volumeId","videoCodec","ranges") ||
        !yyjson_equals_str(GET(src,"source"),"local") || !yyjson_equals_str(GET(src,"storageId"),"sd0") ||
        !OPT(src,"videoCodec",codec) || !OPT(src,"volumeId",volume) ||
        (*codec && !EQ(codec,"h264") && !EQ(codec,"h265")) || (*volume && !cubee_volume_valid(volume)) ||
        !yyjson_arr_size(ranges) || yyjson_arr_size(ranges)>32) return false;
    // 各段按开始时间有序，结束必须严格晚于开始。
    // 下一段不能倒退到前一段内部。
    yyjson_arr_foreach(ranges,i,n,m) {
        const char *start = cubee_date(m,"startAt"), *end = cubee_date(m,"endAt");
        if (!FIELDS(m,"startAt","endAt") || !start || !end || strcmp(start,a)<0 ||
            strcmp(end,b)>0 || strcmp(start,end)>=0) return false;
        a = end;
    }
    return true;
}

// 读取一个待发文件，只输出一份消息。未收到平台确认前进度不变。
// 已发完的消息文件可以清理，索引仍在时须保留发送进度避免重建。
static int cubee_next_packet(struct cubee_directory *d, const char *id, unsigned *part, char **json,
                             unsigned mark, const char *active)
{
    char path[80], logical[37], *data;
    size_t size;
    // 单个待发文件限制在固定大小内。
    // 解析后立即归还原始读取缓冲。
    snprintf(path,sizeof(path),"%s.event",id);
    int rc = cubee_read_file(d,path,262144,&data,&size);
    if (rc) return rc;
    yyjson_doc *doc = yyjson_read(data,size,0);
    free(data);
    if (!doc) return -EBADMSG;
    yyjson_val *v = yyjson_doc_get_root(doc), *packets = GET(v,"packets");
    // count 是本文件的实际包数。
    // 全局偏移和总数仅用于重新核对业务序号。
    unsigned first = 0, count = yyjson_arr_size(packets), total = count, sent = 0;
    // 校验页边界，禁止伪造中间短页跳过后续消息。
    // 逻辑命名的文件必须与信封身份相符。
    if (!FIELDS(v,"recordingId","first","total","packets") || !TEXT(v,"recordingId",logical) ||
        !cubee_logical(logical) || (cubee_logical(id) && !EQ(id,logical)) || !count || count > 16 ||
        !cubee_unsigned(v,"first",262144,&first,true) || !cubee_unsigned(v,"total",262144,&total,true) ||
        first%16 || first+count > total || (first+count != total && count != 16)) rc = -EBADMSG;
    // 文件名可以是物理成员，需另按逻辑事件身份检查是否已完成。
    // 标记改名前发布的分包不得被提前取走。
    if (!rc && active && EQ(logical,active)) rc = -ENOENT;
    if (!rc) rc = cubee_progress(d,id,count,&sent);
    // 确认只推进一个本地序号。
    // 重发已确认的序号没有副作用。
    if (!rc && mark) {
        if (mark > count || mark > sent+1) rc = -EINVAL;
        else if (mark > sent) {
            char value[12];
            // 进度独立落盘后才对调用方返回成功。
            // 不改写已经冻结的消息。
            int n = snprintf(value,sizeof(value),"%u",mark);
            snprintf(path,sizeof(path),"%s.sent",id);
            rc = cubee_save(d,path,value,(size_t)n,true);
        }
    } else if (!rc && sent == count) {
        // 清理发生在下一轮取件。
        // 最后的确认已经先于文件删除落盘。
        rc = cubee_unlink(d,path);
        if (!rc) rc = cubee_directory_sync(d);
        // 在可重建的索引存在时必须保留确认记录。
        // 已被回收的媒体则一并清理进度，避免长期积累。
        if (!rc) {
            struct cubee_file_stamp stamp;
            snprintf(path,sizeof(path),"%s.idx",id);
            // 同时检查普通成员和活动事件退役成员。
            // 两者都不存在才可移除进度。
            int index = cubee_directory_stamp(d,path,&stamp);
            snprintf(path,sizeof(path),"%s.event-facts",id);
            int facts = cubee_directory_stamp(d,path,&stamp);
            if (index == -ENOENT && facts == -ENOENT) {
                snprintf(path,sizeof(path),"%s.sent",id);
                rc = cubee_unlink(d,path);
                if (!rc) rc = cubee_directory_sync(d);
            } else if (index && index != -ENOENT) rc = index;
            else if (facts && facts != -ENOENT) rc = facts;
        }
        // 当前文件不再有待发包。
        // 调用者可继续枚举剩余文件。
        if (!rc) rc = -ENOENT;
    } else if (!rc) {
        // 只返回首个未确认的包。
        // 重试不会生成新的时间戳或消息号。
        yyjson_val *packet = yyjson_arr_get(packets,sent);
        if (!cubee_payload(packet,logical,first+sent,total)) rc = -EBADMSG;
        else {
            // 输出复制为独立字符串。
            // 超出单次平台投递上限时拒绝移交。
            *json = yyjson_val_write(packet,0,&size);
            if (!*json || size > 16384) { free(*json); *json = NULL; rc = -EFBIG; }
            else *part = sent+1;
        }
    }
    yyjson_doc_free(doc);
    return rc;
}

// 只交付已完结事件。发送线程按当前卡重新打开目录，避免长期固定旧挂载。
int cubee_recording_report(const struct cubee_storage_options *o, char file_id[65], unsigned *part, char **json)
{
    if (!file_id || !part || !json) return -EINVAL;
    struct cubee_directory dir;
    int rc = cubee_storage_open(o,false,&dir);
    if (rc) return rc;
    // 活动事件的业务身份和物理文件名可能不同。
    // 枚举前取得当前活动标记。
    struct cubee_list l = {.suffix=".event"};
    char active[37];
    rc = cubee_marker(&dir,"active-event",active);
    if (!rc) rc = cubee_list_files(&dir,&l);
    if (!rc) {
        // 从空队列状态开始。
        // 校验失败与正常的空队列使用不同错误码。
        rc = -ENOENT;
        for (size_t i = 0; i < l.size && rc == -ENOENT; ++i) {
            if (EQ(l.ids[i],active)) continue;
            rc = cubee_next_packet(&dir,l.ids[i],part,json,0,active);
            if (!rc) strcpy(file_id,l.ids[i]);
        }
    }
    // 只有文件身份和完整消息传给调用者。
    // 目录释放失败时回收已经创建的正文。
    free(l.ids);
    int closed = cubee_directory_close(&dir);
    if (!rc && closed) { free(*json); *json = NULL; rc = closed; }
    return rc;
}

// 确认幂等且不得跳包，调用方必须以报告实际收到 PUBACK 为准。
int cubee_recording_report_mark(const struct cubee_storage_options *o, const char *id, unsigned part)
{
    // 进度使用本地一基序号。
    // 调用方不能传入任意后缀或目录名。
    if ((!cubee_logical(id) && !cubee_physical(id)) || !part || part > 16) return -EINVAL;
    struct cubee_directory dir;
    int rc = cubee_storage_open(o,false,&dir);
    if (rc) return rc;
    // 重复确认时文件可能已经清理。
    // 缺失不应重新建立进度或消息。
    rc = cubee_next_packet(&dir,id,NULL,NULL,part,NULL);
    int closed = cubee_directory_close(&dir);
    return rc && rc != -ENOENT ? rc : closed;
}
