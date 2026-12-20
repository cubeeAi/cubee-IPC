// 本地回放按一个已验证的 GOP 推进。借用帧不向外暴露卡上路径。
#include "paths.h"
#include "mp4.h"
#include "cubee_video.h"

// 跨文件时保留逻辑时钟，只替换当前索引、参数集和一个分片缓冲。
// 每个会话独占该对象。
// 禁止交叉调用 next 和 close。
// 定位失败时仍由打开者清理。
struct cubee_playback_reader {
    struct cubee_directory dir;
    // 成员顺序按 UTC 排列。
    // 相同身份的跨度只在本次会话内固定。
    struct cubee_members path;
    size_t member;
    // 索引只指向当前成员。
    // 初始化参数与其同步切换。
    struct cubee_index *index;
    struct cubee_parameters params;
    char id[37];
    // part 指向下一次应装载的物理分片。
    // video 与 audio 仅在当前 GOP 有意义。
    unsigned part, video, audio;
    int64_t end;
    struct cubee_recording_range range;
    // chunk 保存原始盒和 AAC 数据。
    // frame 保存重组后的 Annex B 视频。
    uint8_t *chunk, *frame;
    // 已失败的切片装载可能释放前一组样本。
    // 错误成为本次会话的终态，禁止再次读取部分解析的样本。
    const char *failure;
    struct cubee_gop gop;
};

// 当前分片向前后扩展，遇到实际缺口立即停止。
// 相邻成员的首尾覆盖已经在目录定位时记录，无需重复打开完整索引。
// 从当前 GOP 向两端计算连续范围。
// 跨文件时必须先到达当前文件边界。
// 不能越过任何物理段内部的缺口。
static struct cubee_recording_range cubee_coverage(struct cubee_playback_reader *r)
{
    const struct cubee_index *x = r->index;
    unsigned first = r->part, last = r->part;
    // 向前匹配上一分片的真实尾点。
    // 后续方向使用对称的判断。
    while (first && cubee_contiguous(x->parts[first-1].end,x->parts[first].start)) --first;
    while (last+1 < x->count && cubee_contiguous(x->parts[last].end,x->parts[last+1].start)) ++last;
    int64_t start = x->start+x->parts[first].start, end = x->start+x->parts[last].end;
    // 上一个成员只有尾段与当前区间连接。
    // 其内部有缺口时停止向前扩展。
    for (size_t i = r->member; !first && i; --i) {
        struct cubee_member *m = &r->path.p[i-1];
        if (!cubee_contiguous(m->end,start)) break;
        start = m->tail_start;
        if (start != m->start) break;
    }
    // 下一个成员只合入首段的可见覆盖。
    // 首段之后的空白不能成为当前播放范围。
    for (size_t i = r->member+1; last+1 == x->count && i < r->path.n; ++i) {
        struct cubee_member *m = &r->path.p[i];
        if (!cubee_contiguous(end,m->start)) break;
        end = m->head_end;
        if (end != m->end) break;
    }
    // 内部比较保留微秒。
    // 最后一次统一降到平台毫秒精度。
    return (struct cubee_recording_range){start/1000*1000,end/1000*1000};
}

// 不允许跨成员复用初始化块，文件切换时重新核对身份和时间。
// 已经打开的事件失去后续成员时报告已移除，与首次定位失败区分。
// 第一次打开需要报告未找到。
// 已经播放后失去成员则报告移除。
// 两类状态对应不同的恢复流程。
static const char *cubee_select(struct cubee_playback_reader *r, bool first)
{
    struct cubee_member *m = &r->path.p[r->member];
    const char *gone = first ? "RECORDING_NOT_FOUND" : "RECORDING_REMOVED";
    // 上一成员的参数和索引到此失效。
    // 先释放大对象，避免两份历史索引同时驻留。
    cubee_index_free(r->index);
    r->index = NULL;
    int rc = cubee_index_read(&r->dir,m->id,&r->index);
    if (rc) return rc == -ENOENT ? gone : "MEDIA_CORRUPT";
    struct cubee_index *x = r->index;
    // 扫描期间可能发生覆盖或换卡。
    // 再次确认文件身份、时间和状态。
    if (!EQ(r->id,x->logical) || m->start != x->start || m->end != x->end) return "MEDIA_CORRUPT";
    if (!x->complete || !EQ(x->mode,m->event ? "events" : "continuous")) return "UNSUPPORTED_TYPE";
    // 只读取索引指定的初始化区。
    // 分片数据留到实际播放时取得。
    int fd = cubee_media_fd(&r->dir,x);
    if (fd < 0) return gone;
    uint8_t *init = NULL;
    rc = cubee_read_chunk(fd,0,x->init,x->sha,&init);
    if (close(fd) && !rc) rc = -errno;
    // 声明 AAC 时必须有完整的第二条轨道。
    // 旧文件省略视频编码时按 AVC 读取。
    if (!rc) rc = cubee_parse_init(init,x->init,EQ(x->codec,"h265") ? CUBEE_FRAME_H265 : CUBEE_FRAME_H264,
                                    x->audio,&r->params);
    free(init);
    r->part = 0;
    return rc == -ENOTSUP ? "UNSUPPORTED_CODEC" : rc ? "MEDIA_CORRUPT" : NULL;
}

// 每次读取前重新确认正式索引仍在，禁止播放已经进入删除流程的文件。
// 首帧返回前完成容器、分片摘要与轨道时钟核验。
// 首次定位和连续播放使用相同的媒体校验路径。
// 任何一块失败都不交付部分帧。
static const char *cubee_load_gop(struct cubee_playback_reader *r)
{
    // 当前文件内的分片耗尽后才切换成员。
    // 请求终点之前没有可播媒体则返回正常结束。
    if (r->part >= r->index->count) {
        if (r->member+1 >= r->path.n || r->path.p[r->member+1].start >= r->end) return "EOF";
        ++r->member;
        const char *error = cubee_select(r,false);
        if (error) return error;
    }
    struct cubee_index *x = r->index;
    if (r->part >= x->count) return "MEDIA_CORRUPT";
    // 末端按真实请求时间裁剪。
    // 不能为窗口之后的分片额外读取磁盘。
    const struct cubee_part *p = &x->parts[r->part];
    if (x->start+(int64_t)p->start >= r->end) return "EOF";
    if (p->end-p->start > 2*US) return "RESOURCE_LIMIT";
    char name[64];
    // 正式索引是回收过程最先撤销的目录项。
    // 即使媒体尚在也不能继续读取已回收录像。
    snprintf(name,sizeof(name),"%s.idx",x->id);
    int fd = cubee_directory_open(&r->dir,name,false);
    if (fd < 0 || close(fd)) return "RECORDING_REMOVED";
    fd = cubee_media_fd(&r->dir,x);
    if (fd < 0) return "RECORDING_REMOVED";
    // 旧样本借用到本次调用开始。
    // 移动到下一 GOP 后不保留旧的原始媒体字节。
    free(r->chunk);
    r->chunk = NULL;
    int rc = cubee_read_chunk(fd,p->offset,p->length,p->sha,&r->chunk);
    if (close(fd) && !rc) rc = -errno;
    // 校验序号与当前文件的相对时钟。
    // videoOnly 表示此 GOP 未取得完整音频。
    if (!rc) rc = cubee_demux(r->chunk,p->length,r->part+1,p,x->audio && !p->video_only,&r->gop);
    if (rc) return rc == -ENOMEM ? "RESOURCE_LIMIT" : "MEDIA_CORRUPT";
    // 游标推进前按当前分片计算连续区间。
    // 音视频游标重新从零开始。
    r->range = cubee_coverage(r);
    r->video = r->audio = 0;
    ++r->part;
    return NULL;
}

// 毫秒舍入造成的小缝隙计入上一个恢复分片，真实间断返回不可用。
// 授权层只传入业务 ID 和起止时刻。
// 这里不接受路径或任意文件偏移。
// 用户时间统一转换到磁盘微秒时钟。
static const char *cubee_seek(struct cubee_playback_reader *r, int64_t at, int64_t end)
{
    int rc = cubee_members_find(&r->dir,r->id,&r->path);
    if (rc) return rc == -ENOENT ? "RECORDING_NOT_FOUND" :
        rc == -E2BIG || rc == -ENOMEM ? "RESOURCE_LIMIT" : "MEDIA_CORRUPT";
    // 零结束参数代表直到本次快照的逻辑末尾。
    // 超出可见边界时拒绝而不延长授权。
    int64_t last = r->path.p[r->path.n-1].end/1000*1000;
    r->end = end ? end : last;
    if (r->end <= at || r->end > last) return "RANGE_UNAVAILABLE";
    for (size_t i = 0; i < r->path.n; ++i) {
        struct cubee_member *m = &r->path.p[i];
        // 相邻成员之间只有亚毫秒空隙时按同一恢复区间处理。
        // 定位依然要求落在真实成员的外部时间内。
        int64_t stop = m->end;
        if (i+1 < r->path.n && m[1].start > stop && cubee_contiguous(stop,m[1].start)) stop = m[1].start;
        if (at/1000 < m->start/1000 || at/1000 >= stop/1000) continue;
        r->member = i;
        const char *error = cubee_select(r,true);
        if (error) return error;
        const struct cubee_index *x = r->index;
        // 区间按半开规则判定。
        // 刚好位于下一片起点时选择新片。
        for (unsigned j = 0; j < x->count; ++j) {
            int64_t lo = x->start+x->parts[j].start, hi = x->start+x->parts[j].end;
            int64_t next = j+1 < x->count ? x->start+(int64_t)x->parts[j+1].start : stop;
            if (next > hi && cubee_contiguous(hi,next)) hi = next;
            // 命中后立即加载目标 GOP。
            // 若首片损坏则打开失败，不公布虚假的起播位置。
            if (at/1000 >= lo/1000 && at/1000 < hi/1000) {
                r->part = j;
                return cubee_load_gop(r);
            }
        }
    }
    return "RANGE_UNAVAILABLE";
}

// 只有成功完成首个 GOP 校验才移交 reader 和可播范围。
// 非法时间和未知身份分别返回不同业务错误。
// 只有准备完成的 reader 才由调用者接管。
const char *cubee_recording_open_playback(const struct cubee_storage_options *o, const char *id,
    int64_t at, int64_t end, struct cubee_playback_reader **out, struct cubee_playback_info *info)
{
    if (!out || !info || !o || !id || !*id || strlen(id) > 256 || at < UTC_MIN || at >= UTC_MAX) return "BAD_PAYLOAD";
    if (!cubee_logical(id)) return "RECORDING_NOT_FOUND";
    struct cubee_playback_reader *r = calloc(1,sizeof(*r));
    if (!r) return "RESOURCE_LIMIT";
    // 挂载不可用时不尝试自动操作存储。
    // 回放没有恢复或格式化权限。
    if (cubee_storage_open(o,false,&r->dir)) { free(r); return "STORAGE_NOT_READY"; }
    strcpy(r->id,id);
    const char *error = cubee_seek(r,at,end);
    if (error) { cubee_recording_close_playback(r); return error; }
    // position 是实际恢复帧的时间。
    // 请求位置之前的预解码帧由上层决定如何显示。
    *info = (struct cubee_playback_info){r->end,r->index->start+(int64_t)r->gop.pts,r->range,r->index->audio};
    *out = r;
    return NULL;
}

// 每个长度前缀转换为四字节起始码。关键帧从本段参数集恢复。
// 当前样本按长度前缀解析。
// 不得把 mdat 单次读取块当作完整帧。
static int cubee_annex(struct cubee_playback_reader *r, const struct cubee_sample *s, struct cubee_frame *f)
{
    struct cubee_parameters *v = &r->params;
    free(r->frame);
    // 为三个最大参数集及起始码单独预留空间。
    // 样本中的四字节长度与起始码等长。
    uint8_t *p = r->frame = malloc(s->size+3*4100);
    if (!p) return -ENOMEM;
    // 随机访问点必须携带本段恢复参数。
    // 普通预测帧不附加重复参数。
    if (s->key) for (int i = 0; i < 3; ++i) if (v->len[i]) {
        memcpy(p,"\0\0\0\1",4); p += 4;
        memcpy(p,v->data[i],v->len[i]); p += v->len[i];
    }
    // 剩余字节不足长度头时不能读取。
    // 长度为零或越界都阻止继续交付。
    for (unsigned offset = 0; offset < s->size;) {
        if (s->size-offset < 4) return -EBADMSG;
        const uint8_t *in = s->data+offset;
        uint32_t n = ((uint32_t)in[0]<<24) | ((uint32_t)in[1]<<16) | ((unsigned)in[2]<<8) | in[3];
        if (!n || n > s->size-offset-4) return -EBADMSG;
        memcpy(p,"\0\0\0\1",4); p += 4;
        memcpy(p,in+4,n); p += n;
        offset += n+4;
    }
    // 输出为本机统一的访问单元视图。
    // 复用采集层结构检查，避免回放走另一套视频合同。
    f->kind = v->kind;
    f->width = v->width;
    f->height = v->height;
    f->flags = s->key ? CUBEE_FRAME_FLAG_KEYFRAME : 0;
    f->payload = r->frame;
    f->payload_size = (size_t)(p-r->frame);
    return cubee_inspect_video(f,NULL);
}

// 音频取当前视频样本时间窗之前尚未交付的 AAC 帧。
// 跨物理文件后重建相对事件时钟，保留真实缺口。
// 调用者在返回成功前不得使用输出帧。
// 当前视频和关联 AAC 均由 reader 持有。
const char *cubee_recording_next(struct cubee_playback_reader *r, struct cubee_playback_frame *out)
{
    if (!r || !out) return "RECORDING_REMOVED";
    if (r->failure) return r->failure;
    if (!r->index) return "RECORDING_REMOVED";
    struct cubee_gop *g = &r->gop;
    // 仅在整个组交付后读取下一片。
    // 文件边界和逻辑结束由装载函数统一处理。
    if (r->video == g->count) {
        r->failure = cubee_load_gop(r);
        if (r->failure) return r->failure;
    }
    const struct cubee_sample *s = &g->video[r->video];
    int64_t at = r->index->start+g->pts;
    // 授权截止可能落在样本内部。
    // 最后一帧的展示时长不能超出允许范围。
    if (at >= r->end) return "EOF";
    *out = (struct cubee_playback_frame){.at_us=at,.range=r->range};
    out->frame.duration_us = r->end-at < s->duration ? (unsigned)(r->end-at) : s->duration;
    // 本地媒体协议拒绝零时间戳。
    // 加一后仍保持所有样本间距。
    out->frame.timestamp_us = at-r->path.p[0].start+1;
    if (cubee_annex(r,s,&out->frame)) return "MEDIA_CORRUPT";
    // 音频时刻按采样点数换算，不能累计截断后的毫秒时长。
    // 位于下一个视频窗口的样本留待下次返回。
    while (r->audio < g->audio_count) {
        uint64_t pos = g->audio_pts*1000/16;
        if (pos >= g->pts+out->frame.duration_us) break;
        const struct cubee_sample *a = &g->audio[r->audio++];
        out->audio[out->audio_count++] = (struct cubee_playback_aac){r->index->start+(int64_t)pos,a->data,a->size};
        g->audio_pts += 1024;
    }
    // 内部媒体游标使用原始样本时长。
    // 即使最后一帧被裁短也不会重复返回同一帧。
    g->pts += s->duration;
    ++r->video;
    return NULL;
}

// 释放所有借用媒体，归还本次打开的目录描述符。
// 归还所有堆缓冲和固定目录。
// 清理错误由调用者决定是否记录。
int cubee_recording_close_playback(struct cubee_playback_reader *r)
{
    if (!r) return 0;
    int rc = cubee_directory_close(&r->dir);
    cubee_index_free(r->index);
    free(r->frame);
    free(r->chunk);
    free(r->path.p);
    free(r);
    return rc;
}
