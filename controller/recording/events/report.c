// 冻结 recordingIndexed 事件。保存消息时同时保存初次时间戳，重发不产生新身份。
#include "report.h"

// 时间轴统一使用 UTC 毫秒，保留三位小数并固定 Z 后缀。
int cubee_iso(char out[25], int64_t us)
{
    // 媒体起止使用 UTC 微秒。
    // 协议格式只保留毫秒，转换前限制到可表示年份。
    if (us < UTC_MIN || us > UTC_MAX) return -EINVAL;
    time_t sec = us/US;
    struct tm tm;
    // 多线程报告和写者可并行转换时间。
    // 使用调用者独占的日历结构避免共享静态缓冲。
    if (!gmtime_r(&sec,&tm) || strftime(out,20,"%Y-%m-%dT%H:%M:%S",&tm) != 19) return -EINVAL;
    return snprintf(out+19,6,".%03uZ",(unsigned)(us/1000%1000)) == 5 ? 0 : -EINVAL;
}

// 检测统一转为 UTC 微秒；跨段的同一检测只扩大时间区间。
static int cubee_merge_mark(struct cubee_facts *f, const struct cubee_mark *m, int64_t origin)
{
    // 事件跨文件采用身份游标。
    // 前页已完成的检测即使再次出现也不重复输出。
    if (f->event && strcmp(m->id,f->after) <= 0) return 0;
    unsigned position = f->marks;
    // 连续录像保持原数组次序。
    // 事件按稳定身份排序后便于分批合并。
    for (unsigned j = 0; j < f->marks; ++j) {
        if (f->event && strcmp(m->id,f->mark[j].id) < 0) { position = j; break; }
        struct cubee_mark *a = &f->mark[j];
        if (!EQ(a->id,m->id)) continue;
        // 同一个身份的类别和规则不可改变。
        // 冲突视为介质内容异常。
        if (!EQ(a->target,m->target) || !EQ(a->rule,m->rule) || !EQ(a->behavior,m->behavior)) return -EBADMSG;
        // 物理段起点不同，比较前先换算到共同的 UTC 时钟。
        // 合并始终扩展最早和最晚真实观察。
        if (a->first > m->first+origin) a->first = m->first+origin;
        if (a->last < m->last+origin) a->last = m->last+origin;
        return 0;
    }
    // 事件跨文件时 ID 顺序与时间顺序可能不同。
    // 只保留游标之后最小的 512 个身份，后续页再从正式索引提取。
    if (f->marks == MAX_PARTS) {
        // 连续录像不能在单个索引内任意翻页。
        // 事件截断时保留下一页标记。
        if (!f->event) return -E2BIG;
        f->more = true;
        if (position == MAX_PARTS) return 0;
        --f->marks;
    }
    // 插入位置由上一轮查找确定。
    // 已满时先腾出末位，避免移动越界。
    memmove(f->mark+position+1,f->mark+position,(f->marks-position)*sizeof(*f->mark));
    ++f->marks;
    struct cubee_mark *added = &f->mark[position];
    // 将检测身份与行为字段按值复制。
    // 索引释放后仍可生成消息。
    *added = *m;
    added->first += origin;
    added->last += origin;
    return 0;
}

// 合并可见媒体区间，已循环覆盖的事件文件不再贡献可见区间。
// precise 用于验证历史版本中未合并亚毫秒舍入的冻结报告。
int cubee_facts_add(struct cubee_facts *f, const struct cubee_index *x, bool retired, bool precise)
{
    // 聚合首个成员时固定逻辑身份。
    // 不同事件之间不能混合检测事实。
    if (!*f->id) strcpy(f->id,x->logical);
    if (!EQ(f->id,x->logical)) return -EBADMSG;
    // 逻辑边界覆盖触发与全部历史成员。
    // 即便视频已回收也保留原始事件跨度。
    if (!f->start || f->start > x->start) f->start = x->start;
    if (f->end < x->end) f->end = x->end;
    if (x->count) {
        // 大于舍入精度的倒退会破坏区间顺序。
        // 只有实际媒体成员参与此检查。
        if (f->previous-x->start >= 1000) return -EBADMSG;
        f->previous = x->end;
        // 同一次上报不能混用编码格式。
        // 首个成员决定后续可接受的媒体元数据。
        if (!*f->codec) {
            strcpy(f->codec,x->codec);
            strcpy(f->volume,x->volume);
        } else if (!EQ(f->codec,*x->codec ? x->codec : "h264")) return -ENOTSUP;
        // 成员卷号不一致时省略本地卷声明。
        // 不能声称全部片段来自某一确定卡。
        if (!EQ(f->volume,x->volume)) f->volume[0] = 0;
    }
    // 只从仍可见的媒体建立时间范围。
    // 保留物理段内部的实际断流。
    for (unsigned i = 0; !retired && i < x->count; ++i) {
        int64_t a = x->start+x->parts[i].start, b = x->start+x->parts[i].end;
        // 更新全部区间的累计上界，只有本页区间占用输出槽位。
        // 覆盖被拆到下一页时仍按上一页尾点判定亚毫秒舍入。
        bool merge = f->range_seen && (precise ? a <= f->range_end : cubee_contiguous(f->range_end,a));
        // 新范围推进全局计数，之前的页面不重复输出。
        // 每页独立限制范围数量。
        if (!merge) {
            ++f->range_seen;
            if (f->range_seen > f->offset) {
                if (f->ranges < MAX_PARTS) f->span[f->ranges++] = (struct cubee_recording_range){a,b};
                else f->more = true;
            }
        // 连续延伸时只更新已选中范围的末端。
        // 后续页不能覆盖本页的最后一条。
        } else if (f->ranges && f->range_seen <= f->offset+MAX_PARTS && b > f->range_end) {
            f->span[f->ranges-1].end_us = b;
        }
        if (b > f->range_end) f->range_end = b;
    }
    // 退役段仍需合并有效检测。
    // 跨成员相同身份只保留一条。
    for (unsigned i = 0; i < x->marks; ++i) {
        int rc = cubee_merge_mark(f,&x->mark[i],x->start);
        if (rc) return rc;
    }
    return 0;
}

// 只写正式合同字段。保持原有顺序，允许逐字节复核冻结消息。
// 开始和结束时间使用相同格式。
// 任意时间转换失败时拒绝整个对象。
static bool cubee_times(yyjson_mut_doc *d, yyjson_mut_val *v, int64_t a, int64_t b)
{
    char lo[25], hi[25];
    return v && !cubee_iso(lo,a) && !cubee_iso(hi,b) && STR(d,v,"startAt",lo) && STR(d,v,"endAt",hi);
}

// 每个 part 的检测和区间各最多 32 项，空集合始终编码成数组。
// 检测数较多时允许后面的包没有媒体，不能重复发送第一页的媒体区间。
static bool cubee_packet(yyjson_mut_doc *d, yyjson_mut_val *v, const struct cubee_facts *f,
                          unsigned part, unsigned count, unsigned page)
{
    // 消息身份由逻辑录像号和全局包号构成。
    // 重建后可用于平台去重。
    char message[64];
    snprintf(message,sizeof(message),"%s:p%u",f->id,part);
    yyjson_mut_val *p, *marks, *media;
    // 只发布现有录像索引事件。
    // 每个分包都携带完整的逻辑区间和总包数。
    if (!v || !STR(d,v,"eventId","recordingIndexed") || !STR(d,v,"messageId",message) ||
        !STR(d,v,"eventType","info") || !NUM(d,v,"timestamp",f->stamp) || !(p = OBJECT(d,v,"params")) ||
        !STR(d,p,"recordingId",f->id) || !NUM(d,p,"channel",0) || !STR(d,p,"mode",f->event ? "events" : "continuous") ||
        !cubee_times(d,p,f->start,f->end) || !NUM(d,p,"partIndex",part) || !NUM(d,p,"partCount",count) ||
        !(marks = ARRAY(d,p,"detections")) || !(media = ARRAY(d,p,"media"))) return false;
    // 包内分别容纳三十二条检测和三十二段覆盖。
    // 分页偏移只用于本次聚合出的列表。
    unsigned lo = page*32, hi = lo+32;
    for (unsigned i = lo; i < hi && i < f->marks; ++i) {
        const struct cubee_mark *m = &f->mark[i];
        yyjson_mut_val *a = PUSH(d,marks);
        // 普通目标不额外生成空规则。
        // 安装行为保留原始规则身份。
        if (!a || !STR(d,a,"detectionId",m->id) || !STR(d,a,"target",m->target) ||
            (*m->behavior && !STR(d,a,"behavior",m->behavior)) || !cubee_times(d,a,m->first,m->last) ||
            (*m->rule && !STR(d,a,"ruleId",m->rule))) return false;
    }
    // 当页没有可播放时间时保留空媒体数组。
    // 避免把退役段描述成可回放录像。
    if (lo < f->ranges) {
        yyjson_mut_val *a = PUSH(d,media), *ranges;
        // 来源固定为本地卡，卷号及编码存在时才输出。
        // 每个范围单独进行时间换算。
        if (!a || !STR(d,a,"source","local") || !STR(d,a,"storageId","sd0") ||
            (*f->volume && !STR(d,a,"volumeId",f->volume)) || (*f->codec && !STR(d,a,"videoCodec",f->codec)) ||
            !(ranges = ARRAY(d,a,"ranges"))) return false;
        for (unsigned i = lo; i < hi && i < f->ranges; ++i)
            if (!cubee_times(d,PUSH(d,ranges),f->span[i].start_us,f->span[i].end_us)) return false;
    }
    return true;
}

// 冻结数组由调用者持有，写入索引和独立待发文件时共用。
static int cubee_packets(const struct cubee_facts *f, char **out, unsigned total)
{
    // 两种列表可以并行装入同一分包。
    // 较长列表决定实际需要的消息数。
    unsigned count = ((f->ranges > f->marks ? f->ranges : f->marks)+31)/32;
    if (!count || !cubee_logical(f->id) || f->stamp < UTC_MIN/1000 || f->stamp > UTC_MAX/1000) return -EINVAL;
    // 一份文档同时拥有数组和内部节点。
    // 构造失败统一释放，不交付不完整的页。
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    if (!d) return -ENOMEM;
    yyjson_mut_val *root = yyjson_mut_arr(d);
    yyjson_mut_doc_set_root(d,root);
    int rc = root ? 0 : -ENOMEM;
    // 本地页内序号与跨页全局序号分开处理。
    // 完整总数由多页事件预先计算。
    for (unsigned i = 0; !rc && i < count; ++i) {
        yyjson_mut_val *v = PUSH(d,root);
        if (!cubee_packet(d,v,f,f->offset/32+i,total ? total : count,i)) { rc = -ENOMEM; break; }
        // 按最终序列化字节判断平台上限。
        // 不能仅依靠元素个数估算长度。
        size_t size = 0;
        char *raw = yyjson_mut_val_write(v,0,&size);
        if (!raw || size > 16384) rc = -EFBIG;
        free(raw);
    }
    // 仅全部消息通过大小限制后生成持久化数组。
    // 返回字符串由上层释放。
    if (!rc && !(*out = yyjson_mut_write(d,0,NULL))) rc = -ENOMEM;
    yyjson_mut_doc_free(d);
    return rc;
}

// 连续录像单段冻结，不依赖其他文件在检查时仍然存在。
static int cubee_rebuild(const struct cubee_index *x, bool precise, char **out)
{
    // 临时事实包含固定容量的标记和范围。
    // 按需分配，避免消耗有限线程栈。
    struct cubee_facts *f = calloc(1,sizeof(*f));
    if (!f) return -ENOMEM;
    f->stamp = x->reported;
    // 验证和首次生成都走同一份聚合逻辑。
    // 单个连续文件无需预先统计全局页数。
    int rc = cubee_facts_add(f,x,false,precise);
    if (!rc) rc = cubee_packets(f,out,0);
    free(f);
    return rc;
}

// 旧文件使用过两种舍入约定，分别按原有规则复核事实。
// 不接受卡上伪造的事件名称、时间戳或检测结果。
int cubee_report_validate(const struct cubee_index *x)
{
    // 旧索引允许没有报告字段。
    // 存在报告时间却没有正文时不能继续恢复。
    if (!x->reports) return x->reported ? -EBADMSG : 0;
    if (!x->complete || !x->count) return -EBADMSG;
    // 先尝试当前区间舍入规则，再验证兼容的旧计算方式。
    // 两种都必须与冻结正文一致。
    for (int i = 0; i < 2; ++i) {
        char *expected = NULL;
        int rc = cubee_rebuild(x,i == 1,&expected);
        // 比较完整序列化结果，不能只验证摘要字段或消息号。
        // 读者不持有重建副本。
        bool ok = !rc && EQ(expected,x->reports);
        free(expected);
        if (ok) return 0;
    }
    return -EBADMSG;
}

// 发布前生成稳定时间和内容。恢复期间保留已经冻结的旧值。
int cubee_freeze_reports(struct cubee_index *x)
{
    // 已有报告沿用原始身份和时间。
    // 事件段等待逻辑结束再统一生成。
    if (x->reports || !*x->logical || EQ(x->mode,"events")) return 0;
    x->reported = cubee_record_now()/1000;
    return cubee_rebuild(x,false,&x->reports);
}

// 已完成连续段的待发消息使用物理 ID 标识。
// 恢复和正常提交共用独立待发文件。
// 没有冻结报告的成员不单独发包。
int cubee_publish_report(struct cubee_directory *d, const struct cubee_index *x)
{
    return x->reports ? cubee_outbox_save(d,x->id,x->logical,x->reports,0,0) : 0;
}

// 跨段的检测按身份排序，扫描顺序不能改变报告包内容。
// 按检测标识进行稳定的字典排序。
// 输入均为完整、已校验的标识字符串。
static int cubee_compare_mark(const void *a, const void *b)
{
    return strcmp(((const struct cubee_mark *)a)->id,((const struct cubee_mark *)b)->id);
}

// 事件使用逻辑结束时间作为时间戳，重启重建时仍得到同一正文。
int cubee_event_publish(struct cubee_directory *d, struct cubee_facts *f, const char *file_id, unsigned total)
{
    f->event = true;
    f->stamp = f->end/1000;
    qsort(f->mark,f->marks,sizeof(*f->mark),cubee_compare_mark);
    // 发布接口只借用聚合结果。
    // 保存后立即释放本页消息副本。
    char *packets = NULL;
    int rc = cubee_packets(f,&packets,total);
    if (!rc) rc = cubee_outbox_save(d,file_id,f->id,packets,f->offset/32,total > 16 ? total : 0);
    free(packets);
    return rc;
}
