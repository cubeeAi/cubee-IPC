// 目录枚举不持有写锁。稳定顺序由物理 ID 决定，和 FAT 目录顺序无关。
// 目录列表只包含短身份，内存上限由物理文件数决定。
// 不把整个目录的索引或媒体一次性加载。
#include "private.h"
#include <sys/stat.h>

// 微秒时间写入毫秒合同会产生不足一毫秒的舍入空隙。
// 上报与回放搜索必须共用同一个覆盖判定。
// 相邻段名义时长和真实采集间隔可能有细小偏差。
// 换算至平台毫秒时不能人为制造空白。
// 整毫秒及以上的间断仍保留。
bool cubee_contiguous(int64_t end, int64_t start)
{
    return start <= end || start-end < 1000;
}

// 采集文件名时先筛选合法后缀、物理身份与时间范围。
// 对异常目录限制扫描数，防止无人值守任务在外来文件中无限工作。
// 回调只复制通过词法检查的文件名。
// 调用时不进行媒体读取或改名。
// 返回错误会立即停止目录扫描。
static int cubee_candidate(const char *name, void *ctx)
{
    struct cubee_list *l = ctx;
    // 外来文件也计入扫描预算。
    // 未知名称不会成为回收目标。
    if (++l->scanned > MAX_SCAN) return -E2BIG;
    size_t suffix = strlen(l->suffix), n = strlen(name);
    if (n <= suffix || n-suffix > 41 || !EQ(name+n-suffix,l->suffix)) return 0;
    // 扩展名只在尾部匹配。
    // 固定数组额外留出字符串结尾。
    char id[42] = {0};
    memcpy(id,name,n-suffix);
    // 活动事件可能只有触发报告。
    // 此时待发文件可直接使用逻辑身份。
    // 其他扩展名仍需绑定物理段。
    bool physical = cubee_physical(id);
    if (!physical && !(EQ(l->suffix,".event") && cubee_logical(id))) return 0;
    // 游标代表上一页最后一项。
    // 相等项必须排除，避免重发。
    if (l->after && strcmp(id,l->after) <= 0) return 0;
    if (l->to && physical) {
        // 开始时间早于最大段长的片段不会与目标窗口相交。
        // 只有固定二十位纯数字字段可到达此处。
        // 转换溢出会超过允许的查询上界。
        uint64_t stamp = strtoull(id+4,NULL,10);
        if (stamp <= (uint64_t)(l->from-902*US) || stamp >= (uint64_t)l->to) return 0;
    }
    // 保留少量过渡项用于轮转和断电恢复。
    // 异常大目录不能无界扩展缓存。
    if (l->size >= MAX_HISTORY+16) return -E2BIG;
    if (l->size == l->capacity) {
        size_t cap = l->capacity ? l->capacity*2 : 16;
        if (cap > MAX_HISTORY+16) cap = MAX_HISTORY+16;
        // 保留旧地址直到分配成功。
        // 即使扩容失败也能完整释放之前的列表。
        void *p = realloc(l->ids,cap*sizeof(*l->ids));
        if (!p) return -ENOMEM;
        l->ids = p;
        l->capacity = cap;
    }
    memcpy(l->ids[l->size++],id,sizeof(id));
    return 0;
}

// 物理名带补零 UTC，按字典序即可处理同一时刻产生的多段录像。
// 同一 UTC 的多个文件由随机后缀确定稳定次序。
// 目录底层排序规则不参与分页。
static int cubee_compare_id(const void *a, const void *b)
{
    return strcmp(a,b);
}

// 返回时目录流已关闭，后续读取必须允许循环覆盖造成的文件消失。
// 默认只枚举正式索引。
// 其他调用者须明确设置扩展名。
int cubee_list_files(struct cubee_directory *dir, struct cubee_list *l)
{
    if (!l->suffix) l->suffix = ".idx";
    int rc = cubee_directory_names(dir,cubee_candidate,l);
    if (!rc && l->size > 1) qsort(l->ids,l->size,sizeof(*l->ids),cubee_compare_id);
    return rc;
}

// 事件标记首行是逻辑 ID，后续可附带恢复数据。
// 没有标记表示当前没有相应事件，与坏标记区分。
// 只读扫描仅读第一行身份。
// 恢复入口会另外验证完整触发正文。
int cubee_marker(struct cubee_directory *d, const char *name, char id[37])
{
    char *data;
    size_t n;
    // 明确初始化缺失状态。
    // 未找到文件时不得沿用上一轮业务身份。
    id[0] = 0;
    int rc = cubee_read_file(d,name,MAX_INDEX+37,&data,&n);
    if (rc) return rc == -ENOENT ? 0 : rc;
    // 有后续内容时必须使用换行分隔。
    // 拒绝任意附加的路径字符。
    if (n < 36 || (n > 36 && data[36] != '\n')) rc = -EBADMSG;
    else {
        data[36] = 0;
        if (cubee_logical(data)) memcpy(id,data,37);
        else rc = -EBADMSG;
    }
    free(data);
    return rc;
}

// 活动段允许从 partial 读取已提交前缀，禁止越过索引边界。
// 发布后优先打开正式文件，读者不持有媒体写入锁。
// 打开失败不会尝试其他目录。
// 只有正式文件确实不存在时才能转读本段临时文件。
int cubee_media_fd(struct cubee_directory *d, const struct cubee_index *x)
{
    char name[64];
    snprintf(name,sizeof(name),"%s.mp4",x->id);
    int fd = cubee_directory_open(d,name,false);
    if (fd == -ENOENT) {
        snprintf(name,sizeof(name),"%s.partial",x->id);
        fd = cubee_directory_open(d,name,false);
    }
    if (fd < 0) return fd;
    // 文件描述符绑定本次读取的实际对象。
    // 路径改名不能改变已打开文件的长度检查结果。
    struct stat st;
    int rc = fstat(fd,&st) ? -errno : st.st_size < (int64_t)x->bytes ? -EBADMSG : 0;
    if (rc) { close(fd); return rc; }
    return fd;
}

// 查询不暴露绝对路径，未完结的录像只返回已同步前缀。
// 输出区间来自持久索引。
// 完整状态与可见字节数独立，活动录像也能有可见前缀。
static bool cubee_clip_json(yyjson_mut_doc *d, yyjson_mut_val *v, const struct cubee_index *x)
{
    return v && STR(d,v,"id",x->id) && STR(d,v,"mode",x->mode) &&
        NUM(d,v,"startUtcUs",x->start) && NUM(d,v,"endUtcUs",x->end) &&
        NUM(d,v,"bytes",x->bytes) && BOOL(d,v,"complete",x->complete);
}

// 定位结果指向完整 GOP 的初始化块、首帧和字节位置。
// 请求时刻可能位于 GOP 内部，客户端仍需从关键帧恢复。
// 分片偏移和摘要沿用磁盘原始值。
// 调用者不需要按帧扫描整个录像。
static bool cubee_location_json(yyjson_mut_doc *d, yyjson_mut_val *v, const struct cubee_index *x,
                                int64_t target, const struct cubee_part *p)
{
    return STR(d,v,"id",x->id) && NUM(d,v,"initBytes",x->init) &&
        NUM(d,v,"targetUtcUs",target) && NUM(d,v,"partUtcUs",x->start+p->start) &&
        cubee_part_json(d,OBJECT(d,v,"fragment"),p);
}

// limit 为零仅用于定位。分页多读取一个候选，以确认是否输出游标。
// 读取期间发生循环删除的段直接略过，其余错误按真实原因返回。
// 单次操作共享十秒截止时间。
// 先枚举候选再逐文件检查，避免在目录回调中执行长读取。
static int cubee_query_page(struct cubee_directory *dir, struct cubee_list *l, unsigned limit,
                            yyjson_mut_doc *d, yyjson_mut_val *root)
{
    // 返回空页时保留数组类型。
    // 定位模式只写单个对象。
    yyjson_mut_val *clips = limit ? ARRAY(d,root,"clips") : NULL;
    if (limit && !clips) return -ENOMEM;
    int rc = cubee_list_files(dir,l);
    const char *cursor = "";
    int64_t deadline = cubee_record_now()+10*US;
    for (size_t i = 0; !rc && i < l->size; ++i) {
        if (cubee_record_now() > deadline) return -ETIMEDOUT;
        struct cubee_index *x = NULL;
        rc = cubee_index_read(dir,l->ids[i],&x);
        // 并发回收允许让某一候选消失。
        // 其他错误继续传播，不能返回不完整页并声称成功。
        if (rc == -ENOENT) { rc = 0; continue; }
        if (rc) break;
        // 时间过滤遵循左闭右开。
        // 只有初始化块的空段没有可定位分片。
        if (!x->count || x->end <= l->from || x->start >= l->to) { cubee_index_free(x); continue; }
        // 定位时必须找到一个真实分片，不能按文件外边界跨过缺口。
        const struct cubee_part *part = NULL;
        if (!limit) {
            // 已验证请求时间在外部区间内。
            // 先减起点，再用相对时钟匹配分片。
            uint64_t rel = l->from-x->start;
            for (unsigned j = 0; j < x->count; ++j) {
                const struct cubee_part *p = &x->parts[j];
                if (p->start <= rel && rel < p->end) { part = p; break; }
            }
            if (!part) { cubee_index_free(x); continue; }
        }
        // 媒体可见性在索引之后检查。
        // 定位命中也必须具备足够的媒体长度。
        int fd = cubee_media_fd(dir,x);
        bool done = false;
        if (fd < 0) rc = fd == -ENOENT ? 0 : fd;
        else if (close(fd)) rc = -errno;
        else if (!limit) {
            rc = cubee_location_json(d,root,x,l->from,part) ? 0 : -ENOMEM;
            done = true;
        } else if (yyjson_mut_arr_size(clips) == limit) {
            // 游标来源是最后实际返回项。
            // 当前多读的文件留给下一页。
            rc = STR(d,root,"nextCursor",cursor) ? 0 : -ENOMEM;
            done = true;
        } else {
            rc = cubee_clip_json(d,PUSH(d,clips),x) ? 0 : -ENOMEM;
            cursor = l->ids[i];
        }
        cubee_index_free(x);
        if (done) return rc;
    }
    return rc ? rc : limit ? 0 : -ENOENT;
}

// 所有跳出路径都关闭真实目录，只有完整成功才交付 JSON。
// CLI 用户提供的页大小和游标也视为外部输入。
// 拒绝越界时不触碰介质。
static int cubee_query(const struct cubee_storage_options *o, int64_t from, int64_t to,
                       unsigned limit, const char *after, char **json)
{
    if (!o || !json || from < UTC_MIN || to > UTC_MAX || from >= to || limit > 128 ||
        (after && *after && !cubee_physical(after))) return -EINVAL;
    struct cubee_directory dir;
    int rc = cubee_storage_open(o,false,&dir);
    if (rc) return rc;
    struct cubee_list l = {.from=from,.to=to,.after=after};
    yyjson_mut_val *root;
    yyjson_mut_doc *d = cubee_json_object(&root);
    rc = d ? cubee_query_page(&dir,&l,limit,d,root) : -ENOMEM;
    free(l.ids);
    // 目录释放错误同样导致本次查询失败。
    // 返回后不保留挂载描述符。
    int closed = cubee_directory_close(&dir);
    if (!rc) rc = closed;
    if (!rc && !(*json = yyjson_mut_write(d,0,NULL))) rc = -ENOMEM;
    yyjson_mut_doc_free(d);
    return rc;
}

// 页大小为零并非有效列表调用。
// 初始页可以省略游标。
// 后续页需与初始时间窗一致。
int cubee_recording_query(const struct cubee_storage_options *o, int64_t from, int64_t to,
                          unsigned limit, const char *after, char **json)
{
    return limit ? cubee_query(o,from,to,limit,after,json) : -EINVAL;
}

// 构造单微秒窗口前先拒绝不能表示的末端。
// 整段回放前只返回定位元数据。
// 此调用不会取得媒体采集租约。
int cubee_recording_locate(const struct cubee_storage_options *o, int64_t target, char **json)
{
    return target < UTC_MAX ? cubee_query(o,target,target+1,0,NULL,json) : -EINVAL;
}
