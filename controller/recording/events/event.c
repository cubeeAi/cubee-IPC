// 首次有效命中先提交活动标记。即使第一帧尚未可写，重启后仍可还原触发事实。
// 事件的逻辑结束与物理分片的文件轮转分开处理。
#include "runner.h"

// 旧版活动标记首行是业务身份，换行后为首个触发时钟和检测证据。
// 标记中的时间相对于首次触发，允许瞬时命中的起止相同。
static int cubee_save_trigger(struct cubee_recorder *r)
{
    // 触发事实由写者窗口独占。
    // 此处没有可播放媒体，不需要分片列表。
    struct cubee_index *x = r->w.facts;
    yyjson_mut_val *v, *marks = NULL;
    yyjson_mut_doc *d = cubee_json_object(&v);
    if (!d) return -ENOMEM;
    // 同时持久化采集时间和对应墙钟。
    // 重启后无法依赖新编码器重新换算时间。
    bool ok = NUM(d,v,"pts",x->capture) && NUM(d,v,"utcUs",x->start) && NUM(d,v,"elapsedUs",r->w.elapsed);
    // 空数组沿用旧版省略写法。
    // 数组内容按采集时的身份保存。
    if (x->marks) ok = ok && (marks = ARRAY(d,v,"marks"));
    for (unsigned i = 0; ok && i < x->marks; ++i) {
        struct cubee_mark *m = &x->mark[i];
        // 目标类型是必需字段。
        // 行为或规则不存在时不生成空字符串。
        yyjson_mut_val *item = PUSH(d,marks);
        ok = item && STR(d,item,"id",m->id) && STR(d,item,"target",m->target) &&
            (!*m->behavior || STR(d,item,"behavior",m->behavior)) && (!*m->rule || STR(d,item,"rule",m->rule)) &&
            NUM(d,item,"firstUs",m->first) && NUM(d,item,"lastUs",m->last);
    }
    size_t n = 0;
    // 转换完成后文档可以独立释放。
    // 失败时保留原有活动标记。
    char *data = ok ? yyjson_mut_write(d,0,&n) : NULL;
    yyjson_mut_doc_free(d);
    if (!data) return -ENOMEM;
    // 固定长度身份和单个换行构成兼容前缀。
    // 文件不包含字符串结束符。
    char *payload = malloc(n+37);
    if (!payload) { free(data); return -ENOMEM; }
    memcpy(payload,x->logical,36);
    payload[36] = '\n';
    memcpy(payload+37,data,n);
    free(data);
    // 先写临时文件再发布，确保读者看到完整证据。
    // 首次触发时即要求落盘。
    int rc = cubee_save(&r->dir,"active-event",payload,n+37,true);
    free(payload);
    return rc;
}

// 持有首次触发锚点，后续命中只延伸当前窗口，不能借时钟回拨扩大范围。
int cubee_store_trigger(struct cubee_recorder *r, uint64_t pts, int64_t utc)
{
    // 这里只接受已经换算到可信 UTC 范围的命中。
    // 零采集时间不能充当事件起点。
    if (!pts || utc < UTC_MIN || utc > UTC_MAX) return -EINVAL;
    // 连续命中复用首个身份。
    // 随机值消除设备回拨或重启产生的同名风险。
    if (!r->w.facts) {
        r->w.facts = calloc(1,sizeof(*r->w.facts));
        if (!r->w.facts) return -ENOMEM;
        struct cubee_index *x = r->w.facts;
        strcpy(x->logical,"rec-");
        int rc = cubee_random_hex(x->logical+4,16);
        if (rc) return rc;
        // 采集起点不受预录 GOP 的提前量影响。
        // 展示时间和命中时刻可分别计算。
        x->capture = r->w.trigger = pts;
        x->start = utc;
    }
    struct cubee_index *x = r->w.facts;
    // 在无符号相减前排除回拨。
    // 向前跨度以剩余可表示 UTC 时间为上限。
    if (pts < x->capture || pts-x->capture > (uint64_t)(UTC_MAX-x->start)) return -ERANGE;
    r->w.elapsed = pts-x->capture;
    x->end = x->start+r->w.elapsed;
    // 将首次触发后已知的检测更新并入活动标记。
    // 收集时不封闭仍在延伸的命中区间。
    cubee_timeline_collect(r,x,false);
    return cubee_save_trigger(r);
}

// 兼容早期只写单行身份的标记。新标记要求完整时间和受限检测数组。
int cubee_store_recover_trigger(struct cubee_recorder *r)
{
    char id[37];
    // 恢复入口只处理身份已验证的活动事件。
    // 没有标记视为无需恢复。
    int rc = cubee_marker(&r->dir,"active-event",id);
    if (rc || !*id) return rc;
    // 临时对象直接交给窗口统一管理。
    // 即使解析失败也由写者退出时释放。
    struct cubee_index *x = r->w.facts = calloc(1,sizeof(*x));
    if (!x) return -ENOMEM;
    strcpy(x->logical,id);
    char *data;
    size_t n;
    // 文档沿用正式索引的大小限制。
    // 额外预算只用于前缀。
    rc = cubee_read_file(&r->dir,"active-event",MAX_INDEX+37,&data,&n);
    if (rc) return rc;
    // 旧文件没有后续事实。
    // 媒体成员仍可提供事件信息。
    if (n == 36) { free(data); return 0; }
    // 跳过已经验证的单行标识。
    // 只从第二行恢复数值和检测。
    yyjson_doc *d = yyjson_read(data+37,n-37,0);
    free(data);
    if (!d) return -EBADMSG;
    yyjson_val *v = yyjson_doc_get_root(d), *marks = GET(v,"marks"), *a;
    uint64_t utc = 0;
    // 时间跨度不能让最终 UTC 超界。
    // 数组长度先验收，防止写出固定缓冲边界。
    if (!FIELDS(v,"pts","utcUs","elapsedUs","marks") || !cubee_uint(v,"pts",INT64_MAX,&x->capture,false) ||
        !x->capture || !cubee_uint(v,"utcUs",UTC_MAX,&utc,false) || utc < UTC_MIN ||
        !cubee_uint(v,"elapsedUs",UTC_MAX-utc,&r->w.elapsed,false) ||
        (marks && (!yyjson_is_arr(marks) || yyjson_arr_size(marks)>512))) rc = -EBADMSG;
    x->start = utc;
    x->end = utc+r->w.elapsed;
    size_t i, count;
    // 每个记录都使用同一触发起点。
    // 检测区间必须完整位于已知的经过时间内。
    if (!rc) yyjson_arr_foreach(marks,i,count,a) {
        struct cubee_mark *m = &x->mark[i];
        if (!FIELDS(a,"id","target","behavior","rule","firstUs","lastUs") || !TEXT(a,"id",m->id) ||
            !cubee_rule_valid(m->id) || !TEXT(a,"target",m->target) || !OPT(a,"behavior",m->behavior) ||
            !OPT(a,"rule",m->rule) || !cubee_uint(a,"firstUs",r->w.elapsed,&m->first,false) ||
            !cubee_uint(a,"lastUs",r->w.elapsed,&m->last,false) || m->last < m->first) { rc = -EBADMSG; break; }
        ++x->marks;
    }
    yyjson_doc_free(d);
    return rc;
}

// 退役索引只能是至少含一个 GOP 的已完成事件成员。
// 对应视频可能已被覆盖，所以它仅能贡献检测和外部时间边界。
// 退役文件只允许按物理 ID 读取。
// 返回尺寸用于重建配额占用。
static int cubee_retired_index(struct cubee_directory *d, const char *id,
                                struct cubee_index **out, size_t *size)
{
    char path[64], *data;
    // 即使只恢复检测证据也必须限制读取长度。
    // 磁盘内容仍按索引结构校验。
    snprintf(path,sizeof(path),"%s.event-facts",id);
    int rc = cubee_read_file(d,path,MAX_INDEX,&data,size);
    if (rc) return rc;
    rc = cubee_index_decode(data,*size,id,out);
    free(data);
    if (!rc && (!(*out)->complete || !(*out)->count || !EQ((*out)->mode,"events"))) rc = -EBADMSG;
    return rc;
}

// 结束标记已经持久化后才允许删除检测历史。
// 若相关消息还在待发目录，则继续保留已经确认的包数。
// 正式报告完成后才移除退役证据。
// 连续失败时允许重新执行清理。
static int cubee_forget_retired(struct cubee_directory *d, const char *id)
{
    char path[64];
    struct cubee_file_stamp stamp;
    snprintf(path,sizeof(path),"%s.event",id);
    int rc = cubee_directory_stamp(d,path,&stamp);
    if (rc == -ENOENT) {
        snprintf(path,sizeof(path),"%s.sent",id);
        rc = cubee_unlink(d,path);
    }
    snprintf(path,sizeof(path),"%s.event-facts",id);
    return rc ? rc : cubee_unlink(d,path);
}

// 崩溃有两个可恢复位置。活动事件只收回媒体，刚完成的事件只清理退役索引。
// 不属于这两个身份的文件保留原状并返回错误，等待介质检查。
int cubee_retired_recover(struct cubee_recorder *r)
{
    // 按专用后缀枚举，忽略正式回放成员。
    // 一次性取得有序的物理身份。
    struct cubee_list l = {.suffix=".event-facts"};
    char last[37];
    int rc = cubee_list_files(&r->dir,&l);
    // 只有存在退役文件才需要最后完成的事件身份。
    // 无关目录项不能迫使正常开机失败。
    if (!rc && l.size) rc = cubee_marker(&r->dir,"last-event",last);
    for (size_t i = 0; !rc && i < l.size; ++i) {
        struct cubee_index *x = NULL;
        size_t size = 0;
        rc = cubee_retired_index(&r->dir,l.ids[i],&x,&size);
        // 掉电可能发生在索引退役和媒体清理之间。
        // 同一活动事件仍需要这个索引参与最终聚合。
        if (!rc && r->w.facts && EQ(r->w.facts->logical,x->logical)) {
            // 数量与字节预算同时生效。
            // 损坏介质不能无限占用工作集。
            if (r->retired == MAX_HISTORY || size > 67108864-r->retired_bytes) rc = -ENOSPC;
            else {
                // 退役尺寸仍计入本次卷的使用量。
                // 媒体清理完成前不可将这些字节再次分配。
                r->retired_bytes += size;
                ++r->retired;
                r->used += size;
                rc = cubee_store_cleanup(&r->dir,x->id,true);
            }
        } else if (!rc && EQ(last,x->logical)) rc = cubee_forget_retired(&r->dir,x->id);
        else if (!rc) rc = -EBADMSG;
        cubee_index_free(x);
    }
    // 目录同步是本批清理的持久化边界。
    // 失败时保留错误供下一轮恢复。
    if (!rc && l.size) rc = cubee_directory_sync(&r->dir);
    free(l.ids);
    return rc;
}

// 每轮只聚合一页事件证据。先读退役成员，再读仍在介质上的成员。
// 最多一个完整索引和一页报告同时驻留，持续时间不影响工作内存上限。
static int cubee_event_page(struct cubee_recorder *r, struct cubee_facts *f, struct cubee_list *members,
                             size_t retired, unsigned offset, const char *after)
{
    // 翻页时只保留调用者给出的游标。
    // 每页都重新形成完整外部时间边界。
    memset(f,0,sizeof(*f));
    f->event = true;
    f->offset = offset;
    strcpy(f->after,after);
    // 触发证据独立于是否写成首个 GOP。
    // 缺少视频时仍可发送有效检测。
    int rc = cubee_facts_add(f,r->w.facts,true,false);
    for (size_t i = 0; !rc && i < members->size; ++i) {
        struct cubee_index *x = NULL;
        size_t size = 0;
        // 退役段贡献检测区间。
        // 正式索引额外提供仍可回放的时间范围。
        if (i < retired) rc = cubee_retired_index(&r->dir,members->ids[i],&x,&size);
        else rc = cubee_index_read(&r->dir,members->ids[i],&x);
        // 不接受连续录像或未提交成员混入事件。
        // 损坏时停止生成这一页。
        if (!rc && (!EQ(x->mode,"events") || !x->complete)) rc = -EBADMSG;
        if (!rc) rc = cubee_facts_add(f,x,i < retired,false);
        // 聚合函数只保留复制后的时间和身份。
        // 下一成员装载前即可释放本次索引。
        cubee_index_free(x);
    }
    return rc;
}

// 仅在跨文件时预先统计消息总包数，单个待发文件直接复用首轮结果。
// 文件名优先取末尾成员身份，额外触发事实产生的文件使用逻辑 ID。
// 无论循环回收多少媒体，初次生成与断电重建的消息序号都应相同。
static int cubee_event_batches(struct cubee_recorder *r, struct cubee_list *members, size_t retired)
{
    // 页工作区放在堆上，避免占用设备线程栈。
    // 所有分页轮次复用同一块空间。
    struct cubee_facts *f = calloc(1,sizeof(*f));
    if (!f) return -ENOMEM;
    unsigned total = 0, files = 0;
    int rc = 0;
    char after[65] = "";
    do {
        rc = cubee_event_page(r,f,members,retired,files*MAX_PARTS,after);
        if (rc) break;
        // 检测和可播放区间可以共用一个包。
        // 按两者中较长的列表估算总数。
        unsigned rows = f->marks > f->ranges ? f->marks : f->ranges;
        if (!rows) break;
        total += (rows+31)/32;
        // 可用文件名受物理成员数约束。
        // 独立触发身份至多补充一项。
        if (++files > members->size+!!r->w.facts->marks || files > MAX_HISTORY) { rc = -E2BIG; break; }
        // 检测按稳定的身份顺序分页。
        // 下一页排除已经发送的最后一个身份。
        if (f->marks) strcpy(after,f->mark[f->marks-1].id);
    } while (f->more);
    // 第二轮从首个身份重新聚合。
    // 只有多页时才需要再次读取索引。
    *after = 0;
    for (unsigned i = 0; !rc && i < files; ++i) {
        if (files > 1) rc = cubee_event_page(r,f,members,retired,i*MAX_PARTS,after);
        if (rc) break;
        // 取最后若干成员作为待发文件名。
        // 无媒体的触发使用逻辑身份。
        const char *id = members->size+i < files ? f->id : members->ids[members->size+i-files];
        rc = cubee_event_publish(&r->dir,f,id,total);
        if (f->marks) strcpy(after,f->mark[f->marks-1].id);
    }
    free(f);
    return rc;
}

// 完成事件时按目录现有成员合并。提交报告后才移动活动标记。
// 清理前发生断电时，恢复线程可根据 last-event 精确识别残留成员。
int cubee_store_close_event(struct cubee_recorder *r)
{
    // 重复关闭未开始的事件不触碰磁盘。
    // 其余关闭路径仅由写者调用。
    if (!r->w.facts) return 0;
    struct cubee_list l = {.suffix=".event-facts"};
    int rc = cubee_list_files(&r->dir,&l);
    size_t retired = l.size;
    // 实际数量和内存不一致意味着目录已发生外部变动。
    // 禁止基于不完整集合提交报告。
    if (!rc && (retired != r->retired || retired > MAX_HISTORY)) rc = -ESTALE;
    if (!rc && r->size) {
        // 扩容时保留退役前缀。
        // 尾部只收集同一逻辑事件的现存成员。
        void *entries = realloc(l.ids,(retired+r->size)*sizeof(*l.ids));
        if (!entries) rc = -ENOMEM;
        else l.ids = entries;
    }
    for (size_t i = 0; !rc && i < r->size; ++i) {
        struct cubee_history *h = &r->history[i];
        if (EQ(h->logical,r->w.facts->logical)) strcpy(l.ids[l.size++],h->id);
    }
    // 先生成可独立重发的内容，再切换完成标记。
    // 标记提交前断电可以从原事实重建。
    if (!rc) rc = cubee_event_batches(r,&l,retired);
    if (!rc) rc = cubee_directory_rename(&r->dir,"active-event","last-event",true);
    if (!rc) rc = cubee_directory_sync(&r->dir);
    // 最后完成身份已落盘，允许清理退役文件。
    // 额外同步使清理结果跨重启生效。
    for (size_t i = 0; !rc && i < retired; ++i) rc = cubee_forget_retired(&r->dir,l.ids[i]);
    if (!rc && retired) rc = cubee_directory_sync(&r->dir);
    free(l.ids);
    if (!rc) {
        // 只有全流程成功才减记退役配额。
        // 错误路径的内存由写者统一释放。
        r->used -= r->retired_bytes;
        r->retired = r->retired_bytes = 0;
        cubee_index_free(r->w.facts);
        r->w.facts = NULL;
    }
    return rc;
}
