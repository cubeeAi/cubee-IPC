// 对外采用逻辑身份；物理路径只由校验通过的本地索引确定。
#include "paths.h"
#include "history.h"

// 同一逻辑事件可以横跨多个物理文件。连续模式下重号不能选取任一副本。
// 按文件名顺序追加。
// 不同物理段之间可存在间断。
// 时间重叠超过毫秒精度则不能建立单调回放时钟。
int cubee_member_append(struct cubee_members *m, const struct cubee_index *x)
{
    bool event = EQ(x->mode,"events");
    // 同一逻辑身份不能同时指向事件与连续录像。
    // 限制临时尾部成员数量以覆盖轮转窗口。
    if (m->n && (!event || !m->p[0].event || m->p[m->n-1].end-x->start >= 1000)) return -EBADMSG;
    if (m->n >= MAX_HISTORY+16) return -E2BIG;
    // 只有实际命中的成员才占用列表容量。
    // 内存分配失败后仍由调用者释放旧列表。
    if (m->n == m->cap) {
        size_t cap = m->cap ? 2*m->cap : 4;
        void *p = realloc(m->p,cap*sizeof(*m->p));
        if (!p) return -ENOMEM;
        m->p = p;
        m->cap = cap;
    }
    struct cubee_member *v = &m->p[m->n++];
    strcpy(v->id,x->id);
    // 先假设媒体全段连续。
    // 遇到首个缺口时冻结头部范围。
    // 每个后续缺口都更新尾部起点。
    v->start = v->tail_start = x->start;
    v->end = v->head_end = x->end;
    v->event = event;
    for (unsigned i = 1; i < x->count; ++i) {
        const struct cubee_part *p = &x->parts[i];
        if (cubee_contiguous(p[-1].end,p->start)) continue;
        if (v->tail_start == v->start) v->head_end = v->start+p[-1].end;
        v->tail_start = v->start+p->start;
    }
    return 0;
}

// 捕获扫描前后的事件发布标记。若期间发生新的逻辑提交，不能返回旧的部分成员。
// 保留有限重试次数，目录一直变化时让上层报告资源繁忙。
// 该入口不接受任意路径作为回放目标。
// 先检查业务身份再读取目录。
// 只以正式发布的索引作为定位依据。
int cubee_members_find(struct cubee_directory *dir, const char *id, struct cubee_members *out)
{
    if (!cubee_logical(id)) return -ENOENT;
    // 每轮都取同一挂载下的新目录。
    // 重试时复用已经分配的空间。
    for (int pass = 0; pass < 3; ++pass) {
        struct cubee_list l = {0};
        char before[37], after[37], active[37];
        int rc = cubee_marker(dir,"last-event",before);
        if (!rc) rc = cubee_marker(dir,"active-event",active);
        // 有活动标记时中间段不对外开放。
        // 即使早期文件已经完成也需等待事件结束。
        if (!rc && EQ(active,id)) return -ENOENT;
        if (!rc) rc = cubee_list_files(dir,&l);
        size_t cached = 0;
        struct cubee_history *h = rc ? NULL : cubee_history_load(dir,&cached);
        out->n = 0;
        for (size_t i = 0; !rc && i < l.size; ++i) {
            // 非目标身份且两份文件戳都未改变时，不再解析整份旧索引。
            // 命中的目标始终重读正式索引，不能只靠快照授予读取资格。
            const struct cubee_history *hint = cubee_history_match(dir,l.ids[i],h,cached);
            if (hint && !EQ(hint->logical,id)) continue;
            struct cubee_index *x = NULL;
            rc = cubee_index_read(dir,l.ids[i],&x);
            // 扫描和读取之间允许正常回收。
            // 损坏索引与文件不存在必须区别处理。
            if (rc == -ENOENT) { rc = 0; continue; }
            if (rc) break;
            // 未完成的事件成员没有正式可播保证。
            // 连续段是否可播放由调用方进一步确认。
            if (EQ(x->logical,id) && (!EQ(x->mode,"events") || (x->complete && x->count)))
                rc = cubee_member_append(out,x);
            cubee_index_free(x);
        }
        free(h);
        free(l.ids);
        if (!rc) rc = cubee_marker(dir,"last-event",after);
        if (rc) return rc;
        // 发布标记没有推进才能交付结果。
        // 找不到成员时不构造空播放会话。
        if (EQ(before,after)) return out->n ? 0 : -ENOENT;
    }
    return -E2BIG;
}
