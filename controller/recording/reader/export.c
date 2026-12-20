// 导出按完整 GOP 裁剪，网络读取端一次最多持有一个分片。
// 导出期间回收与换卡仍可发生，卷号、文件戳和分片摘要均须匹配。
#include "mp4.h"
#include "paths.h"

// 成员仅保存已选择文件的身份和时钟换算偏移，不常驻完整索引。
// 文件戳在选择阶段冻结。
// delta 是本文件起点相对于导出起点的时间差。
struct cubee_export_member {
    char id[42];
    struct cubee_file_stamp index, media;
    int64_t delta;
};
// 分片只引用对应成员的索引编号。
// 成员数组扩容不会破坏关系。
struct cubee_export_piece { unsigned member; struct cubee_part part; };
// 目录描述符属于整个导出会话。
// 对外只提供顺序读取，不允许按任意偏移读取介质。
struct cubee_export_reader {
    struct cubee_directory dir;
    struct cubee_export_member *members;
    struct cubee_export_piece *pieces;
    // files 和 count 分别计量媒体成员和选中的 GOP。
    // size 与 pos 只描述当前缓冲区。
    unsigned files, count, cap, next, size, pos;
    uint8_t *chunk;
    uint64_t total;
    // 首尾位置按真实选中的完整 GOP 决定。
    // 范围裁剪后可能小于请求窗口。
    int64_t first, last;
    bool rebase;
};

// 检查同一目录下的索引与媒体是否仍为导出时选定的版本。
// 同一物理身份必须同时具备正式索引和正式媒体。
// 临时文件没有导出资格。
static int cubee_stamps(struct cubee_directory *d, struct cubee_export_member *m)
{
    char name[64];
    snprintf(name,sizeof(name),"%s.idx",m->id);
    // 索引先于媒体检查。
    // 缺少正式索引意味着回收已经开始。
    int rc = cubee_directory_stamp(d,name,&m->index);
    snprintf(name,sizeof(name),"%s.mp4",m->id);
    return rc ? rc : cubee_directory_stamp(d,name,&m->media);
}

// 在中途读和结束确认处都执行，避免把已回收的媒体作为上传成功。
// 同时比较大小与修改时间。
// 文件戳是快速变化检测，不能代替内容摘要。
static bool cubee_published(struct cubee_directory *d, const struct cubee_export_member *m)
{
    struct cubee_export_member now = *m;
    return !cubee_stamps(d,&now) && now.index.size == m->index.size &&
        now.index.modified == m->index.modified && now.media.size == m->media.size &&
        now.media.modified == m->media.modified;
}

// 单次任务最多 16384 个完整分片。时间重叠以平台毫秒精度判定。
// 上传最多消耗申请中声明的字节预算。
// 首尾不完整的片段都不能向外扩展。
// 连续选择只记录元数据。
static int cubee_select_parts(struct cubee_export_reader *r, const struct cubee_export_scope *s,
                              struct cubee_index *x)
{
    for (unsigned i = 0; i < x->count; ++i) {
        const struct cubee_part *p = &x->parts[i];
        // 磁盘索引时间为微秒。
        // 与平台窗口比较时按毫秒精度统一取整。
        int64_t a = x->start+p->start, b = x->start+p->end;
        if (a/1000 < s->start_us/1000 || b/1000 > s->end_us/1000) {
            // 即使只有一个物理文件，裁剪后也要重新计算首片基准。
            r->rebase = true;
            continue;
        }
        // 使用剩余空间比较，避免加法溢出。
        // 样本数上限同时约束常驻元数据总量。
        if (r->count >= 16384 || p->length > s->max_bytes-r->total) return -EFBIG;
        // 导出时钟从第一个真正保留的 GOP 开始。
        // 相邻区间重叠超过舍入精度时不能拼接。
        if (!r->count) r->first = a;
        if (r->last-a >= 1000) return -ENOTSUP;
        if (b > r->last) r->last = b;
        // 按实际命中数量逐次扩展。
        // 中途失败保留旧地址，以便统一释放。
        if (r->cap == r->count) {
            unsigned cap = r->cap ? r->cap*2 : 32;
            void *next = realloc(r->pieces,cap*sizeof(*r->pieces));
            if (!next) return -ENOMEM;
            r->pieces = next;
            r->cap = cap;
        }
        // 每条记录保留原始摘要和偏移。
        // 写出时仍需重新打开媒体并校验。
        r->pieces[r->count++] = (struct cubee_export_piece){r->files,*p};
        r->total += p->length;
    }
    return 0;
}

// 单次导出只写一份初始化块，后续成员的音视频参数必须完全相同。
// 不做转码，不将部分 GOP 或目标窗口以外的样本带到上传连接。
// 成员必须属于当前卷。
// 历史索引缺少卷号时仍要核实目录层身份。
// 选择后的媒体长度不能发生变化。
static int cubee_export_add(struct cubee_export_reader *r, const struct cubee_export_scope *s,
                            struct cubee_export_member *m, struct cubee_index *x)
{
    if (!x->complete || !EQ(x->logical,s->id) || (*x->volume && strcasecmp(x->volume,r->dir.volume_id)) ||
        m->media.size != (int64_t)x->bytes) return -ENOENT;
    // 本次没有落入窗口的分片时跳过整个文件。
    // 没有选中的文件也不会占用初始化区。
    unsigned before = r->count;
    int rc = cubee_select_parts(r,s,x);
    if (rc || r->count == before) return rc;
    // 连续录像不能跨越其唯一物理段。
    // 事件窗口则允许包含多个不同物理段。
    if (!EQ(x->mode,"events") && (s->start_us/1000 < x->start/1000 || s->end_us/1000 > x->end/1000)) return -ENOENT;
    // 只需把初始化块保留在首个输出缓冲。
    // 其余分片延迟到读取回调请求时再打开。
    int fd = cubee_media_fd(&r->dir,x);
    if (fd < 0) return -ENOENT;
    uint8_t *init = NULL;
    rc = cubee_read_chunk(fd,0,x->init,x->sha,&init);
    if (close(fd) && !rc) rc = -errno;
    if (rc) { free(init); return -ENOENT; }
    // 首成员的初始化块也计入上传预算。
    // 只在所有检查成功后把所有权交给导出对象。
    if (!r->files) {
        if (x->init > s->max_bytes-r->total) { free(init); return -EFBIG; }
        r->total += x->init;
        r->chunk = init;
        r->size = x->init;
    } else {
        // 不尝试重写不兼容的音视频参数。
        // 混合编码需要外部转码支持，当前请求直接拒绝。
        bool same = r->size == x->init && !memcmp(r->chunk,init,x->init);
        free(init);
        if (!same) return -ENOTSUP;
        r->rebase = true;
    }
    // 选中区间可能从本成员中途开始。
    // 首段时钟调整值允许为负。
    m->delta = x->start-r->first;
    if (m->delta) r->rebase = true;
    ++r->files;
    return 0;
}

// 只支持原始修订号。提交之前确定准确 Content-Length 和全部文件身份。
// 调用方提供完整授权范围和最大请求长度。
// 导出不会主动申请新的权限。
// 参数不满足要求时在打开介质前失败。
int cubee_recording_export(const struct cubee_storage_options *o, const struct cubee_export_scope *s,
                           struct cubee_export_reader **out, uint64_t *size)
{
    if (!o || !s || !out || !size || !cubee_logical(s->id) || s->revision ||
        s->start_us < UTC_MIN || s->end_us >= UTC_MAX || s->end_us <= s->start_us ||
        !s->max_bytes || s->max_bytes > (1u<<30)) return -ENOENT;
    // 按任务创建新的固定目录。
    // 独立运行不取得写入锁，不阻塞循环覆盖。
    struct cubee_export_reader *r = calloc(1,sizeof(*r));
    if (!r) return -ENOMEM;
    if (cubee_storage_open(o,false,&r->dir)) { free(r); return -ENOENT; }
    // 查找只返回已经发布的逻辑成员。
    // 当前活动事件不能导出中间状态。
    struct cubee_members path = {0};
    int rc = !cubee_volume_valid(r->dir.volume_id) ||
        (s->volume && *s->volume && strcasecmp(s->volume,r->dir.volume_id)) ||
        cubee_members_find(&r->dir,s->id,&path) ? -ENOENT : 0;
    if (!rc && !(r->members = calloc(path.n,sizeof(*r->members)))) rc = -ENOMEM;
    // 一次只处理一份完整索引。
    // 索引释放后仅保留选中分片的固定信息。
    for (size_t i = 0; !rc && i < path.n; ++i) {
        struct cubee_export_member *m = &r->members[r->files];
        strcpy(m->id,path.p[i].id);
        struct cubee_index *x = NULL;
        if (cubee_stamps(&r->dir,m) || cubee_index_read(&r->dir,m->id,&x)) rc = -ENOENT;
        else rc = cubee_export_add(r,s,m,x);
        cubee_index_free(x);
    }
    free(path.p);
    // 在交付总长度前复查所有成员。
    // 没有可播放 GOP 时不生成空 MP4。
    if (!rc && (!r->count || r->first >= r->last || cubee_export_check(r))) rc = -ENOENT;
    if (rc) { cubee_export_close(r); return rc; }
    *out = r;
    *size = r->total;
    return 0;
}

// 目录检查包含重新核实已固定挂载点的身份。
// 网络上传可能远慢于本地读取。
// 结束确认时必须检查导出期间的介质变化。
int cubee_export_check(struct cubee_export_reader *r)
{
    if (!r || cubee_directory_check(&r->dir)) return -ENOENT;
    for (unsigned i = 0; i < r->files; ++i)
        if (!cubee_published(&r->dir,&r->members[i])) return -ENOENT;
    return 0;
}

// 每个新分片都先校验写盘摘要，再按逻辑时间轴重排头部。
// 当前缓冲尚未耗尽时不做额外磁盘访问。
// 零长度请求没有副作用。
// 正常结束返回零，错误返回负值。
ssize_t cubee_export_read(struct cubee_export_reader *r, void *buf, size_t n)
{
    if (!r || (!buf && n)) return -EINVAL;
    if (!n) return 0;
    // 初始化块先交付。
    // 随后每次只准备一个被选择的完整分片。
    if (r->pos == r->size) {
        if (r->next == r->count) return 0;
        struct cubee_export_piece *p = &r->pieces[r->next];
        struct cubee_export_member *m = &r->members[p->member];
        // 媒体摘要正确仍不能代替业务可见性。
        // 前后两次校验用于识别中途移除。
        if (!cubee_published(&r->dir,m)) return -ENOENT;
        char name[64];
        snprintf(name,sizeof(name),"%s.mp4",m->id);
        int fd = cubee_directory_open(&r->dir,name,false);
        if (fd < 0) return -ENOENT;
        free(r->chunk);
        r->chunk = NULL;
        int rc = cubee_read_chunk(fd,p->part.offset,p->part.length,p->part.sha,&r->chunk);
        if (close(fd) || rc || !cubee_published(&r->dir,m)) return -ENOENT;
        // 只有完成摘要验证才允许修改缓冲内的分片头。
        // 原媒体文件从不取得写权限。
        if (r->rebase && cubee_rebase(r->chunk,p->part.length,r->next+1,m->delta)) return -ENOTSUP;
        r->size = p->part.length;
        r->pos = 0;
        ++r->next;
    }
    // 返回值不超过调用者容量，也不跨越当前分片。
    // 下一次调用继续使用同一缓冲的剩余部分。
    if (n > r->size-r->pos) n = r->size-r->pos;
    memcpy(buf,r->chunk+r->pos,n);
    r->pos += n;
    return (ssize_t)n;
}

// 打开中的任一步失败也可共用此释放入口。
// 即使下载中止也须归还整个会话资源。
// 任何文件关闭错误都不能阻止释放内存。
int cubee_export_close(struct cubee_export_reader *r)
{
    if (!r) return 0;
    int rc = cubee_directory_close(&r->dir);
    free(r->members);
    free(r->pieces);
    free(r->chunk);
    free(r);
    return rc;
}
