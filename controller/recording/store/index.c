// 持久索引版本 1 至 3。只在校验全部边界后允许读取对应媒体。
// 校验覆盖每个访问偏移和样本计数。
// 索引合法只代表结构有效，播放仍须校验媒体内容。
#include "private.h"

// 旧版本仅接受小写十六进制摘要。
// 固定长度避免截断比较。
// 兼容历史文件使用的小写形式。
static bool cubee_sha(const char *s)
{
    return strlen(s) == 64 && strspn(s,"0123456789abcdef") == 64;
}

// 检测身份唯一，普通存在标记与几何行为分别验证。
// 时间相对于物理文件，尾点可刚好等于文件结束。
// 调用前已限制数组总数。
// 只有当前标记完全通过验证后才增加有效计数。
// 标记缺少身份时无法和相邻段合并。
static bool cubee_index_mark(yyjson_val *v, struct cubee_index *x)
{
    struct cubee_mark *m = &x->mark[x->marks];
    // 检查相对时间不超过真实媒体时长。
    // 首点必须落在片内，尾点允许位于右边界。
    if (!FIELDS(v,"id","target","behavior","rule","firstUs","lastUs") ||
        !TEXT(v,"id",m->id) || !cubee_rule_valid(m->id) || !TEXT(v,"target",m->target) ||
        !OPT(v,"behavior",m->behavior) || !OPT(v,"rule",m->rule) ||
        !cubee_uint(v,"firstUs",x->end-x->start,&m->first,false) ||
        !cubee_uint(v,"lastUs",x->end-x->start,&m->last,false) ||
        m->first >= (uint64_t)(x->end-x->start) || m->last < m->first) return false;
    // 支持的目标和检测执行端使用同一枚举。
    // 移动检测没有空间框，禁止关联几何规则。
    if (!EQ(m->target,"person") && !EQ(m->target,"vehicle") && !EQ(m->target,"pet") &&
        !EQ(m->target,"motion")) return false;
    if ((*m->behavior || *m->rule) && (EQ(m->target,"motion") || !cubee_rule_valid(m->rule) ||
        (!EQ(m->behavior,"lineCrossing") && !EQ(m->behavior,"regionIntrusion")))) return false;
    // 相同身份只能表示一个检测过程。
    // 重复身份会使报告重建结果不确定。
    for (unsigned i = 0; i < x->marks; ++i) if (EQ(m->id,x->mark[i].id)) return false;
    ++x->marks;
    return true;
}

// 提交的字节必须连成前缀，时间轴则允许存在真实缺口。
// 首个分片必须从文件相对时间零开始，后续起点严格递增。
// 空初始化索引兼容历史 null 分片列表。
// 分片数量上限同时保护固定数组和解析成本。
static bool cubee_index_parts(yyjson_val *arr, struct cubee_index *x)
{
    if ((!yyjson_is_arr(arr) && !yyjson_is_null(arr)) || yyjson_arr_size(arr) > MAX_PARTS) return false;
    // 初始化块从文件开头开始。
    // 首个 GOP 必须紧接初始化块结尾。
    uint64_t offset = x->init, end = 0;
    yyjson_val *v;
    size_t i, n;
    yyjson_arr_foreach(arr,i,n,v) {
        struct cubee_part *p = &x->parts[i];
        // 索引偏移不能回退或跳过未提交字节。
        // 样本表长度和媒体负载分别有限额。
        // 纯视频标志只用于声明过 AAC 轨的文件。
        if (!FIELDS(v,"offset","length","startUs","endUs","sha256","samples","videoOnly") ||
            !cubee_uint(v,"offset",MAX_FILE+MAX_GOP,&p->offset,false) || p->offset != offset ||
            !cubee_unsigned(v,"length",MAX_GOP+65536,&p->length,false) || !p->length ||
            !cubee_unsigned(v,"samples",MAX_SAMPLES,&p->samples,false) || !p->samples ||
            !cubee_uint(v,"startUs",902*US,&p->start,false) ||
            !cubee_uint(v,"endUs",902*US,&p->end,false) || p->start >= p->end ||
            !TEXT(v,"sha256",p->sha) || !cubee_sha(p->sha) ||
            !cubee_bool(v,"videoOnly",&p->video_only,true) || (p->video_only && !x->audio) ||
            (i ? p->start <= x->parts[i-1].start : p->start != 0)) return false;
        // 前缀最大长度远小于 64 位上限。
        // 最后一个时间终点对应整个文件的结束钟。
        offset += p->length;
        end = p->end;
        ++x->count;
    }
    // 文件字节边界和外部 UTC 边界必须同时吻合。
    // 尾部尚未发布的数据不能扩大索引。
    return offset == x->bytes && x->end-x->start == (int64_t)end;
}

// 索引中的钟域、版本和身份必须自洽。禁止其他文件借用有效索引。
// 版本一没有业务身份，版本二引入音频和上报。
// 版本三才允许检测事实与事件成员。
// 只接受固定的采集时钟映射。
static bool cubee_decode_fields(yyjson_val *v, const char *id, struct cubee_index *x)
{
    // 使用无符号临时量承接外部 JSON 值。
    // 经过业务上限后可安全转回有符号 UTC。
    uint64_t start = 0, end = 0, reported = 0;
    // 时间戳必须能从文件名独立还原。
    // 字段白名单同时防止误读未来版本扩展。
    if (!FIELDS(v,"marks","recordingId","volumeId","reports","reportedAt","audio","videoCodec",
        "schemaVersion","id","mode","startUtcUs","endUtcUs","captureStartUs","clockMapping","timeScale",
        "initBytes","initSha256","bytes","complete","reason","fragments") ||
        !TEXT(v,"id",x->id) || !EQ(x->id,id) || !cubee_physical(id) ||
        !cubee_unsigned(v,"schemaVersion",3,&x->schema,false) || !x->schema ||
        !OPT(v,"recordingId",x->logical) || !OPT(v,"volumeId",x->volume) || !OPT(v,"reason",x->reason) ||
        !OPT(v,"videoCodec",x->codec) || !TEXT(v,"mode",x->mode) || !TEXT(v,"initSha256",x->sha) ||
        !cubee_sha(x->sha) || !cubee_bool(v,"audio",&x->audio,true) ||
        !cubee_bool(v,"complete",&x->complete,false) || !cubee_uint(v,"startUtcUs",UTC_MAX,&start,false) ||
        !cubee_uint(v,"endUtcUs",UTC_MAX,&end,false) || start < UTC_MIN || end < start ||
        start != strtoull(id+4,NULL,10) || !cubee_uint(v,"reportedAt",UTC_MAX/1000,&reported,true) ||
        !cubee_uint(v,"captureStartUs",UINT64_MAX,&x->capture,false) ||
        !cubee_uint(v,"bytes",MAX_FILE+MAX_GOP,&x->bytes,false) ||
        !cubee_unsigned(v,"initBytes",65536,&x->init,false) || !x->init ||
        !yyjson_equals_str(GET(v,"clockMapping"),"producer_pts_to_receive_utc") ||
        yyjson_get_uint(GET(v,"timeScale")) != US) return false;
    // 这里完成量纲归一。
    // reported 保持毫秒，避免重发时改变消息时间。
    x->start = start;
    x->end = end;
    x->reported = reported;
    // 缺省视频编码解释为旧 AVC，保留空字段供重建历史报告。
    // 历史 event 与当前 events 属于不同模式。
    // 当前事件只在逻辑窗口结束后生成独立报告。
    if ((*x->codec && !EQ(x->codec,"h264") && !EQ(x->codec,"h265")) ||
        (*x->volume && !cubee_volume_valid(x->volume)) ||
        (x->schema == 1 ? x->audio || *x->logical || *x->volume || *x->codec : !cubee_logical(x->logical)) ||
        (!EQ(x->mode,"events") && !EQ(x->mode,"event") && !EQ(x->mode,"continuous")) ||
        (EQ(x->mode,"events") && (x->schema != 3 || reported)) ||
        !cubee_index_parts(GET(v,"fragments"),x)) return false;
    // 旧版本允许省略空标记列表。
    // 非空列表必须有匹配的版本声明。
    yyjson_val *marks = GET(v,"marks"), *m;
    if (marks && (!yyjson_is_arr(marks) || yyjson_arr_size(marks) > MAX_PARTS ||
        (x->schema < 3 && yyjson_arr_size(marks)))) return false;
    size_t i, n;
    yyjson_arr_foreach(marks,i,n,m) if (!cubee_index_mark(m,x)) return false;
    // 一个物理连续段最多需要十六个包。
    // 事件多个成员在其他路径按页组合。
    yyjson_val *reports = GET(v,"reports");
    if (reports && (!yyjson_is_arr(reports) || yyjson_arr_size(reports) > 16)) return false;
    if (yyjson_arr_size(reports)) {
        if (x->schema == 1 || EQ(x->mode,"events")) return false;
        // 冻结正文由索引独立持有。
        // DOM 随后可立即释放。
        x->reports = yyjson_val_write(reports,0,NULL);
        if (!x->reports) return false;
    }
    return !cubee_report_validate(x);
}

// 同一释放入口适用于解析失败、写者结束和读者切换物理段。
// 释放函数接受空指针。
// 写者与读者都不直接释放嵌套消息。
void cubee_index_free(struct cubee_index *x)
{
    if (x) free(x->reports);
    free(x);
}

// 本地卡数据属于外部输入，限制解析长度并拒绝多余字段。
// 调用方提供文件名中的原始身份。
// JSON 内容本身不能指定一个新的读取路径。
int cubee_index_decode(const char *data, size_t len, const char *id, struct cubee_index **out)
{
    if (!len || len > MAX_INDEX || !data || !id || !out) return -EINVAL;
    yyjson_doc *doc = yyjson_read(data,len,0);
    if (!doc) return -EBADMSG;
    // 固定分片和检测数组较大，不占用线程栈。
    // 零初值也定义了兼容可选字段的默认值。
    struct cubee_index *x = calloc(1,sizeof(*x));
    int rc = !x ? -ENOMEM : cubee_decode_fields(yyjson_doc_get_root(doc),id,x) ? 0 : -EBADMSG;
    yyjson_doc_free(doc);
    if (rc) cubee_index_free(x);
    else *out = x;
    return rc;
}

// 正式索引是独立读者的唯一可见性标志。
// 读文件和解析分开，临时字节不与索引共享所有权。
// 无索引时由上层决定是回收竞争还是丢失。
int cubee_index_read(struct cubee_directory *d, const char *id, struct cubee_index **out)
{
    if (!cubee_physical(id)) return -EINVAL;
    char path[64], *data;
    size_t len;
    snprintf(path,sizeof(path),"%s.idx",id);
    int rc = cubee_read_file(d,path,MAX_INDEX,&data,&len);
    if (rc) return rc;
    rc = cubee_index_decode(data,len,id,out);
    free(data);
    return rc;
}

// CLI 定位结果与磁盘分片使用同一字段和省略规则。
// SHA256 是原始分片摘要。
// videoOnly 仅为真时出现，保留旧索引精简形式。
bool cubee_part_json(yyjson_mut_doc *d, yyjson_mut_val *v, const struct cubee_part *p)
{
    return v && NUM(d,v,"offset",p->offset) && NUM(d,v,"length",p->length) &&
        NUM(d,v,"startUs",p->start) && NUM(d,v,"endUs",p->end) && STR(d,v,"sha256",p->sha) &&
        NUM(d,v,"samples",p->samples) && (!p->video_only || BOOL(d,v,"videoOnly",true));
}

// 先组装所有字段，再检查序列化后体积，错误时保留上一次成功检查点。
// 编码器只处理写者已经确认的完整字段。
// 任何节点分配失败都停止组装。
static bool cubee_index_json(yyjson_mut_doc *d, yyjson_mut_val *v, const struct cubee_index *x)
{
    yyjson_mut_val *parts;
    if (!NUM(d,v,"schemaVersion",x->schema) || !STR(d,v,"id",x->id) || !STR(d,v,"mode",x->mode) ||
        !NUM(d,v,"startUtcUs",x->start) || !NUM(d,v,"endUtcUs",x->end) ||
        !NUM(d,v,"captureStartUs",x->capture) || !STR(d,v,"clockMapping","producer_pts_to_receive_utc") ||
        !NUM(d,v,"timeScale",US) || !NUM(d,v,"initBytes",x->init) || !STR(d,v,"initSha256",x->sha) ||
        !NUM(d,v,"bytes",x->bytes) || !BOOL(d,v,"complete",x->complete) ||
        (*x->reason && !STR(d,v,"reason",x->reason)) || (*x->logical && !STR(d,v,"recordingId",x->logical)) ||
        (*x->volume && !STR(d,v,"volumeId",x->volume)) || (*x->codec && !STR(d,v,"videoCodec",x->codec)) ||
        (x->audio && !BOOL(d,v,"audio",true)) || !(parts = ARRAY(d,v,"fragments"))) return false;
    // 分片按写盘次序输出。
    // 不能为了改善显示顺序而按时间重新排列字节偏移。
    for (unsigned i = 0; i < x->count; ++i) if (!cubee_part_json(d,PUSH(d,parts),&x->parts[i])) return false;
    // 行为和规则只在真实规则命中时输出。
    // 存在标记不携带空的几何语义。
    if (x->marks) {
        yyjson_mut_val *marks = ARRAY(d,v,"marks");
        if (!marks) return false;
        for (unsigned i = 0; i < x->marks; ++i) {
            const struct cubee_mark *m = &x->mark[i];
            yyjson_mut_val *a = PUSH(d,marks);
            if (!a || !STR(d,a,"id",m->id) || !STR(d,a,"target",m->target) ||
                (*m->behavior && !STR(d,a,"behavior",m->behavior)) || (*m->rule && !STR(d,a,"rule",m->rule)) ||
                !NUM(d,a,"firstUs",m->first) || !NUM(d,a,"lastUs",m->last)) return false;
        }
    }
    // reports 只能来自重建验证或本地冻结，不直接透传卡上的未验证字符串。
    return !x->reports || (NUM(d,v,"reportedAt",x->reported) &&
        yyjson_mut_obj_add_val(d,v,"reports",yyjson_mut_raw(d,x->reports)));
}

// 调用前媒体已经同步，保证索引绝不会指向未刷盘的尾部。
// 同一媒体前缀可以反复提交新检查点。
// 上次的正式索引在新文件完成前仍可读取。
int cubee_index_store(struct cubee_directory *dir, struct cubee_index *x)
{
    yyjson_mut_val *root;
    yyjson_mut_doc *d = cubee_json_object(&root);
    if (!d) return -ENOMEM;
    size_t len = 0;
    // 先序列化以获得确切字节预算。
    // 超过旧版读取上限的索引不能发布。
    char *data = cubee_index_json(d,root,x) ? yyjson_mut_write(d,0,&len) : NULL;
    yyjson_mut_doc_free(d);
    if (!data) return -ENOMEM;
    char name[64];
    snprintf(name,sizeof(name),"%s.idx",x->id);
    // 临时文件与目标文件位于同一目录。
    // 原子改名保证读者不见半份 JSON。
    int rc = len > MAX_INDEX ? -EFBIG : cubee_save(dir,name,data,len,true);
    free(data);
    return rc;
}
