// 媒体写入以完整访问单元为入口。一个 GOP 只有在下一个关键帧或显式边界才提交。
#include "runner.h"
#include "cubee_video.h"

// 录制样本独占复制后的数据，原始采集帧在投递调用返回时即可释放。
static void cubee_group_free(struct cubee_gop *g)
{
    // 部分初始化的组也走同一个释放路径。
    // 计数只包含已经接管所有权的样本。
    if (!g) return;
    // 视频和音频分别分配负载。
    // 每个样本只能属于当前队列或某个帧组。
    for (unsigned i = 0; i < g->count; ++i) free(g->video[i].data);
    for (unsigned i = 0; i < g->audio_count; ++i) free(g->audio[i].data);
    free(g);
}

// 丢弃已消费或不连续的音频，后续 GOP 不再引用队列里被释放的样本。
static void cubee_audio_prune(struct cubee_recorder *r, unsigned n)
{
    // 移动前释放队首已过期的样本。
    // 转给媒体的项已置空，释放为空操作。
    for (unsigned i = 0; i < n; ++i) free(r->audio[i].data);
    r->audio_n -= n;
    // 剩余项继续按采集顺序排列。
    // 下一帧只需与队尾时间比较。
    memmove(r->audio,r->audio+n,r->audio_n*sizeof(*r->audio));
}

// 接受 AAC-LC 16 kHz 单声道 ADTS，一帧只允许一个原始数据块。
// 不连续时清空旧队列，不能用前一段声音填补缺口。
static int cubee_audio_push(struct cubee_recorder *r, const struct cubee_frame *f)
{
    // 未授权音频时拒绝缓存麦克风数据。
    // 视频路径不依赖音频是否开启。
    if (!r->opt.audio) return 0;
    const uint8_t *p = f->payload;
    size_t n = f->payload_size;
    // 固定采样率下一帧覆盖六十四毫秒。
    // 同步字、音频档位和声道布局同时验证。
    if (!p || !f->timestamp_us || f->duration_us != 64000 || n < 8 || n > 8192 ||
        p[0] != 255 || (p[1]&246) != 240 || p[2]>>6 != 1 || ((p[2]>>2)&15) != 8 ||
        (p[2]&1) || p[3]>>6 != 1 || (p[6]&3) ||
        n != (size_t)((p[3]&3)*2048+p[4]*8+(p[5]>>5))) return -EBADMSG;
    // 传输头可能额外携带校验字段。
    // 写入容器的只包括原始 AAC 数据。
    unsigned skip = p[1]&1 ? 7 : 9;
    if (n <= skip || n-skip > 768) return -EBADMSG;
    // 队列内部时间按固定步长反推。
    // 缺失采样时不能保留前一时间段的缓存。
    if (r->audio_last && f->timestamp_us != r->audio_last+64000) cubee_audio_prune(r,r->audio_n);
    // 超过排队预算时优先保留较新的声音。
    // 无法完整匹配的旧视频仍可保存。
    if (r->audio_n == COUNT(r->audio)) cubee_audio_prune(r,1);
    uint8_t *data = malloc(n-skip);
    if (!data) return -ENOMEM;
    // 拷贝后输入可由采集方释放。
    // 时长采用音频轨道的采样点单位。
    memcpy(data,p+skip,n-skip);
    r->audio[r->audio_n++] = (struct cubee_sample){data,(unsigned)(n-skip),1024,true};
    r->audio_last = f->timestamp_us;
    return 0;
}

// 仅在音频连续覆盖整个 GOP 时写入第二条轨道，其他情况标记为纯视频分片。
static void cubee_audio_take(struct cubee_recorder *r, struct cubee_gop *g)
{
    if (!r->audio_n) return;
    // 由连续性保证反推队列首个采样时刻。
    // 视频结束时间不属于本次组。
    uint64_t start = r->audio_last-(r->audio_n-1)*64000, end = g->pts+g->duration;
    unsigned first = 0, last;
    // 舍弃早于视频起点的音频。
    // 第一个允许的样本从帧组起点或之后开始。
    while (first < r->audio_n && start+first*64000 < g->pts) ++first;
    last = first;
    // 保留下一组能够使用的声音。
    // 此处只计算区间，暂不转移所有权。
    while (last < r->audio_n && start+last*64000 < end) ++last;
    // 起始允许一帧音频的对齐余量。
    // 末帧必须覆盖视频组的结束时间。
    if (last > first && last-first <= 40 && start+first*64000 <= g->pts+64000 && start+last*64000 >= end) {
        g->audio_pts = start+first*64000;
        for (unsigned i = first; i < last; ++i) {
            // 转移样本描述符而不复制负载。
            // 音频字节也计入预录窗口的容量。
            g->audio[g->audio_count++] = r->audio[i];
            g->bytes += r->audio[i].size;
            r->audio[i].data = NULL;
        }
    }
    // 无论是否取得完整音轨，过期样本都不可用于下一组。
    // 队尾超前数据继续等待。
    cubee_audio_prune(r,last);
}

// 循环淘汰预录帧组。时间及容量都有硬上限，绝不拆分一个 GOP。
static void cubee_pre_pop(struct cubee_window *w)
{
    // 窗口维护当前实际负载字节总和。
    // 释放前先用本组尺寸扣减。
    w->bytes -= w->pre[0]->bytes;
    cubee_group_free(w->pre[0]);
    --w->count;
    // 预录容量固定，保留原顺序便于立即补录。
    // 不产生指向已释放组的有效项。
    memmove(w->pre,w->pre+1,w->count*sizeof(*w->pre));
}

// 不提前到上一个事件已经提交的窗口，避免事件之间重复录制。
static uint64_t cubee_earliest(struct cubee_recorder *r, uint64_t pts)
{
    // 配置使用秒，采集时间使用微秒。
    // 开机初期回溯范围可能超过当前时钟。
    uint64_t span = r->opt.pre_record_sec*US;
    uint64_t first = pts > span ? pts-span : 0;
    // 上一逻辑事件设定的下界优先。
    // 相邻事件不能复用同一预录帧组。
    return first > r->w.floor ? first : r->w.floor;
}

// 活动事件没有媒体时继续等待关键帧；有媒体时按配置至少录完当前物理段。
static int cubee_admit(struct cubee_recorder *r, struct cubee_gop *g)
{
    // 无法从 GOP 中途开始解码。
    // 过早的帧组由调用者统一处理。
    if (r->event && g->pts < r->w.earliest) return 0;
    bool first = !r->w.started;
    // 先确认当前物理文件实际写入成功。
    // 失败时不能据此延长事件展示时间。
    int rc = cubee_store_group(r,g);
    // 不允许提前停录时按媒体起点计算本段最低时长。
    // 未收到新命中的后续段不能反复自我延长。
    if (!rc && r->event && !r->opt.stop_when_inactive && (first || r->w.trigger+r->w.elapsed >= r->x->capture)) {
        uint64_t end = r->x->capture+r->opt.segment_seconds*US;
        if (end > r->w.deadline) r->w.deadline = end;
    }
    return rc;
}

// 先转移所有权再写盘，任何错误都不会让调用方重复释放相同帧组。
static int cubee_flush(struct cubee_recorder *r)
{
    // 取走当前组后立即清空写者指针。
    // 后续发生错误时统一清理不会重复访问。
    struct cubee_gop *g = r->g;
    if (!g) return 0;
    r->g = NULL;
    // 没有可用视频时不能创建只有音频的文件。
    // 选取音频必须基于最终视频时长。
    if (!g->count) { cubee_group_free(g); return 0; }
    cubee_audio_take(r,g);
    // 尚无命中的事件模式不立即写盘。
    // 当前组只可能进入预录或被释放。
    if (r->event && !r->w.facts) {
        struct cubee_window *w = &r->w;
        uint64_t min = cubee_earliest(r,g->pts);
        // 先按时间和数量淘汰，再满足总字节上限。
        // 即使近期全部是大关键帧也不能突破预算。
        while (w->count && (w->count == COUNT(w->pre) || w->pre[0]->pts < min ||
            w->bytes+g->bytes > 4194304)) cubee_pre_pop(w);
        // 禁用预录时直接释放。
        // 单组已超过容量时同样不能拆分保留。
        if (r->opt.pre_record_sec && g->bytes <= 4194304) {
            w->pre[w->count++] = g;
            w->bytes += g->bytes;
        } else cubee_group_free(g);
        return 0;
    }
    // 连续模式与活动事件共用完整组写入。
    // 落盘后不再持有对应帧负载。
    int rc = cubee_admit(r,g);
    cubee_group_free(g);
    return rc;
}

// 正向跳帧可保留同一事件身份，但编解码或时钟发生变化必须关闭逻辑事件。
static int cubee_boundary(struct cubee_recorder *r, const char *reason, bool logical)
{
    // 先完成边界之前的有效组。
    // 任何一步失败都阻止进一步发布逻辑完成标记。
    int rc = cubee_flush(r);
    if (!rc) rc = cubee_store_finish(r,reason);
    // 预录队列不跨编码或时序边界。
    // 此处统一移除旧组以便从下一关键帧重新同步。
    while (r->w.count) cubee_pre_pop(&r->w);
    if (!rc && logical) rc = cubee_store_close_event(r);
    // 完成时保留前一帧时刻作为窗口下限。
    // 设备时钟回拨由输入路径另行清除。
    if (!rc && logical) r->w = (struct cubee_window){.floor=r->previous};
    return rc;
}

// 正常停止也提交合法的最后一个 GOP，错误停止保留最后持久检查点。
int cubee_engine_finish(struct cubee_recorder *r, const char *reason)
{
    // 外部正常结束同时关闭物理段和事件。
    // 无活动事件时逻辑关闭是空操作。
    return cubee_boundary(r,reason,true);
}

// 停止后释放所有未交付资源。只读恢复状态不持有媒体样本。
void cubee_engine_clear(struct cubee_recorder *r)
{
    // 截图任务可能尚在持有写者上下文。
    // 释放图片前必须等待其完成。
    if (r->snapshot_started) cubee_cover_wait(r,true);
    cubee_group_free(r->g);
    // 预录组与当前组互斥拥有样本。
    // 音频队列只释放尚未引用的部分。
    while (r->w.count) cubee_pre_pop(&r->w);
    cubee_audio_prune(r,r->audio_n);
    // 部分索引和触发标记拥有各自的动态字段。
    // 媒体关闭并不会自动回收这些对象。
    cubee_index_free(r->x);
    cubee_index_free(r->w.facts);
    free(r->init);
    free(r->jpeg);
    free(r->history);
}

// 没有可用 IDR 时最多再等待两秒，仍保留触发事实。
static bool cubee_ending(struct cubee_recorder *r, uint64_t pts)
{
    // 事件未开始时没有需要关闭的窗口。
    // 已达到尾录时长后再判断首帧是否就绪。
    struct cubee_window *w = &r->w;
    // 当前组即使尚未刷盘也能作为有效首组。
    // 没有任何可用组时等待一次有限的关键帧响应。
    return w->facts && pts >= w->deadline && (w->started || (r->g && r->g->pts >= w->earliest) ||
        pts >= w->trigger+2*US);
}

// 消费不晚于当前视频的命中，按类别独立限制重复请求关键帧。
// 取出命中后立即释放检测锁，刷盘期间分析线程仍可收集新观察。
static int cubee_advance(struct cubee_recorder *r, uint64_t pts, int64_t utc, bool key)
{
    // 写者持有窗口，检测线程只可更新共享时间轴。
    // 下面只在摘取命中时进入时间轴临界区。
    struct cubee_window *w = &r->w;
    struct cubee_timeline *t = &r->timeline;
    int rc = 0;
    for (;;) {
        pthread_mutex_lock(&r->timeline_mutex);
        // 采集可能领先于排队中的视频。
        // 未来命中必须等待对应视频到达。
        if (!t->count || t->hits[t->head].pts > pts) {
            pthread_mutex_unlock(&r->timeline_mutex);
            break;
        }
        // 复制一个命中后再推进环形队列。
        // 随后提交目录时不保留共享引用。
        struct cubee_hit hit = t->hits[t->head];
        t->head = (t->head+1)%32;
        --t->count;
        pthread_mutex_unlock(&r->timeline_mutex);
        // 配置关闭会清除已排队的相关许可。
        // 晚于事件结束但指向旧时钟的命中不能重开窗口。
        if (!hit.mask || hit.pts < w->floor) continue;
        // 严格晚于尾录截止的命中属于新事件。
        // 恰好落在截止点时允许延伸。
        if (hit.pts > w->deadline && cubee_ending(r,hit.pts)) {
            if ((rc = cubee_engine_finish(r,"event_end"))) return rc;
            w->floor = hit.pts;
        }
        // 首次命中创建可恢复事实。
        // 尚无视频时每次更新都需保留最新的触发边界。
        bool opening = !w->facts;
        if (!w->started) {
            // 按当前帧的观察时间反推命中 UTC。
            // 不能把排队延迟计为录像内容。
            if ((rc = cubee_store_trigger(r,hit.pts,utc-(int64_t)(pts-hit.pts)))) return rc;
        } else w->elapsed = hit.pts-w->trigger;
        // 仅第一次打开窗口时消耗预录。
        // 后续命中沿用已写入的文件和时间锚点。
        if (opening) {
            w->earliest = cubee_earliest(r,hit.pts);
            while (w->count) {
                // 按原有时间顺序提交已缓存的完整组。
                // 失败时保留尚未移交的帧供清理。
                if ((rc = cubee_admit(r,w->pre[0]))) return rc;
                cubee_pre_pop(w);
            }
        }
        // 零尾录仍需覆盖当前检测采样周期。
        // 非零配置按最新命中顺延。
        uint64_t limit = hit.pts+(r->opt.post_record_sec ? r->opt.post_record_sec*US : 750000);
        if (!r->opt.stop_when_inactive && r->x && r->x->capture+r->opt.segment_seconds*US > limit)
            limit = r->x->capture+r->opt.segment_seconds*US;
        // 同一事件内截止时间只前进不回退。
        // 重触发冷却只影响请求关键帧的频率。
        if (limit > w->deadline) w->deadline = limit;
        bool request = false;
        // 每个目标类别的冷却时钟独立。
        // 多个目标同时满足要求也只发一次请求。
        for (unsigned i = 0; i < 4; ++i) if ((hit.mask&(1u<<i)) &&
            (!w->last[i] || hit.pts-w->last[i] >= (uint64_t)r->opt.retrigger_sec*US)) {
            w->last[i] = hit.pts;
            request = true;
        }
        // 已有满足窗口的关键帧时无需重复请求。
        // 避免事件开启后干扰直播编码器。
        if (request && !key && !w->started && (!r->g || r->g->pts < w->earliest))
            cubee_capture_idr(r->capture);
    }
    // 先消费当前视频时刻的全部允许命中。
    // 持续目标可在关闭前延长窗口。
    if (cubee_ending(r,pts)) rc = cubee_engine_finish(r,"event_end");
    return rc;
}

// 识别三字节和四字节起始码，完整性由采集层的 AU 检查先行保证。
static unsigned cubee_nal(const uint8_t *p, unsigned n, unsigned offset, unsigned *start)
{
    // 从上一单元正文起点开始搜索。
    // 返回的是下一起始码前的样本边界。
    for (unsigned i = offset; i+2 < n; ++i) {
        if (!p[i] && !p[i+1] && p[i+2] == 1) {
            // 输出参数指向下一个有效 NAL 头。
            // 四字节码需从前一个单元扣除额外零字节。
            *start = i+3;
            return i > offset && !p[i-1] ? i-1 : i;
        }
    }
    // 尾端没有后继起始码。
    // 调用者按剩余长度取得最终单元。
    *start = n;
    return n;
}

// 录像样本使用四字节大端长度，参数集和 AUD 不写入样本。
// 长度为三字节起始码的输入可能扩展，写入前再检查总预算。
static int cubee_split(const struct cubee_frame *f, struct cubee_parameters *v, struct cubee_sample *s)
{
    // 图像尺寸来自完整访问单元。
    // 关键帧还需对参数集进行独立检查。
    v->kind = f->kind;
    v->width = f->width;
    v->height = f->height;
    bool hevc = f->kind == CUBEE_FRAME_H265;
    const uint8_t *p = f->payload;
    unsigned n = f->payload_size, at;
    // 样本标记和展示时长对整个访问单元有效。
    // 不能以单个 NAL 替代输入帧。
    s->key = !!f->flags;
    s->duration = f->duration_us;
    // 每个最短三字节起始码至少带一个负载字节。
    // 为扩展到四字节长度留出容量。
    s->data = malloc(n+n/4+4);
    if (!s->data) return -ENOMEM;
    // 首次扫描跳过最前面的起始码。
    // 其后解析到输入末尾为止。
    cubee_nal(p,n,0,&at);
    while (at < n) {
        unsigned next;
        // 不允许起始码之间形成空单元。
        // 类型取法由当前视频编码决定。
        unsigned length = cubee_nal(p,n,at,&next)-at;
        if (!length) return -EBADMSG;
        unsigned type = hevc ? (p[at]>>1)&63 : p[at]&31;
        // HEVC 的 VPS 使用槽零。
        // AVC 和 HEVC 的 SPS、PPS 共享其余两个槽位。
        unsigned slot = hevc ? type-32 : type-6;
        if (slot < 3 && (hevc || slot)) {
            // 参数集进入初始化块，不计入视频样本长度。
            // 拷贝前按单个槽位检查上限。
            if (length > 4096) return -EFBIG;
            v->len[slot] = length;
            memcpy(v->data[slot],p+at,length);
        } else if (type != (hevc ? 35u : 9u)) {
            // 同时满足媒体样本预算和实际分配长度。
            // 失败时由调用者释放已分配的样本。
            if (length+4 > 524288-s->size || s->size+length+4 > n+n/4+4) return -EFBIG;
            uint8_t *dest = s->data+s->size;
            // 容器使用网络字节序长度前缀。
            // 正文保留原始编码字节。
            for (unsigned j = 0; j < 4; ++j) dest[j] = (uint8_t)(length>>(24-j*8));
            memcpy(dest+4,p+at,length);
            s->size += length+4;
        }
        at = next;
    }
    // 仅含参数集或分隔符的输入不可播放。
    // 调用者负责销毁没有接管的缓冲。
    return s->size ? 0 : -EBADMSG;
}

// 初始化参数改变时先关闭旧文件，预录队列不可混入另一套参数集。
static int cubee_key(struct cubee_recorder *r, const struct cubee_parameters *p, uint64_t pts, int64_t utc)
{
    // 上一帧组必须在替换参数前刷出。
    // 初始化块和组内视频使用相同编码描述。
    int rc = cubee_flush(r);
    if (rc) return rc;
    uint8_t *init;
    unsigned len;
    // 新参数先独立生成可用的初始化块。
    // 失败时仍由旧写者负责回收原块。
    if ((rc = cubee_make_init(p,r->opt.audio,&init,&len))) return rc;
    if (r->init && (r->init_len != len || memcmp(r->init,init,len))) {
        // 同种编码的参数变化只需物理分段。
        // 跨编码变化还要结束逻辑事件。
        bool old_hevc = !!memmem(r->init,r->init_len,"hvcC",4);
        bool changed = old_hevc != (p->kind == CUBEE_FRAME_H265);
        rc = cubee_boundary(r,changed ? "video_codec_change" : "codec_change",changed);
    }
    // 完成边界处理后替换初始化块。
    // 失败也只留下一个归写者管理的指针。
    free(r->init);
    r->init = init;
    r->init_len = len;
    if (rc) return rc;
    // 每个已验证关键帧打开一个独立组。
    // 后续非关键帧只能加入这里建立的组。
    r->g = calloc(1,sizeof(*r->g));
    if (!r->g) return -ENOMEM;
    r->g->pts = pts;
    // 首个有效关键帧将单调采集时钟绑定到 UTC。
    // 之后使用相对时差，避免把接收抖动写入媒体。
    if (!r->anchor) { r->anchor = pts; r->utc = utc; }
    r->g->utc = r->utc+(int64_t)(pts-r->anchor);
    // 可能开启新文件时尽早请求截图。
    // 截图线程失败不应丢弃合法主码流。
    if (!r->x || pts-r->x->capture >= (uint64_t)r->opt.segment_seconds*US) {
        int cover = cubee_cover_schedule(r,pts);
        if (cover) fprintf(stderr,"recording snapshot start failed (%d)\n",cover);
    }
    return 0;
}

// 两种录像模式均在视频追上检测 PTS 后交付，不等 IDR、切段、落盘或上传。
// 时间轴锁只保护取件。写者独占窗口、逻辑身份及时间锚点。
static void cubee_deliver_notices(struct cubee_recorder *r,uint64_t pts,int64_t observed)
{
    if (!r->opt.notify) return;
    struct cubee_timeline *t = &r->timeline;
    struct cubee_notice batch[COUNT(t->notices)];
    pthread_mutex_lock(&r->timeline_mutex);
    unsigned n = 0;
    while (n < t->waiting && t->notices[n].pts <= pts) ++n;
    if (n) {
        memcpy(batch,t->notices,n*sizeof(*batch));
        t->waiting -= n;
        memmove(t->notices,t->notices+n,t->waiting*sizeof(*batch));
    }
    pthread_mutex_unlock(&r->timeline_mutex);
    for (unsigned i = 0; i < n; ++i) {
        struct cubee_notice *v = &batch[i];
        // 新事件沿用 store_trigger 的反推规则，已有窗口从首个触发点换算。
        // 全时录像按同一 IDR 锚点换算，跨段临界位置不猜测下一段身份。
        if (observed < UTC_MIN || observed > UTC_MAX || pts-v->pts > (uint64_t)(observed-UTC_MIN)) continue;
        int64_t at = observed-(int64_t)(pts-v->pts);
        const struct cubee_index *x = r->event ? r->w.facts : r->x;
        if (!r->event && r->anchor && v->pts >= r->anchor)
            at = r->utc+(int64_t)(v->pts-r->anchor);
        const char *id = "";
        if (x && v->pts >= x->capture) {
            uint64_t delta = v->pts-x->capture;
            // 事件窗口可跨文件。全时即将切段时，尚未提交的 GOP 不保证归属原文件。
            bool known = r->event ? v->pts <= r->w.deadline :
                delta < r->opt.segment_seconds*US && x->count < MAX_PARTS &&
                x->marks < 96 && x->bytes <= MAX_FILE-MAX_GOP;
            if (known && delta <= (uint64_t)(UTC_MAX-x->start)) {
                id = x->logical;
                at = x->start+(int64_t)delta;
            }
        }
        char occurred[25];
        if (!cubee_iso(occurred,at)) r->opt.notify(r->opt.notice_context,v,occurred,id);
    }
}

// 时钟跳变、序号缺失和陈旧帧都会触发恢复。只有完整 IDR 才能解除等待。
// 开启音频时使用相邻视频 PTS 修正上一帧时长，避免音画逐帧漂移。
int cubee_engine_push(struct cubee_recorder *r, const struct cubee_capture_frame *input)
{
    const struct cubee_frame *f = &input->frame;
    // 音频使用独立协议和时钟检查。
    // 只有视频需要执行以下时序及关键帧处理。
    if (f->kind == 9) return cubee_audio_push(r,f);
    // 限制单帧持续时间和原始字节数。
    // 检查访问单元实际结构及关键帧标志。
    if (!f->timestamp_us || f->timestamp_us > INT64_MAX || !f->duration_us ||
        f->duration_us > US || f->payload_size > 524288 || cubee_inspect_video(f,NULL)) return -EBADMSG;
    // 采集层提供真实入队时刻。
    // 缺省观察时刻才使用当前写者时间。
    int64_t now = cubee_record_now(), observed = input->observed_us ? input->observed_us : now;
    uint64_t pts = f->timestamp_us;
    // 长时间滞留的帧不能继续触发事件。
    // 时间差和序号两者都能证明输入不连续。
    bool stale = now-observed > 4*US;
    bool gap = r->previous && (pts <= r->previous || pts-r->previous > r->duration*3/2 ||
        (input->sequence && r->sequence && input->sequence != r->sequence+1));
    // 比较观察时刻和已有采集锚点的预测值。
    // 显著偏移说明原时间换算不能继续使用。
    bool clock = r->anchor && (pts < r->anchor || pts-r->anchor > (uint64_t)UTC_MAX ||
        llabs(observed-r->utc-(int64_t)(pts-r->anchor)) > 2*US);
    int rc = 0;
    // 根据首个可判定原因封闭当前文件。
    // 只有时序仍向前时才允许续接原逻辑事件。
    if (gap || stale || clock) {
        rc = cubee_boundary(r,stale ? "stale_input" : clock ? "clock_change" : "input_gap",
                            stale || clock || pts <= r->previous);
        if (rc) return rc;
        // 分段后向媒体服务请求新的解码起点。
        // 采集时钟回拨时同时废弃原锚点。
        cubee_capture_idr(r->capture);
        if (clock || pts <= r->previous) r->anchor = 0;
        // 后退的时钟不能与旧检测观察比较。
        // 清理已封闭边界、历史目标和触发限制。
        if (pts < r->previous) {
            pthread_mutex_lock(&r->timeline_mutex);
            r->timeline.observed = r->timeline.sealed = 0;
            r->timeline.waiting = r->timeline.marks = r->timeline.count = 0;
            memset(r->timeline.active,0,sizeof(r->timeline.active));
            pthread_mutex_unlock(&r->timeline_mutex);
            r->w.floor = 0;
        }
    }
    // 仅在同一连续时钟内修正上一样本时长。
    // 关键帧到来前也应先完成此修正。
    if (r->opt.audio && r->g && r->g->count && !gap && !clock) {
        unsigned delta = (unsigned)(pts-r->previous);
        struct cubee_sample *last = &r->g->video[r->g->count-1];
        r->g->duration = r->g->duration-last->duration+delta;
        last->duration = delta;
    }
    // 即使下一步丢弃当前帧也记录序号。
    // 避免同一处缺失被连续判断为新断流。
    r->previous = pts;
    r->sequence = input->sequence;
    r->duration = f->duration_us;
    if (stale) return 0;
    // 在触发落盘前完成交付，未分配的录像号由后续检测索引关联。
    cubee_deliver_notices(r,pts,observed);
    bool key = !!f->flags;
    // 触发窗口可能决定先结束前段。
    // 任意分段之后都必须等待可解码的关键帧。
    if (r->event && (rc = cubee_advance(r,pts,observed,key))) return rc;
    if (!r->g && !key) return 0;
    struct cubee_parameters params = {0};
    struct cubee_sample sample = {0};
    // 组装样本在校验参数之前进行。
    // 尚未交给帧组时所有失败均由此处释放。
    rc = cubee_split(f,&params,&sample);
    if (!rc && key) rc = cubee_parameters_check(&params);
    if (!rc && key) rc = cubee_key(r,&params,pts,observed);
    if (rc) { free(sample.data); return rc; }
    struct cubee_gop *g = r->g;
    // 分片数量、负载和实际持续时间同时受限。
    // 写入之前先判断新增样本是否能被完整容纳。
    if (g->bytes+sample.size > MAX_GOP || g->count == MAX_SAMPLES ||
        pts-g->pts+sample.duration > 2*US || g->duration+sample.duration > 2*US) {
        // 无法接收的样本不得加入部分文件。
        // 保留已有有效媒体并请求下一次恢复帧。
        free(sample.data);
        cubee_capture_idr(r->capture);
        return cubee_boundary(r,"gop_budget",false);
    }
    // 所有检查成功后帧组接管样本内存。
    // 累计时长决定对应音频可用范围。
    g->video[g->count++] = sample;
    g->bytes += sample.size;
    g->duration += sample.duration;
    return 0;
}
