// 固定挂载点上的唯一写者。媒体数据先落盘，再发布可读取的索引边界。
#include "runner.h"

// 只保存恢复或完成提交过的物理段。按时间排序，时钟回拨也可正确回收。
int cubee_store_history(struct cubee_recorder *r, const struct cubee_history *x)
{
    // 正常配额之外保留有限恢复余量。
    // 超过余量时停止枚举，避免无界扩容。
    if (r->size >= MAX_HISTORY+16) return -E2BIG;
    // 历史项按需增长，不按卡容量预先分配。
    // 扩容失败后旧列表仍由写者持有。
    if (r->size == r->cap) {
        size_t cap = r->cap ? 2*r->cap : 16;
        if (cap > MAX_HISTORY+16) cap = MAX_HISTORY+16;
        void *data = realloc(r->history,cap*sizeof(*r->history));
        if (!data) return -ENOMEM;
        r->history = data;
        r->cap = cap;
    }
    // 固定宽度时间戳使文件名顺序等价于时间顺序。
    // 正常录制通常只需追加一项。
    size_t i = r->size++;
    while (i && strcmp(r->history[i-1].id,x->id) > 0) {
        r->history[i] = r->history[i-1];
        --i;
    }
    // 保存完整值，调用者返回后无需保留指针。
    // 容量计入媒体和对应索引。
    r->history[i] = *x;
    r->used += x->bytes;
    return 0;
}

// 只登记已完成媒体和正式索引同时存在的物理成员。
// 复用历史快照时不增加变更计数，避免每次启动都重写整卡快照。
int cubee_store_remember(struct cubee_recorder *r, const struct cubee_index *x)
{
    // 正式文件对经核验后才能进入历史。
    // 缺失任一项时不更新快照变更数。
    struct cubee_history h;
    int rc = cubee_history_make(&r->dir,x,&h);
    if (!rc) rc = cubee_store_history(r,&h);
    if (!rc) ++r->changes;
    return rc;
}

// 目录项撤销必须先于媒体删除。断电恢复时可以重复进入。
int cubee_store_cleanup(struct cubee_directory *d, const char *id, bool retire)
{
    // 删除入口只接受经过语法检查的物理标识。
    // 逻辑 ID 不能直接拼接路径。
    if (!cubee_physical(id)) return -EINVAL;
    char path[64];
    // 普通媒体及其可再生临时状态先清理。
    // 已有业务回执的任务仍需走发送流程。
    const char *ext[] = {".mp4",".jpg",".sent.tmp"};
    for (size_t i = 0; i < COUNT(ext); ++i) {
        snprintf(path,sizeof(path),"%s%s",id,ext[i]);
        // 目标缺失按重复清理处理。
        // 其他错误必须停止，保留恢复标记。
        int rc = cubee_unlink(d,path);
        if (rc) return rc;
    }
    // 唤醒已完成的封面条目，在待发结果确认后回收其状态。
    cubee_cover_touch(d,id);
    // 独立待发消息在媒体被回收后仍须保留发送进度。
    snprintf(path,sizeof(path),"%s.event",id);
    struct cubee_file_stamp s;
    int rc = cubee_directory_stamp(d,path,&s);
    // 无待发文件时才能清理持久进度。
    // 读取失败不能视为已完成发送。
    if (rc == -ENOENT) {
        snprintf(path,sizeof(path),"%s.sent",id);
        rc = cubee_unlink(d,path);
    }
    if (!rc) rc = cubee_directory_sync(d);
    // 退役索引由当前事件结束过程统一清理。
    // 普通墓碑可在目录同步后撤销。
    if (!rc && !retire) {
        snprintf(path,sizeof(path),"%s.deleting",id);
        rc = cubee_unlink(d,path);
        if (!rc) rc = cubee_directory_sync(d);
    }
    return rc;
}

// 重读并核实目标身份，禁止依据旧缓存中的文件名删除替换后的介质内容。
// 活动事件即使回收旧视频也须保留检测事实，直到逻辑报告完成。
int cubee_store_collect(struct cubee_recorder *r, unsigned index)
{
    // 下标只对当前写者持有的历史有效。
    // 调用时必须由写者或外部删除互斥区持有。
    if (index >= r->size) return -EINVAL;
    struct cubee_history *h = &r->history[index];
    struct cubee_index *x = NULL;
    // 重读正式索引确认成员仍然有效。
    // 不能仅凭同名文件存在而删除。
    int rc = cubee_index_read(&r->dir,h->id,&x);
    if (rc) return rc;
    // 完成位、逻辑身份和媒体长度共同匹配。
    // 活动事件还需判断是否保留检测证据。
    bool ok = x->complete && EQ(x->logical,h->logical) && x->bytes == (uint64_t)h->media.size;
    bool retire = r->w.facts && EQ(x->mode,"events") && EQ(x->logical,r->w.facts->logical);
    cubee_index_free(x);
    if (!ok) return -ESTALE;
    // 持续事件可能比单卡可保留的媒体更长，退役索引必须单独计账。
    // 先检查文件数和字节限额，再撤销正式索引，避免事后发现无法保留事实。
    if (retire && (r->retired >= MAX_HISTORY ||
        (uint64_t)h->index.size > 67108864-r->retired_bytes)) return -ENOSPC;
    // 通过原子更名撤销正式定位。
    // 墓碑和退役后缀分别指示重启时应采取的动作。
    char name[64], tomb[64];
    snprintf(name,sizeof(name),"%s.idx",h->id);
    snprintf(tomb,sizeof(tomb),"%s.%s",h->id,retire ? "event-facts" : "deleting");
    // 拒绝覆盖先前尚未处理的同名标记。
    // 标记同步完成后才可以清除实际媒体。
    rc = cubee_directory_rename(&r->dir,name,tomb,false);
    if (!rc) rc = cubee_directory_sync(&r->dir);
    if (!rc) rc = cubee_store_cleanup(&r->dir,h->id,retire);
    if (!rc) {
        // 全部磁盘步骤成功后才更新内存统计。
        // 保留的退役索引必须重新计入额度。
        r->used -= h->bytes;
        if (retire) {
            ++r->retired;
            r->retired_bytes += h->index.size;
            r->used += h->index.size;
        }
        memmove(h,h+1,(r->size-index-1)*sizeof(*h));
        // 移除项后的顺序仍按时间排列。
        // 后续快照需要反映本次删除。
        --r->size;
        ++r->changes;
    }
    return rc;
}

// 已用配额、剩余磁盘空间和文件数三个条件必须同时满足。
// 当前写者额外预留最大索引，不能靠删除自己的未提交尾部腾空间。
static int cubee_space(struct cubee_recorder *r, uint64_t additional)
{
    // 每轮最多回收最早的一个成员。
    // 重新查询可用空间，兼顾文件系统分配粒度和其他用途。
    for (;;) {
        uint64_t total, available;
        int rc = cubee_directory_capacity(&r->dir,&total,&available);
        if (rc) return rc;
        // 当前部分文件未加入历史。
        // 预留索引上界避免提交时因容量不足失败。
        uint64_t current = r->x ? r->x->bytes+MAX_INDEX : 0;
        if (r->used+current+additional <= r->quota && available >= r->opt.reserve_bytes+additional &&
            r->size < r->opt.max_segments) return 0;
        // 无旧成员可回收时终止循环。
        // 不能扩大配额或删除与录像无关的内容。
        if (!r->size) return -ENOSPC;
        if ((rc = cubee_store_collect(r,0))) return rc;
    }
}

// 保证已提交媒体长度和索引一致，最后记录下一次检查点基准。
static int cubee_checkpoint(struct cubee_recorder *r)
{
    // 先保证媒体数据持久化。
    // 正式索引只允许引用已经刷盘的范围。
    if (fsync(r->fd)) return -errno;
    int rc = cubee_index_store(&r->dir,r->x);
    // 同步间隔从上次成功提交计算。
    // 失败不得延后下一次恢复。
    if (!rc) r->checkpoint = cubee_record_now();
    return rc;
}

// 新身份包含固定宽度的 UTC 和八字节随机数，不能由外部指定。
// 事件内的所有物理段复用首次触发时生成的逻辑身份。
static int cubee_begin(struct cubee_recorder *r, const struct cubee_gop *g)
{
    // 首个完整 GOP 为文件指定起点。
    // 必须已经具备用于解码的初始化块。
    if (g->utc < UTC_MIN || g->utc > UTC_MAX || !r->init_len || !r->init) return -EINVAL;
    // 预算包含初始化块和首组负载。
    // 另留容器头部与正式索引所需空间。
    int rc = cubee_space(r,r->init_len+MAX_INDEX+g->bytes+65536);
    if (rc) return rc;
    // 新索引由写者独占至分段结束。
    // 后续任意失败都交给统一退出路径释放。
    struct cubee_index *x = r->x = calloc(1,sizeof(*x));
    if (!x) return -ENOMEM;
    // 补零的 UTC 前缀用于目录排序。
    // 随机后缀避免同一时间创建冲突。
    snprintf(x->id,sizeof(x->id),"rec-%020" PRId64 "-",g->utc);
    rc = cubee_random_hex(x->id+25,8);
    if (rc) return rc;
    // 事件必须先有可恢复的活动标记。
    // 连续文件则为每段新建业务身份。
    if (r->event) {
        if (!r->w.facts) return -EINVAL;
        strcpy(x->logical,r->w.facts->logical);
        r->w.started = true;
    } else {
        strcpy(x->logical,"rec-");
        if ((rc = cubee_random_hex(x->logical+4,16))) return rc;
    }
    // 卷号来自已经验证的目录。
    // 写入配置按文件固定，不在同一文件切换轨道。
    strcpy(x->volume,r->dir.volume_id);
    strcpy(x->mode,r->opt.mode);
    x->audio = r->opt.audio;
    x->schema = r->event || r->detecting ? 3 : 2;
    // 初始化块由本机复用器创建，编码身份仍从样本描述中核实。
    strcpy(x->codec,memmem(r->init,r->init_len,"hvcC",4) ? "h265" : "h264");
    // 空索引尚无可播放区间。
    // 采集基准用于随后计算相对时间。
    x->start = x->end = g->utc;
    x->capture = g->pts;
    x->init = r->init_len;
    x->bytes = x->init;
    // 初始化数据摘要独立于媒体分片。
    // 播放和恢复都必须先验证这一部分。
    if ((rc = cubee_digest(r->init,r->init_len,x->sha))) return rc;
    char path[64];
    snprintf(path,sizeof(path),"%s.partial",x->id);
    // 部分文件只允许排他创建。
    // 首次检查点描述仅初始化块的状态。
    r->fd = cubee_directory_open(&r->dir,path,true);
    if (r->fd < 0) return r->fd;
    rc = cubee_record_write(r->fd,r->init,r->init_len);
    if (!rc) rc = cubee_checkpoint(r);
    return rc;
}

// 达到任一段界时在下一个完整 IDR 前切段。事件本身不随物理段切换结束。
int cubee_store_group(struct cubee_recorder *r, const struct cubee_gop *g)
{
    int rc = 0;
    struct cubee_index *x = r->x;
    // 时间回拨、文件边界或索引预算都触发新段。
    // 拆分发生在完整帧组之前。
    if (x && (g->pts < x->capture || g->pts-x->capture >= r->opt.segment_seconds*US ||
        x->count >= MAX_PARTS || x->marks >= 96 || x->bytes+g->bytes > MAX_FILE)) {
        if ((rc = cubee_store_finish(r,"split"))) return rc;
    }
    // 仅成功结束前段才可以创建新文件。
    // 首次写入和正常轮转复用相同路径。
    if (!r->x && (rc = cubee_begin(r,g))) return rc;
    x = r->x;
    if ((rc = cubee_space(r,g->bytes+65536))) return rc;
    // 本地相对时间从文件首个采集点计算。
    // 偏移严格紧接已提交尾部。
    struct cubee_part *p = &x->parts[x->count];
    p->start = g->pts-x->capture;
    p->end = p->start+g->duration;
    p->offset = x->bytes;
    p->samples = g->count;
    // 有音轨但缺少完整音频覆盖时显式标识。
    // 该分片不得伪造 AAC 样本。
    p->video_only = x->audio && !g->audio_count;
    if (p->end > 902*US || (uint64_t)(UTC_MAX-x->start) < p->end) return -ERANGE;
    // 封装后的字节同时用于摘要和磁盘。
    // 无论写入结果如何都在本次调用释放。
    uint8_t *bytes = NULL;
    rc = cubee_mux(g,x->count+1,x->capture,&bytes,&p->length);
    if (!rc) rc = cubee_digest(bytes,p->length,p->sha);
    if (!rc) rc = cubee_record_write(r->fd,bytes,p->length);
    free(bytes);
    if (rc) return rc;
    // 完整写入成功后才推进内存索引。
    // 失败时保持之前持久化的边界。
    x->bytes += p->length;
    x->end = x->start+p->end;
    ++x->count;
    // 收集覆盖当前区间的检测证据。
    // 首组立即提交，后续按配置定时检查点。
    cubee_timeline_collect(r,x,false);
    if (cubee_record_now()-r->checkpoint >= r->opt.sync_seconds*US || x->count == 1) rc = cubee_checkpoint(r);
    if (!rc) {
        // 截图暂不可用不应干扰视频写者。
        // 其他失败单独记录，不丢弃已完成媒体。
        int cover = cubee_store_cover(r,x);
        if (cover && cover != -EAGAIN) fprintf(stderr,"recording cover capture failed (%d)\n",cover);
    }
    return rc;
}

// 发布次序为媒体刷盘、完整索引、媒体改名、待发文件。
// 失败后保留证据供恢复，不再追加未经核验的媒体。
int cubee_store_finish(struct cubee_recorder *r, const char *reason)
{
    struct cubee_index *x = r->x;
    if (!x) return 0;
    // 只有含实际媒体的物理段可完成发布。
    // 结束原因需要能够完整写入固定字段。
    if (r->fd < 0 || !x->count || strlen(reason) >= sizeof(x->reason)) return -EINVAL;
    // 最终提交前封闭检测时间范围。
    // 之后迟到的分析不能改写已发布事实。
    cubee_timeline_collect(r,x,true);
    strcpy(x->reason,reason);
    x->complete = true;
    // 先冻结业务消息内容，再写最后一次索引。
    // 断电恢复按相同身份重新发布。
    int rc = cubee_freeze_reports(x);
    if (!rc) rc = cubee_checkpoint(r);
    if (close(r->fd) && !rc) rc = -errno;
    r->fd = -1;
    // 正式文件发布后不再允许追加。
    // 目录同步确保名称变化可被重启恢复识别。
    char partial[64], final[64];
    snprintf(partial,sizeof(partial),"%s.partial",x->id);
    snprintf(final,sizeof(final),"%s.mp4",x->id);
    if (!rc) rc = cubee_directory_rename(&r->dir,partial,final,false);
    if (!rc) rc = cubee_directory_sync(&r->dir);
    if (!rc) {
        int cover = cubee_store_cover(r,x);
        if (cover && cover != -EAGAIN) fprintf(stderr,"recording final cover failed (%d)\n",cover);
    }
    // 待发任务持久化后才登记历史。
    // 恢复期间统一安排快照，避免逐文件重复写。
    if (!rc) rc = cubee_publish_report(&r->dir,x);
    if (!rc) rc = cubee_store_remember(r,x);
    if (!rc && !EQ(reason,"recovered")) cubee_history_sync(r,false);
    // 本轮已结束，无论成功失败都不能继续复用索引。
    // 失败时以目录中可恢复的状态为准。
    cubee_index_free(x);
    r->x = NULL;
    return rc;
}
