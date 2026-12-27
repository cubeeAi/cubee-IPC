// 检测工作者只与媒体服务的分析控制接口交互，不持有录像目录锁。
// 网络属性使用原始百分比，控制请求仅传入设备侧标定档位与接续门槛。
#include "runner.h"
#include <mbedtls/sha256.h>
#include <fcntl.h>
#include <sys/stat.h>

// 空间轨迹使用原图万分比脚点。规则状态保留滞回带以外的最后位置。
// 候选框已由媒体层映射回原始画面。
// 所有坐标在反序列化时检查范围。
struct cubee_box {
    // 位置取底边中点，用于人员脚点和车辆接地位置。
    // 宽高参与轨迹匹配；宠物判区时另由高度还原框中心。
    int x, y, w, h;
    // 分数以整数百分比表示。
    // 类型编号与媒体响应保持一致。
    unsigned type, score;
};
// 零表示还未取得稳定一侧。
// 只有离开边界带才保存对应的坐标。
struct cubee_side { int side, x, y; };
// 每条轨迹只属于当前采样线程。
// 切换策略或采样间隔过大时整体废弃。
struct cubee_track {
    struct cubee_box box;
    // 多条安装规则分别记忆边界状态。
    // 同一个目标允许同时命中多条规则。
    struct cubee_side side[4];
    uint64_t pts;
    // 低三位依次保存最近三次观察。
    // 未关联到候选时也推进投票窗口。
    unsigned votes;
    // 首次出现的候选先跟踪再确认。
    // 确认前出现的越界保留到确认时处理。
    bool single, confirmed, crossed[4];
};

// 一次最多 32 个候选，额外保存一轮未命中的候选。
// 自适应门槛只影响新轨迹，不能中断已确认的检测过程。
struct cubee_filter {
    // 两组固定数组分别表示上次和本次结果。
    // 新框关联时不能读到同一帧的其他新框。
    struct cubee_track tracks[64], next[64];
    // 各类别分别累计孤立候选和干净周期。
    // 帧差不需要创建空间轨迹。
    unsigned count, samples, flashes[5], clean[5], motion;
    bool strict[5], strong;
    uint64_t pts;
};
// 编号零保留给非法输入。
// 其余顺序决定分析请求位图和报告目标名称。
static const char *const cubee_targets[] = {"","person","vehicle","pet","motion"};

// 检测模型属于板载固件。首次使用物体检测时以流式摘要核对固定版本。
// 帧差模式不需要打开模型，错误不会退回 TF 路径。
static int cubee_model(void)
{
    // 固定摘要与设备支持的模型版本配套。
    // 只用于确认板载模型完整性。
    static const uint8_t expected[32] = {
        0x70,0xb7,0x87,0xfb,0xaa,0xae,0xa9,0x57,0xe8,0x41,0x28,0x18,0xd3,0x9c,0x50,0x1c,
        0xb7,0xb4,0x29,0xcf,0xba,0xe6,0x2f,0x2e,0x3a,0x85,0x18,0xd1,0x45,0xfb,0x5e,0x5d};
    // 拒绝通过软链接转向可更换介质。
    // 失败向配置调用方返回系统错误。
    int fd = open("/etc/cubee/models/recording-640.om",O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (fd < 0) return -errno;
    struct stat st;
    // 先拒绝目录、特殊文件和长度不符的模型。
    // 读取上界由已核验的文件长度决定。
    int rc = fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size != 7547906 ? -EBADMSG : 0;
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    if (!rc && mbedtls_sha256_starts(&ctx,0)) rc = -EIO;
    // 工作缓冲不随模型大小增长。
    // 每一轮只保留当前读取块。
    uint8_t buffer[8192], digest[32];
    for (off_t pos = 0; !rc && pos < st.st_size;) {
        unsigned len = st.st_size-pos < 8192 ? (unsigned)(st.st_size-pos) : 8192;
        rc = cubee_record_read(fd,buffer,len,pos);
        if (!rc && mbedtls_sha256_update(&ctx,buffer,len)) rc = -EIO;
        pos += len;
    }
    // 读满后才允许比对最终结果。
    // 失败同样释放摘要上下文和文件。
    if (!rc && (mbedtls_sha256_finish(&ctx,digest) || memcmp(digest,expected,32))) rc = -EBADMSG;
    mbedtls_sha256_free(&ctx);
    if (close(fd) && !rc) rc = -errno;
    return rc;
}

// 多次选择同一类型只占用一个位。允许空数组清除分析许可。
static unsigned cubee_mask(const struct cubee_detection_settings *s)
{
    // 禁用通道不继承上一次的类别。
    // 只有平台列出的名称能设置分析位。
    unsigned mask = 0;
    if (s->present && s->enabled) for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 1; j <= 4; ++j)
            if (EQ(s->types[i],cubee_targets[j])) mask |= 1u<<(j-1);
    return mask;
}

// 近邻关联要求类别相同、尺寸相差不超过两倍，并且双向唯一。
static int cubee_distance(struct cubee_box a, struct cubee_box b)
{
    // 不相容目标返回大于允许范围的距离。
    // 有效坐标受万分比限制，平方和不会超出有符号整型。
    if (a.type != b.type || a.w > 2*b.w || b.w > 2*a.w || a.h > 2*b.h || b.h > 2*a.h) return 1<<30;
    // 排序仅比较距离大小。
    // 用平方避免每次匹配引入开方。
    int dx = a.x-b.x, dy = a.y-b.y;
    return dx*dx+dy*dy;
}

// 多个候选竞争或遮挡时间过长时不推断跨越行为。
static int cubee_match(struct cubee_filter *f, const struct cubee_box *boxes, unsigned n, unsigned i)
{
    // 同时记录最近和次近候选。
    // 两者近似等距时无法可靠区分身份。
    int best = -1, a = 1<<30, b = a;
    for (unsigned j = 0; j < f->count; ++j) {
        // 限定轨迹年龄，禁止跨过长时间无图阶段。
        // 重复时间戳也不能作为第二次确认。
        if (f->pts <= f->tracks[j].pts || f->pts-f->tracks[j].pts > 750000) continue;
        int d = cubee_distance(boxes[i],f->tracks[j].box);
        if (d < a) { best = (int)j; b = a; a = d; }
        else if (d < b) b = d;
    }
    // 过远或距离优势不足的匹配直接新建轨迹。
    // 空列表时不能读取历史框。
    if (best < 0 || a >= 1800*1800 || b-a <= 10000) return -1;
    struct cubee_box prev = f->tracks[best].box;
    // 反向检查旧框附近的所有新框。
    // 两个新目标争夺同一旧轨迹时都不能继承它。
    for (unsigned j = 0; j < n; ++j)
        if (i != j && cubee_distance(boxes[j],prev) <= a+10000) return -1;
    // 单轴位移同时超出前后框尺寸时拒绝跳变。
    // 避免远处小目标在同类框之间误接续。
    int dx = abs(prev.x-boxes[i].x), dy = abs(prev.y-boxes[i].y);
    if ((dx > prev.w && dx > boxes[i].w) || (dy > prev.h && dy > boxes[i].h)) return -1;
    return best;
}

// 判断有限线段两侧与矩形内外的状态转换，带内抖动不改变已确认侧。
// 垂距比较用 64 位平方值，避免为每个框引入浮点开方。
static bool cubee_cross(const struct cubee_detection_rule *rule, struct cubee_side *state, int x, int y)
{
    bool region = EQ(rule->behavior,"regionIntrusion");
    int side = 0;
    // 矩形边界向两侧各扩一百个单位。
    // 进入与离开必须越过不同的阈值。
    if (region) {
        if (x < rule->x1-100 || x > rule->x2+100 || y < rule->y1-100 || y > rule->y2+100) side = -1;
        if (x > rule->x1+100 && x < rule->x2-100 && y > rule->y1+100 && y < rule->y2-100) side = 1;
    } else {
        // 有向面积的符号给出所属侧。
        // 长度归一化使不同线段采用相同的边界带宽。
        int64_t dx = rule->x2-rule->x1, dy = rule->y2-rule->y1;
        int64_t cross = dx*(y-rule->y1)-dy*(x-rule->x1);
        if (cross*cross > 10000*(dx*dx+dy*dy)) side = cross > 0 ? 1 : -1;
    }
    // 边界内不覆盖上一稳定脚点。
    // 第一次稳定观测只建立基准。
    if (!side) return false;
    struct cubee_side old = *state;
    *state = (struct cubee_side){side,x,y};
    if (!old.side || old.side == side) return false;
    // 区域仅报告进入。
    // 直线还需排除跨越延长线的情形。
    if (region) return side == 1;
    int dx = x-old.x, dy = y-old.y;
    // 检查规则端点是否分处运动轨迹两侧。
    // 恰好接触端点也算线段相交。
    int a = dx*(rule->y1-old.y)-dy*(rule->x1-old.x);
    int b = dx*(rule->y2-old.y)-dy*(rule->x2-old.x);
    return !a || !b || ((a < 0) != (b < 0));
}

// 同一存在过程保持原身份，不同安装规则独立分配身份。
static struct cubee_mark cubee_new_mark(struct cubee_timeline *t, unsigned type, uint64_t pts,
                                         const struct cubee_detection_rule *rule)
{
    // 同一观察允许零时长行为。
    // 存在型记录后续按采集时间延伸。
    struct cubee_mark m = {.first=pts,.last=pts};
    // 会话随机前缀降低重启后重号的风险。
    // 序号在时间轴锁保护下递增。
    snprintf(m.id,sizeof(m.id),"det-%s-%x",t->prefix,++t->seq);
    strcpy(m.target,cubee_targets[type]);
    // 普通存在不绑定安装规则。
    // 空间行为同时携带规则身份和行为名。
    if (rule) { strcpy(m.rule,rule->id); strcpy(m.behavior,rule->behavior); }
    return m;
}

// 一次观察对每条规则每类目标至多生成一条瞬时行为。
// 普通模式允许三次观察中两次命中，严格模式要求连续三次。
static unsigned cubee_filter_boxes(struct cubee_recorder *r, struct cubee_filter *f,
             const struct cubee_box *boxes, unsigned n, const uint8_t *request, bool automatic)
{
    // 本轮确认掩码供事件触发和存在区间复用。
    // 行为去重位图按规则独立清零。
    unsigned mask = 0, emitted[4] = {0}, next = 0;
    bool seen[64] = {0};
    struct cubee_timeline *t = &r->timeline;
    for (unsigned i = 0; i < n; ++i) {
        struct cubee_box b = boxes[i];
        // 关联只依赖上一轮稳定的候选集合。
        // 无法关联时从空投票和空规则状态开始。
        int match = cubee_match(f,boxes,n,i);
        struct cubee_track tr = {.single=true};
        if (match >= 0) { tr = f->tracks[match]; tr.single = false; }
        // 新轨迹必须超过接续分数十分。
        // 已确认对象可以用较低的接续门槛保持存在。
        if (!tr.confirmed && b.score < (unsigned)request[2+b.type]+10) continue;
        if (match >= 0) seen[match] = true;
        // 本轮匹配在低位写入一次命中。
        // 达到确认条件后不会因短暂缺样降级。
        tr.votes = (tr.votes*2+1)&7;
        tr.confirmed |= tr.votes == 7 || (!f->strict[b.type] && (tr.votes&6));
        tr.pts = f->pts;
        tr.box = b;
        unsigned bit = 1u<<(b.type-1);
        // 区外跟踪仍更新轨迹，目标首次出现在区内也能走原有跨帧确认。
        // 仅限制事件事实和在场区间，不改变越线使用的底边锚点。
        int y = b.type == 3 ? b.y-(b.h+1)/2 : b.y;
        bool inside = cubee_zone_contains(&r->opt.zones,b.x,y);
        if (inside && tr.confirmed) mask |= bit;
        // 进入确认前也要更新空间规则。
        // 否则第二次观察已越界的目标会漏掉首次穿越。
        for (unsigned j = 0; j < r->opt.detection.count; ++j) {
            const struct cubee_detection_rule *rule = &r->opt.detection.rules[j];
            bool crossed = cubee_cross(rule,&tr.side[j],b.x,b.y);
            // 区外发生或未确认的行为不能留到再次进区时补发。
            tr.crossed[j] = inside && (tr.crossed[j] || crossed);
            if (!tr.confirmed || !tr.crossed[j]) continue;
            // 同类目标同时越界只记一次。
            // 数组剩余空间在请求下一次采样前统一检查。
            if (!(emitted[j]&bit) && t->marks < COUNT(t->mark)) {
                t->mark[t->marks++] = cubee_new_mark(t,b.type,f->pts,rule);
                emitted[j] |= bit;
            }
            tr.crossed[j] = false;
        }
        f->next[next++] = tr;
    }
    // 保留最近一次缺样，允许短时遮挡。未获支持的孤立候选作为干扰计数。
    for (unsigned i = 0; i < f->count; ++i) if (!seen[i]) {
        struct cubee_track tr = f->tracks[i];
        // 只有上一轮真实观察到的候选可以再延续一次。
        // 补入空位不改变最后真实时间。
        if ((tr.votes&1) && f->pts-tr.pts <= 750000 && next < 64) {
            tr.votes = (tr.votes*2)&7;
            f->next[next++] = tr;
        } else if (automatic && tr.single) ++f->flashes[tr.box.type];
    }
    // 完成关联后一次性替换旧集合。
    // 后续读取仅使用有效长度。
    memcpy(f->tracks,f->next,next*sizeof(*f->next));
    f->count = next;
    return mask;
}

// 解码 v3 观察帧。旧布局没有分数，不能参与当前分数接续策略。
// 请求中前三个阈值为接续下限；新目标另加十分。
static int cubee_observe(struct cubee_recorder *r, struct cubee_filter *f, const uint8_t *req,
                          const uint8_t *raw, size_t n, bool automatic)
{
    // 版本和长度同时限定后续可读区域。
    // 未订阅帧差时拒绝含移动标记的响应。
    if (n < 12 || raw[0] != 3 || raw[1] > 32 || n != 12u+10u*raw[1] ||
        raw[2] > 1 || (raw[3]&~8) || (raw[3] && !raw[2]) || (raw[2] && !(req[1]&8))) return -EBADMSG;
    // 媒体协议的采集时钟使用小端排列。
    // 零值和超出有符号时间范围的值无效。
    uint64_t pts = 0;
    for (int i = 11; i >= 4; --i) pts = (pts<<8) | raw[i];
    if (!pts || pts > INT64_MAX) return -EBADMSG;
    struct cubee_box boxes[32];
    for (unsigned i = 0; i < raw[1]; ++i) {
        // 每个目标由类别、两组角点和分数组成。
        // 使用逐字节读取，避免未对齐访问。
        const uint8_t *p = raw+12+i*10;
        int x = p[1]+p[2]*256, y = p[3]+p[4]*256, u = p[5]+p[6]*256, v = p[7]+p[8]*256;
        // 只接收用户允许且达到控制门槛的类型。
        // 检查矩形正面积后再计算脚点。
        if (!p[0] || p[0] > 3 || x >= u || y >= v || u > 10000 || v > 10000 ||
            !(req[1]&(1u<<(p[0]-1))) || p[9] > 100 || p[9] < req[2+p[0]]) return -EBADMSG;
        boxes[i] = (struct cubee_box){(x+u)/2,v,u-x,v-y,p[0],p[9]};
    }
    struct cubee_timeline *t = &r->timeline;
    // 过期观察不能修改已经封闭的媒体段。
    // 严重采样间断后不继承空间轨迹。
    if (pts <= t->observed || pts < t->sealed) return 0;
    if (pts <= f->pts || pts-f->pts > 750000) memset(f,0,sizeof(*f));
    f->pts = t->observed = pts;
    unsigned mask = cubee_filter_boxes(r,f,boxes,raw[1],req,automatic);
    // 帧差不依赖空间框。强移动无需等待重复确认。
    // 一次短促的弱移动作为自适应干扰。
    // 连续移动结束时归零计数。
    if (!raw[2]) {
        if (automatic && f->motion == 1 && !f->strong) ++f->flashes[4];
        f->motion = 0;
        f->strong = false;
    } else {
        // 连续次数只需区分一至三次。
        // 强移动保持到当前移动结束。
        if (f->motion < 3) ++f->motion;
        f->strong |= !!raw[3];
        if (!automatic || f->strong || f->motion >= (f->strict[4] ? 3u : 2u)) mask |= 8;
    }
    // 每九十次有效采样评估一次噪声。
    // 提高门槛无需更改服务器保存的灵敏度。
    if (automatic && ++f->samples == 90) {
        for (unsigned i = 1; i <= 4; ++i) {
            // 多个孤立信号进入严格档。
            // 两个无干扰周期后才恢复普通档。
            if (f->flashes[i] >= 3) f->strict[i] = true;
            if (f->flashes[i]) f->clean[i] = 0;
            else if (f->clean[i] < 2 && ++f->clean[i] == 2) f->strict[i] = false;
            f->flashes[i] = 0;
        }
        f->samples = 0;
    }
    cubee_timeline_confirm(r,pts,mask);
    return 0;
}

// 仅在持有时间轴锁时调用。过滤后的掩码同时驱动存在区间、实时通知和事件窗口。
// 空掩码也要推进超时，否则离开后的首次命中会沿用旧身份。
void cubee_timeline_confirm(struct cubee_recorder *r,uint64_t pts,unsigned mask)
{
    struct cubee_timeline *t = &r->timeline;
    // 同类目标共用一个存在区间。
    // 人物短时遮挡允许更长的接续时间。
    for (unsigned i = 1; i <= 4; ++i) {
        struct cubee_mark *m = &t->active[i];
        // 闭合区间保留最后一次真实命中时间。
        // 到期后再次出现分配新的检测身份。
        if (*m->id && pts-m->last > (i == 1 ? 3000000u : 750000u) && t->marks < COUNT(t->mark)) {
            t->mark[t->marks++] = *m;
            memset(m,0,sizeof(*m));
        }
        if (!(mask&(1u<<(i-1)))) continue;
        if (*m->id) {
            m->last = pts;
            continue;
        }
        *m = cubee_new_mark(t,i,pts,NULL);
        // 只对存在过程发一次告警。越线等独立瞬时标记不再派生同类提醒。
        // 不依赖事件录像的 hits，关闭通知时仍完整保留上面的标记。
        uint64_t policy = r->opt.notice_policy ? r->opt.notice_policy(r->opt.notice_context) : 0;
        if (!policy) continue;
        // 视频消费停滞时优先最近命中，不能阻塞检测或覆盖录像事实。
        if (t->waiting == COUNT(t->notices)) {
            --t->waiting;
            memmove(t->notices,t->notices+1,t->waiting*sizeof(*t->notices));
        }
        struct cubee_notice *notice = &t->notices[t->waiting++];
        notice->pts = pts;
        notice->policy = policy;
        strcpy(notice->detection,m->id);
        strcpy(notice->target,m->target);
    }
    // 连续录像仅记录检测事实，无需待触发队列。
    // 事件队列溢出时保留更接近当前画面的命中。
    if (r->event && mask) {
        if (t->count == 32) { t->head = (t->head+1)%32; --t->count; }
        t->hits[(t->head+t->count++)%32] = (struct cubee_hit){pts,mask};
    }
}

// 时间轴裁剪在写者线程进行，检测工作线程不会等待磁盘操作。
// 节点存在跨段时在各成员中保留同一 ID，并分别换算相对 PTS。
void cubee_timeline_collect(struct cubee_recorder *r, struct cubee_index *x, bool seal)
{
    // 旧格式不承载检测字段。
    // 没有检测线程时不读取共享时间轴。
    if (!r->detecting || x->schema == 1) return;
    struct cubee_timeline *t = &r->timeline;
    // 索引时间范围映射回采集时钟。
    // 触发事实允许命中恰好位于结束时刻。
    uint64_t start = x->capture, end = start+(x->end-x->start);
    bool trigger = x == r->w.facts;
    pthread_mutex_lock(&r->timeline_mutex);
    // 同时遍历已结束的区间和仍然活动的目标。
    // 锁内只进行内存运算。
    for (unsigned i = 0; i < t->marks+5; ++i) {
        struct cubee_mark m = i < t->marks ? t->mark[i] : t->active[i-t->marks];
        if (!*m.id || m.last < start || (trigger ? m.first > end : m.first >= end)) continue;
        // 跨段部分裁剪至当前文件。
        // 写入索引前转为相对采集起点的微秒值。
        m.first = m.first > start ? m.first-start : 0;
        m.last = (m.last < end ? m.last : end)-start;
        unsigned j = 0;
        // 首次收集保留区间起点。
        // 后续同一身份只能延伸结束时间。
        while (j < x->marks && !EQ(x->mark[j].id,m.id)) ++j;
        if (j < x->marks) {
            if (m.last > x->mark[j].last) x->mark[j].last = m.last;
        } else if (x->marks < MAX_PARTS) x->mark[x->marks++] = m;
    }
    // 普通媒体索引已保存的结束区间可释放。
    // 触发事实独立于媒体，不能提前消耗预录所需的区间。
    if (!trigger) {
        if (seal) t->sealed = end;
        unsigned kept = 0;
        for (unsigned i = 0; i < t->marks; ++i)
            if (t->mark[i].last >= end) t->mark[kept++] = t->mark[i];
        t->marks = kept;
    }
    pthread_mutex_unlock(&r->timeline_mutex);
}

// 停用目标时立即冻结其存在区间。已落盘的检测结果不会被清除。
// 队列中的旧命中只能保留仍然允许的类别。
static void cubee_policy_commit(struct cubee_recorder *r, unsigned mask)
{
    struct cubee_timeline *t = &r->timeline;
    // 禁止旧命中在权限收缩后重新打开窗口。
    // 仍许可的命中继续按原顺序处理。
    for (unsigned i = 0; i < t->count; ++i) t->hits[(t->head+i)%32].mask &= mask;
    for (unsigned i = 1; i <= 4; ++i) {
        if ((mask&(1u<<(i-1))) || !*t->active[i].id) continue;
        // 保留已形成的区间以供后续写者收集。
        // 下一次启用时重新分配身份。
        if (t->marks < COUNT(t->mark)) {
            t->mark[t->marks++] = t->active[i];
            memset(&t->active[i],0,sizeof(t->active[i]));
        }
    }
    // 候选属性与时间轴在同一锁内生效。
    // 外部读取不会遇到部分更新。
    r->opt.policy = r->candidate;
}

// 关闭检测或短暂退避时条件等待，不持有硬件和写盘锁。
// 配置变更能提前唤醒工作者，无需等到退避时间结束。
static void cubee_detector_wait(struct cubee_recorder *r, unsigned ms)
{
    // 控制和就绪等待使用单调时钟。
    // 等待期限必须与该时钟使用相同时间基准。
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC,&ts)) return;
    ts.tv_sec += ms/1000;
    ts.tv_nsec += (long)(ms%1000)*1000000;
    if (ts.tv_nsec >= 1000000000) { ++ts.tv_sec; ts.tv_nsec -= 1000000000; }
    // 持锁重验条件，避免错过请求到达时的广播。
    // 超时和提前唤醒都回到外层重新判断。
    pthread_mutex_lock(&r->timeline_mutex);
    if (!r->pending && !atomic_load(&r->stop_detector))
        pthread_cond_timedwait(&r->policy_ready,&r->timeline_mutex,&ts);
    pthread_mutex_unlock(&r->timeline_mutex);
}

// 初次启动和重新选中 NPU 类别时核对模型。
// 每个硬件请求都有固定长度和超时，工作线程不直接调用厂商 SDK。
// 失败只令分析退避，视频和音频继续写入。
void *cubee_detector_run(void *arg)
{
    struct cubee_recorder *r = arg;
    // 轨迹状态只在线程内部流转。
    // 分析通道所有权与模型校验状态分别管理。
    struct cubee_filter f = {0};
    bool owned = false, verified = false, paused = false;
    // 串口只输出聚合的采样健康信息，不打印对象位置或图像内容。
    // 使用单调时钟节流，避免设备校时导致刷屏或长时间丢失状态。
    time_t logged = 0;
    unsigned sampled = 0, late = 0, blocked = 0;
    while (!atomic_load(&r->stop_detector)) {
        // 读取同一版本的候选和可用容量，随后解锁以允许属性取消。
        // 容量预留覆盖一次观察最多 12 条行为和 4 个存在区间。
        pthread_mutex_lock(&r->timeline_mutex);
        bool changing = r->pending;
        uint64_t revision = r->revision;
        struct cubee_detection_settings s = changing ? r->candidate : r->opt.policy;
        bool full = r->timeline.marks > 236;
        pthread_mutex_unlock(&r->timeline_mutex);
        // 低敏提高新目标分数，高敏仍保留最低分数。
        // 现场原始百分比留在属性对象，执行档不反写平台值。
        uint8_t req[6] = {2,cubee_mask(&s),50,55,60,40}, raw[332];
        if (s.sensitivity <= 33) { req[2] = 0; req[3] = req[4] = 70; req[5] = 50; }
        if (s.sensitivity >= 67) { req[2] = 100; req[3] = req[4] = 50; req[5] = 30; }
        size_t bytes = 0;
        int rc = 0;
        // 空掩码是明确关闭请求。
        // 释放失败不能向配置方表示已经关闭。
        if (!req[1]) {
            if (owned) rc = cubee_capture_control(r->capture,5,NULL,0,NULL,0,NULL);
            if (!rc) owned = verified = false;
        } else if (full) {
            // 不在写者落盘完成前继续拉取会被丢弃的观察。
            // 对正在等待结果的配置请求必须明确说明失败。
            if (!changing) { ++blocked; cubee_detector_wait(r,100); continue; }
            rc = -ENOSPC;
        } else {
            // 移动检测独立于 NPU。
            // 再次启用模型时重新确认板载文件。
            if (!(req[1]&7)) verified = false;
            else if (!verified) { rc = cubee_model(); verified = !rc; }
            if (!rc) {
                // 即使应答丢失，执行端也可能已经开启通道。
                // 在发送前登记所有权，以便失败路径主动归还。
                owned = true;
                rc = cubee_capture_control(r->capture,4,req,sizeof(req),raw,sizeof(raw),&bytes);
            }
        }
        // 记录这一次接受的媒体时间，用于识别重复或迟到的观察。
        uint64_t observed = 0;
        bool applied = false;
        // 硬件调用结束后再取得时间轴锁。
        // 候选超时后丢弃旧版本应答。
        pthread_mutex_lock(&r->timeline_mutex);
        if (revision == r->revision && !atomic_load(&r->stop_detector)) {
            // 策略切换不能沿用旧分数条件下的投票。
            // 真实观察结果同样经过协议校验。
            if (changing) memset(&f,0,sizeof(f));
            if (!rc && req[1]) {
                uint64_t previous = r->timeline.observed;
                rc = cubee_observe(r,&f,req,raw,bytes,s.automatic);
                observed = r->timeline.observed;
                if (!rc && previous == observed) ++late;
                else if (!rc) ++sampled;
            }
            applied = !rc;
            if (changing) {
                // 只有真实观察成功或成功释放分析通道后才能更新属性。
                // 若策略应用失败，下一轮恢复之前的对象和对应执行档。
                if (!rc) cubee_policy_commit(r,req[1]);
                r->policy_result = rc;
                r->pending = false;
                pthread_cond_broadcast(&r->policy_ready);
            }
        }
        pthread_mutex_unlock(&r->timeline_mutex);
        // 首次成功和策略热更新立即可见，此后每三十秒汇总。
        // 发生失败时只记录控制错误，下次恢复后再报告成功。
        struct timespec now;
        if (applied && (changing || req[1]) && !clock_gettime(CLOCK_MONOTONIC,&now) &&
            (changing || !logged || now.tv_sec-logged >= 30)) {
            fprintf(stderr,"recording detection mask=%u sensitivity=%u auto=%d model=%d "
                    "capture_pts=%" PRIu64 " samples=%u late=%u backpressure=%u\n",
                    (unsigned)req[1],s.sensitivity,s.automatic,verified,observed,sampled,late,blocked);
            logged = now.tv_sec;
            sampled = late = blocked = 0;
        }
        // 手动启用副路时媒体层主动暂停分析，归还 NPU 的动作由该层负责。
        // 配置请求已在上面收到真实的忙错误，不能将暂停回报成应用成功。
        // 保留已核验模型的状态，短期重试不重复扫描板载文件。
        if (rc == -EBUSY && req[1]) {
            if (!paused) fprintf(stderr,"recording detection paused (media busy)\n");
            paused = true;
            logged = 0;
            memset(&f,0,sizeof(f));
            cubee_detector_wait(r,1000);
            continue;
        }
        paused = false;
        // 错误处理不持有检测或存储互斥锁。
        // 释放失败仍保留所有权供下次清理。
        if (rc) {
            logged = 0;
            fprintf(stderr,"recording detection unavailable (%d)\n",rc);
            if (owned && !cubee_capture_control(r->capture,5,NULL,0,NULL,0,NULL)) owned = false;
            verified = false;
            memset(&f,0,sizeof(f));
            // 普通采样失败后退避。
            // 热更新被拒绝时立即尝试恢复原策略。
            if (!changing) cubee_detector_wait(r,5000);
        } else if (!req[1]) cubee_detector_wait(r,1000);
    }
    // 应用停止和存储失败都必须收回专用通道。
    // 根据返回码记录真实的清理结果。
    if (owned) {
        // 记录真实错误码，便于区分服务断开和设备侧资源释放错误。
        int released=cubee_capture_control(r->capture,5,NULL,0,NULL,0,NULL);
        if (released) fprintf(stderr,"recording detector release failed rc=%d\n",released);
    }
    pthread_mutex_lock(&r->timeline_mutex);
    // 退出时唤醒尚未收到结果的请求。
    // 调用方不得把线程退出当作应用成功。
    if (r->pending) {
        r->policy_result = -ECANCELED;
        r->pending = false;
        pthread_cond_broadcast(&r->policy_ready);
    }
    pthread_mutex_unlock(&r->timeline_mutex);
    return NULL;
}

// 同一时刻只允许一份未确认的检测配置。
// 任务处于介质重试阶段时不占用分析设备，只登记下一次开始所需的属性。
// 活动录制必须等待一次真实硬件结果；超时撤销候选并推进版本。
int cubee_recorder_detection(struct cubee_recorder *r, const struct cubee_detection_settings *s)
{
    if (!r || !s || s->sensitivity > 100 || atomic_load(&r->stop)) return -EINVAL;
    // 设置单次请求的绝对期限。
    // 重复唤醒不延长等候窗口。
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC,&deadline)) return -errno;
    deadline.tv_sec += 8;
    pthread_mutex_lock(&r->timeline_mutex);
    int rc = 0;
    if (r->pending) rc = -EBUSY;
    else if (atomic_load(&r->stop_detector)) r->opt.policy = *s;
    else {
        // 复制完整配置，异步执行不借用调用者内存。
        // 版本号区分超时请求和下一次重试。
        r->candidate = *s;
        ++r->revision;
        r->pending = true;
        pthread_cond_broadcast(&r->policy_ready);
        // 条件通知不代表操作成功。
        // 收到广播后复查等待标志和执行结果。
        while (r->pending && !rc) rc = -pthread_cond_timedwait(&r->policy_ready,&r->timeline_mutex,&deadline);
        if (r->pending) {
            // 撤销后迟到的应答不能提交属性。
            // 下一轮仍按旧配置发起观察。
            ++r->revision;
            r->pending = false;
            if (!rc) rc = -ETIMEDOUT;
        } else rc = r->policy_result;
    }
    pthread_mutex_unlock(&r->timeline_mutex);
    return rc;
}
