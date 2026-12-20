// 只处理已验证的本机命名空间，断电恢复不得删除未知文件或改变挂载。
#include "runner.h"
#include <sys/stat.h>

// 恢复未完成物理段时逐分片检查摘要、轨号、样本时钟和长度。
// 每次释放当前缓冲，内存开销与文件总长度无关。
// 只核对检查点声明的可信部分。
// 未提交的文件尾部不作为可播放内容。
static int cubee_verify(struct cubee_recorder *r, int fd, const struct cubee_index *x)
{
    uint8_t *data = NULL;
    // 先确认初始化块的长度和摘要。
    // 配置身份还要与索引声明的编码和音轨对应。
    int rc = cubee_read_chunk(fd,0,x->init,x->sha,&data);
    struct cubee_parameters params;
    if (!rc) rc = cubee_parse_init(data,x->init,EQ(x->codec,"h265") ? CUBEE_FRAME_H265 : CUBEE_FRAME_H264,x->audio,&params);
    free(data);
    // 单次只读取一个分片。
    // 控制恢复峰值内存，并在各组之间允许取消。
    for (unsigned i = 0; !rc && i < x->count; ++i) {
        if (atomic_load(&r->stop)) return -ECANCELED;
        const struct cubee_part *p = &x->parts[i];
        struct cubee_gop group;
        data = NULL;
        rc = cubee_read_chunk(fd,p->offset,p->length,p->sha,&data);
        if (!rc) rc = cubee_demux(data,p->length,i+1,p,x->audio && !p->video_only,&group);
        free(data);
    }
    return rc;
}

// 先校验所有已提交字节，再截去未提交尾部。损坏情况保留现场。
// 空初始化块无媒体可发布，只有确认未提交 GOP 时才清除。
// 调用者保留索引直至媒体确认可提交。
// 成功接管后清空原指针，避免二次释放。
static int cubee_partial(struct cubee_recorder *r, struct cubee_index **owner)
{
    struct cubee_index *x = *owner;
    char file[64], idx[64];
    // 仅使用已验证的物理名称派生临时文件和正式索引。
    // 恢复不得直接修改正式媒体。
    snprintf(file,sizeof(file),"%s.partial",x->id);
    snprintf(idx,sizeof(idx),"%s.idx",x->id);
    int fd = cubee_directory_writable(&r->dir,file);
    // 空检查点对应的临时文件已消失时可撤销索引。
    // 已提交片段缺失则必须报告错误。
    if (fd == -ENOENT && !x->count) return cubee_unlink(&r->dir,idx);
    if (fd < 0) return fd;
    // 在确认所有已提交区域有效以前不能截断。
    // 检查通过后只移除未提交尾部。
    int rc = cubee_verify(r,fd,x);
    if (!rc && x->count && ftruncate(fd,(off_t)x->bytes)) rc = -errno;
    // 校验失败时保留原文件以便诊断。
    // 只有有效且没有样本的初始化文件可直接清理。
    if (rc || !x->count) {
        if (close(fd) && !rc) rc = -errno;
        if (!rc) rc = cubee_unlink(&r->dir,file);
        if (!rc) rc = cubee_unlink(&r->dir,idx);
        return rc;
    }
    // 自此由写者承担关闭文件和释放索引的责任。
    // 正常结束流程统一发布正式媒体与报告。
    *owner = NULL;
    r->x = x;
    r->fd = fd;
    return cubee_store_finish(r,"recovered");
}

// 墓碑只有在内容仍是一份成功提交的索引时才表示已授权的删除。
// 先验收被撤销的原始索引，再处理同名媒体。
// 目录中任意墓碑不能直接授权文件删除。
static int cubee_tomb(struct cubee_directory *d, const char *id)
{
    char name[64], *data;
    size_t len;
    snprintf(name,sizeof(name),"%s.deleting",id);
    // 墓碑未改变原索引内容。
    // 读取与正式索引采用同样的尺寸约束。
    int rc = cubee_read_file(d,name,MAX_INDEX,&data,&len);
    if (rc) return rc;
    struct cubee_index *x = NULL;
    rc = cubee_index_decode(data,len,id,&x);
    free(data);
    // 只有完整文件允许进入常规回收流程。
    // 未完成对象缺少对应的删除事务保证。
    if (!rc && !x->complete) rc = -EBADMSG;
    cubee_index_free(x);
    return rc ? rc : cubee_store_cleanup(d,id,false);
}

// 未建立正式索引的临时媒体不应被当作正常录像。
// 空文件与单独初始化块可清理，可疑内容隔离保留供人工修复。
// 只有无正式索引的部分文件才进入孤立判断。
// 不能据此推测未提交视频的时间轴。
static int cubee_orphan(struct cubee_directory *d, const char *id, size_t *orphan_count)
{
    char name[64], dest[64];
    struct cubee_file_stamp stamp;
    snprintf(name,sizeof(name),"%s.idx",id);
    // 必须区分不存在和暂时读取失败。
    // 检测到正式索引时留给后续恢复。
    int rc = cubee_directory_stamp(d,name,&stamp);
    if (rc != -ENOENT) return rc;
    snprintf(name,sizeof(name),"%s.partial",id);
    rc = cubee_directory_stamp(d,name,&stamp);
    if (rc) return rc;
    // 零长度文件没有任何媒体内容。
    // 超过最大初始化块时不应按普通初始化残留处理。
    if (!stamp.size) return cubee_unlink(d,name);
    if (stamp.size > 65536) return -EBADMSG;
    char *data;
    size_t n;
    // 限制读取量之后再分析容器结构。
    // 此路径不解析任意来源的完整媒体。
    if ((rc = cubee_read_file(d,name,65536,&data,&n))) return rc;
    struct cubee_parameters params;
    bool init = false;
    // 文件必须从合法的类型盒开始。
    // 随后仅允许恰好一个初始化描述盒。
    if (n >= 16 && !memcmp(data+4,"ftyp",4)) {
        const uint8_t *p = (const uint8_t *)data;
        unsigned ft = ((uint32_t)p[0]<<24) | ((unsigned)p[1]<<16) | ((unsigned)p[2]<<8) | p[3];
        // 检查盒大小后再访问第二个盒头。
        // 避免截断输入导致越界读取。
        if (ft >= 8 && ft <= n-8) {
            p += ft;
            unsigned moov = ((uint32_t)p[0]<<24) | ((unsigned)p[1]<<16) | ((unsigned)p[2]<<8) | p[3];
            // 完整容器结构还需经过本地参数验证。
            // 只有可确认的初始化块才能免隔离清理。
            if (moov == n-ft && !memcmp(p+4,"moov",4)) {
                // 验证两种支持的视频格式及可选音轨。
                // 任一匹配说明文件不含正式媒体分片。
                for (unsigned i = 0; i < 4; ++i)
                    if (!cubee_parse_init((const uint8_t *)data,(unsigned)n,i&1 ? CUBEE_FRAME_H265 : CUBEE_FRAME_H264,
                        !!(i&2),&params)) init = true;
            }
        }
    }
    // 解析结果不再依赖文件缓冲。
    // 后续只依据是否确认无媒体决定清理策略。
    free(data);
    if (init) return cubee_unlink(d,name);
    // 隔离数量有独立上限。
    // 超过上限应报告异常，不能循环改名填满卡空间。
    if (++*orphan_count > 16) return -E2BIG;
    snprintf(dest,sizeof(dest),"%s.orphan",id);
    return cubee_directory_rename(d,name,dest,false);
}

// 每阶段先关闭目录流再执行改名或移除，避免修改目录期间遗漏后续项。
static int cubee_residue(struct cubee_recorder *r)
{
    // 先统计已有隔离项，再完成删除和索引事务。
    // 最后才判断哪些部分文件真正孤立。
    const char *suffix[] = {".orphan",".deleting",".idx.tmp",".partial"};
    size_t orphan_count = 0;
    for (unsigned i = 0; i < COUNT(suffix); ++i) {
        // 每个后缀使用独立清单。
        // 该阶段完成或失败时都要释放清单。
        struct cubee_list l = {.suffix=suffix[i]};
        int rc = cubee_list_files(&r->dir,&l);
        // 首轮只负责计数，不处理原有隔离文件。
        // 新增隔离与已有项共用同一预算。
        if (!i && (orphan_count = l.size) > 16) rc = -E2BIG;
        for (size_t j = 0; i && !rc && j < l.size; ++j) {
            // 在文件边界响应退出，避免长时间独占介质。
            // 下一轮仍可按相同后缀继续。
            if (atomic_load(&r->stop)) { rc = -ECANCELED; break; }
            if (i == 1) rc = cubee_tomb(&r->dir,l.ids[j]);
            else if (i == 2) {
                // 未发布的临时索引缺少持久化确认。
                // 正式索引始终是恢复的唯一边界。
                char name[64];
                snprintf(name,sizeof(name),"%s.idx.tmp",l.ids[j]);
                rc = cubee_unlink(&r->dir,name);
            } else rc = cubee_orphan(&r->dir,l.ids[j],&orphan_count);
        }
        free(l.ids);
        if (rc) return rc;
    }
    return 0;
}

// 旧索引已持有冻结报告时，只有相应的待发或已发状态仍在才可复用。
// 缺失状态必须从冻结索引重建，不能因为启动命中快照而漏报。
// 缓存命中仍需检查业务发送状态。
// 仅依靠历史摘要无法重建已冻结的完整正文。
static bool cubee_history_reported(struct cubee_directory *d, const struct cubee_history *h)
{
    // 无需业务报告的旧索引可直接复用。
    // 其他索引必须确认已有待发文件或发送记录。
    if (!h->reports) return true;
    struct cubee_file_stamp stamp;
    char path[64];
    snprintf(path,sizeof(path),"%s.sent",h->id);
    if (!cubee_directory_stamp(d,path,&stamp)) return true;
    snprintf(path,sizeof(path),"%s.event",h->id);
    return !cubee_directory_stamp(d,path,&stamp);
}

// 已发布文件必须严格匹配索引长度。只对 partial 进行逐分片恢复，
// 已完成文件在实际读取对应 GOP 时再核验媒体摘要。
int cubee_store_recover(struct cubee_recorder *r)
{
    // 清除已知中断事务后再获取正式清单。
    // 失败不继续开启采集。
    int rc = cubee_residue(r);
    struct cubee_list l = {0};
    if (!rc) rc = cubee_list_files(&r->dir,&l);
    // 允许少量轮转中间状态超过正常配置数量。
    // 超出恢复余量时不能无界分配历史。
    if (!rc && l.size > r->opt.max_segments+16) rc = -E2BIG;
    size_t cached = 0;
    // 损坏或缺失快照不影响正式恢复。
    // 快照和目录清单只存活到本轮枚举结束。
    struct cubee_history *h = rc ? NULL : cubee_history_load(&r->dir,&cached);
    for (size_t i = 0; !rc && i < l.size; ++i) {
        // 调用者停止时尽快结束目录扫描。
        // 已完成的单项提交可在下次启动时重新识别。
        if (atomic_load(&r->stop)) { rc = -ECANCELED; break; }
        const struct cubee_history *hint = cubee_history_match(&r->dir,l.ids[i],h,cached);
        // 文件戳与报告状态都匹配时复用紧凑项。
        // 否则重新读取完整索引和持久化事实。
        if (hint && cubee_history_reported(&r->dir,hint)) {
            rc = cubee_store_history(r,hint);
            continue;
        }
        struct cubee_index *x = NULL;
        // 索引解析先核对当前物理身份。
        // 错误时不能跳过后继续宣告整卡可写。
        rc = cubee_index_read(&r->dir,l.ids[i],&x);
        if (rc) break;
        struct cubee_file_stamp stamp;
        char name[64];
        snprintf(name,sizeof(name),"%s.mp4",x->id);
        // 通过媒体名称区分部分文件与正式文件。
        // 文件存在但无法访问不能走缺失分支。
        rc = cubee_directory_stamp(&r->dir,name,&stamp);
        if (rc == -ENOENT) {
            // 部分文件可能在提交过程中接管索引。
            // 这里只释放未移交的部分。
            rc = cubee_partial(r,&x);
            cubee_index_free(x);
            continue;
        }
        // 正式媒体必须完整且与索引大小一致。
        // 恢复缺失的待发文件后再记入可回收历史。
        if (!rc && (!x->complete || stamp.size != (int64_t)x->bytes)) rc = -EBADMSG;
        if (!rc) rc = cubee_publish_report(&r->dir,x);
        if (!rc) rc = cubee_store_remember(r,x);
        cubee_index_free(x);
    }
    free(l.ids);
    free(h);
    // 正式成员恢复完毕后重建活动触发。
    // 先合并退役证据，再结束上次未完成的逻辑事件。
    if (!rc) rc = cubee_store_recover_trigger(r);
    if (!rc) rc = cubee_retired_recover(r);
    if (!rc && r->w.facts) rc = cubee_store_close_event(r);
    // 重建成功后允许刷新加速快照。
    // 失败时保持正式文件供下一次重试。
    if (!rc) cubee_history_sync(r,true);
    return rc;
}

// 删除前核验真实 FAT 卷号。卡满时允许删除，不触发自动挂载或修复。
const char *cubee_recording_check_deletion(const struct cubee_storage_options *o, const char *volume)
{
    struct cubee_directory dir;
    // 删除需要支持已经写满的卡。
    // 许可检查仍要求当前卷可识别。
    if (!o || !volume || cubee_storage_open(o,true,&dir)) return "STORAGE_UNAVAILABLE";
    const char *result = !*dir.volume_id ? "STORAGE_UNAVAILABLE" :
        strcasecmp(volume,dir.volume_id) ? "VOLUME_MISMATCH" : "";
    return cubee_directory_close(&dir) ? "IO_ERROR" : result;
}

// 按逻辑身份删除全部已经完成的成员，活动事件和当前写入段不可删除。
// 删除单个成员后目录会向前压紧，下一次仍检查当前位置。
// 外部调用必须持有当前写者的存储锁。
// 这里只处理已经完成身份校验的逻辑录像。
static const char *cubee_delete_locked(struct cubee_recorder *r, const char *volume, const char *id)
{
    // 每次执行都重新检查挂载身份。
    // 卷号比较忽略十六进制大小写。
    if (!*r->dir.volume_id || cubee_directory_check(&r->dir)) return "STORAGE_UNAVAILABLE";
    if (strcasecmp(r->dir.volume_id,volume)) return "VOLUME_MISMATCH";
    // 活动物理段与尚未产生媒体的事件都禁止删除。
    // 避免破坏仍在增长的索引。
    if ((r->x && EQ(r->x->logical,id)) || (r->w.facts && EQ(r->w.facts->logical,id))) return "RECORDING_ACTIVE";
    // 同一逻辑事件可能包含多个物理成员。
    // 回收后当前位置会变成下一项，不再额外递增。
    for (size_t i = 0; i < r->size;) {
        if (!EQ(r->history[i].logical,id)) { ++i; continue; }
        if (cubee_store_collect(r,(unsigned)i)) return "IO_ERROR";
    }
    return "";
}

// 停录时临时取得同一把写锁，先复核卷号，再恢复未完成的操作。
const char *cubee_recording_delete(const struct cubee_recording_options *o, struct cubee_recorder *r,
                                   const char *volume, const char *id)
{
    // 业务请求不得把任意物理名称作为删除目标。
    // 缺失参数时不打开卡目录。
    if (!volume || !o || !cubee_logical(id)) return "IO_ERROR";
    // 活动写者共享现有目录与历史。
    // 重试期间只能返回不可用，禁止并发重建。
    if (r) {
        pthread_mutex_lock(&r->store_mutex);
        const char *result = r->status ? "IO_ERROR" : cubee_delete_locked(r,volume,id);
        pthread_mutex_unlock(&r->store_mutex);
        return result;
    }
    r = calloc(1,sizeof(*r));
    // 没有活动写者时建立临时状态。
    // 该路径只承担恢复与删除，不开启媒体。
    if (!r) return "IO_ERROR";
    r->opt = *o;
    r->fd = -1;
    atomic_init(&r->stop,false);
    // 先核对目标卷，再允许任何恢复写入。
    // 错误卷不应改变目录内容。
    if (cubee_storage_open(&o->storage,true,&r->dir)) { free(r); return "STORAGE_UNAVAILABLE"; }
    const char *result = !*r->dir.volume_id ? "STORAGE_UNAVAILABLE" :
        strcasecmp(r->dir.volume_id,volume) ? "VOLUME_MISMATCH" : "";
    if (!*result) {
        // 临时写者也必须独占设备目录。
        // 恢复完成后复用相同的按身份回收逻辑。
        r->lock = cubee_directory_lock(&r->dir);
        if (r->lock < 0 || cubee_store_recover(r)) result = "IO_ERROR";
        else result = cubee_delete_locked(r,volume,id);
        // 失败路径可能仍有临时媒体句柄。
        // 文件应在释放进程间锁之前关闭。
        if (r->fd >= 0 && close(r->fd)) result = "IO_ERROR";
        if (r->lock >= 0 && close(r->lock)) result = "IO_ERROR";
    }
    // 关闭失败需要反映到最终业务结果。
    // 临时上下文和索引始终由本次调用释放。
    if (cubee_directory_close(&r->dir)) result = "IO_ERROR";
    cubee_index_free(r->x);
    cubee_index_free(r->w.facts);
    free(r->history);
    free(r);
    return result;
}
