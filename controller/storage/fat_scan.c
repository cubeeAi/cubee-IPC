// 先证明每条目录链和文件链的完整性，再生成修复计划。
// 只恢复声明链最后一簇缺失的 FAT 终止项；其他截断、交叉链接和长孤链不推测数据归属。
// 录像文件的原始簇链和文件名始终由现有目录决定，快检不会创建替代索引。
// 双 FAT 的任一副本存在歧义时整卷保留现场，不能仅凭副本序号挑选。
#include "fat.h"

// 每个数据簇只占一位。目录遍历阶段借用第一份窗口查询 FAT。
// 第二阶段两份窗口分别用于对比镜像，避免按单簇重复读盘。
struct cubee_scan {
    struct cubee_disk *disk;
    const struct cubee_header *h;
    unsigned char *used;
    uint32_t first, entries;
    unsigned char window[2][CUBEE_WINDOW];
};

// 一个簇只能被一条链引用一次，这也能识别目录和文件内部的环。
static const char *cubee_claim(struct cubee_scan *s, uint32_t cluster, uint32_t *next,
                               const char *invalid)
{
    const struct cubee_header *h = s->h;
    // 在建立完整所有权集合之前不生成任何写入修复。
    // 同一个簇被遍历两次时继续沿链会误把另一文件当作本文件的后续内容。
    // 位图不保存每簇的路径或所有者指针，遇到冲突无需决定保留谁。
    // 目录 self/parent 两种引用由专门校验处理，不进入所有权计数。
    // 发现任何重复引用后整次计划失败，之前登记的簇不产生写入。
    if (cluster < 2 || cluster >= h->clusters+2) return invalid;
    unsigned char mask = (unsigned char)(1u << (cluster%8));
    if (s->used[cluster/8] & mask) return "fat_cluster_cross_link";
    s->used[cluster/8] |= mask;
    if (cluster < s->first || cluster-s->first >= s->entries) {
        // 窗口按 FAT 扇区对齐，末次读取不得越过当前副本。
        // 每项是四字节且簇号已经受几何与所有权检查保护。
        // 缓存窗口对齐到扇区，重复读取短链时可复用同一段 FAT。
        // 记录值的高四位为保留位，解释簇链接时剥离，写计划中原样保留。
        // 随机小文件及长链均使用同一读取路径，不把整张 FAT 常驻设备内存。
        s->first = cluster / (CUBEE_WINDOW/4) * (CUBEE_WINDOW/4);
        // 第一次访问尚无窗口，末个窗口用实际 FAT 长度截断。
        // 同一窗口的半开区间不包含末端，保证不会跨缓存读四字节值。
        uint32_t remain = h->length - s->first/128;
        s->entries = remain >= CUBEE_WINDOW/512 ? CUBEE_WINDOW/4 : remain*128;
        const char *err = cubee_fat_read(s->disk,h->reserved+s->first/128,s->window[0],s->entries*4);
        if (err) return err;
    }
    *next = cubee_le32(s->window[0]+(cluster-s->first)*4) & CUBEE_MASK;
    // 零值可能是文件最后一簇缺失终止项；是否能恢复由链长度决定。
    // 其他小于链尾标记的越界簇号仍是损坏，不能当作正常链接。
    if (*next && *next < CUBEE_END && (*next < 2 || *next >= h->clusters+2)) return invalid;
    return NULL;
}

// 文件簇数必须和目录声明大小完全一致，不能用截短数据消除不一致。
static const char *cubee_chain(struct cubee_scan *s, uint32_t cluster, uint32_t size)
{
    const char *bad = "fat_file_truncation_required";
    // 末簇可能只有部分字节属于文件，其余仍属于该文件的分配空间。
    // 零长度文件可以没有数据簇，存在矛盾分配时不替已有目录项清理链。
    // 声明中的最后一簇可能因掉电只留下目录项而丢失 FAT 分配，
    // 此时目录和簇内容仍明确属于该文件，补回链尾不会截掉已声明的数据。
    // 提前结束、连续缺失和超长链仍必须停止，不能猜测数据归属或修改文件长度。
    uint32_t bytes = s->h->cluster_size*512;
    uint32_t count = size/bytes + (size%bytes != 0);
    // 空文件链以 0 表示没有分配，非零起点可能来自中途提交或目录损坏。
    // 不把这类现存文件的簇调入孤簇回收路径。
    // 材料是否最终组成有效视频仍由原有录像恢复逻辑判断，不由 FAT 校验决定。
    if (!count && cluster) return bad;
    for (uint32_t i = 0; i < count; ++i) {
        const char *err = cubee_claim(s,cluster,&cluster,bad);
        if (err) return err;
        bool last = i+1 == count;
        if (cluster == 0) {
            // 只有最后一簇缺失终止项可恢复；中间断链没有可验证的后续归属。
            if (!last) return bad;
        } else if ((cluster >= CUBEE_END) != last) return bad;
    }
    return NULL;
}

// 长文件名按逆序排列。必须有首项、连续序号和匹配的短文件名校验。
// 不解析或记录文件名正文，保留跨扇区和跨簇的序列状态。
struct cubee_lfn { bool active; unsigned left, checksum; };
static bool cubee_name(struct cubee_lfn *n, const unsigned char *e)
{
    if (e[11] == 15) {
        // LSN 低位是连续序号，高位 LAST 标记序列开端。
        // FAT 长文件名最多 255 个 UTF-16 字符，由至多 20 个槽组成。
        // 保留位、类型字段与首簇字段有固定含义，异常值可能遮蔽真正的文件名。
        // 长名校验不解码也不上报实际的名称字符，仅核对短项关联。
        unsigned order = e[0] & 31;
        if ((e[0]&0xa0) || !order || order > 20 || e[12] || cubee_le16(e+26)) return false;
        if (e[0]&64) {
            if (n->active) return false;
            *n = (struct cubee_lfn){true,order,e[13]};
        }
        if (!n->active || n->left != order || n->checksum != e[13]) return false;
        --n->left;
        return true;
    }
    if (!n->active) return true;
    // 短名校验使用 FAT 规定的八位循环移位加法，溢出按八位回绕。
    // 短项确认时剩余序号应已降至零，说明 sequence 完整。
    // 无论短项匹配是否成功，都不允许其长名污染下一条记录。
    unsigned char sum = 0;
    for (int i = 0; i < 11; ++i) sum = (unsigned char)(((sum>>1)|(sum<<7))+e[i]);
    n->active = false;
    return !n->left && n->checksum == sum;
}

// FAT32 目录项中的高低簇号分开存放。
static uint32_t cubee_child(const unsigned char *e)
{
    return cubee_le16(e+20)<<16 | cubee_le16(e+26);
}

// 从根目录向下检查父子关系。根的直接子目录允许用零指代根。
static bool cubee_dots(const unsigned char *p, uint32_t self, uint32_t parent, uint32_t root)
{
    // 子目录必须能定位自身和正确的父目录。
    // FAT32 根目录没有传统的固定表位置，但一级子目录的父指兼容记录 0。
    // 接受的根引用约定只影响该父指，不承认普通文件链从簇 0 开始。
    uint32_t up = cubee_child(p+32);
    return !memcmp(p,".          ",11) && !memcmp(p+32,"..         ",11) &&
           (p[11]&24) == 16 && (p[43]&24) == 16 && cubee_child(p) == self &&
           (up == parent || (parent == root && !up));
}

// 目录树递归深度限制为 24，每层只保留当前扇区，不在栈上缓存整个簇。
// 找到结束标记后仍检查剩余簇链，避免把目录预分配空间误当作孤簇。
static const char *cubee_tree(struct cubee_scan *s, uint32_t start, uint32_t parent, int depth)
{
    // 深度上限约束损坏目录树，不用卡内路径打开任何本地文件。
    // 目录链的遍历数量同时受卷簇数、全局所有权位图和取消意图约束。
    // 完整的 LFN 序列可能跨簇边界，名称关联状态随目录链持续。
    // 文件在目录中只有短项才拥有簇，长名槽中的 UTF-16 字段绝不能当作簇号。
    if (depth > 24) return "fat_check_limit";
    const char *bad = "fat_directory_repair_required";
    const struct cubee_header *h = s->h;
    bool ended = false;
    struct cubee_lfn name = {0};
    for (uint32_t cluster = start;;) {
        uint32_t next;
        const char *err = cubee_claim(s,cluster,&next,bad);
        if (err) return err;
        uint32_t sector = h->start+(cluster-2)*h->cluster_size;
        for (unsigned i = 0; !ended && i < h->cluster_size; ++i) {
            cubee_sector data;
            err = cubee_fat_read(s->disk,sector+i,data,512);
            if (err) return err;
            bool first = depth && cluster == start && !i;
            // 子目录首簇必须包含正确的自指和父指。根目录在 FAT32 不要求这两个条目。
            // 错误的父指有时可由普通 fsck 改写，但不是此处可以自动重建的关系。
            // 保留字段异常和目录长度无效同样都可能涉及目录内容调整。
            // 普通文件的短项只通过已验证的簇号和大小进入所有权遍历。
            if (first && !cubee_dots(data,start,parent,h->root)) return bad;
            for (int off = 0; off < 512; off += 32) {
                unsigned char *e = data+off;
                // 0x00 表示当前及后续槽位从文件系统视角均不可达。
                // 继续标记已分配的目录链可以避免释放尚属于该目录的空间。
                // 尾部磁盘内容不再用于发现文件，避免复活旧目录项。
                // 若 LFN 序列在终止前没有正式短项，则该损坏需要人工检查。
                if (!e[0] || e[0] == 0xe5) {
                    if (name.active) return bad;
                    if (!e[0]) {
                        ended = true;
                        break;
                    }
                    continue;
                }
                // 删除标志明确告诉内核槽位不再生效，不保留删除条目的旧分配关系。
                // 活动的长名项却没有对应的活动短项时，视为目录不一致。
                // 卷标签的条目负责展示，既没有录像字节也不加入所有权扫描。
                // 不会根据扩展名删减校验范围，卡上的其它文件也应得到同样保护。
                if (!cubee_name(&name,e)) return bad;
                // 长名、卷标和已核验的点目录不再当作文件遍历。
                if (e[11] == 15 || (e[11]&24) == 8 || (first && off < 64)) continue;
                if (*e == '.' || (e[11]&0xc8) || (e[21]&0xf0)) return bad;
                // 分支仅由已核对的短项属性决定，不尝试执行卡内路径或读链接目标。
                // 一个条目只能是目录或文件。交叉链接由递归层和普通文件共享的位图发现。
                // 目录簇本身属于分配范围，扫描结束时仍不可被当作未引用空间。
                // 验证只使用当前已登记卷，从一个目录跳到另一个卷不属于 FAT 布局。
                uint32_t child = cubee_child(e), size = cubee_le32(e+28);
                if (e[11]&16) {
                    if (size) return bad;
                    err = cubee_tree(s,child,start,depth+1);
                } else err = cubee_chain(s,child,size);
                if (err) return err;
            }
        }
        // 链尾必须没有未关联的长名槽，否则读写器对真实名称可能得出不同结论。
        // 只有完成这个目录的遍历，才能将块所有关系作为扫描统计的依据。
        // 父目录此时仍持有扫描位置，回退后按盘上顺序处理下一条记录。
        if (next >= CUBEE_END) return name.active ? bad : NULL;
        cluster = next;
    }
}

// 只保存确实需要更改的扇区。始终按分区扇区号记录，而非磁盘绝对偏移。
static struct cubee_patch *cubee_patch_add(struct cubee_plan *plan, uint32_t sector,
                                            const unsigned char *data)
{
    struct cubee_patch *p = &plan->items[plan->count++];
    p->sector = sector;
    memcpy(p->before,data,512);
    memcpy(p->after,data,512);
    return p;
}

// 扫描单个 FAT 扇区，副本低 28 位必须相同，唯一例外是清洁位。
// 已标记坏簇始终保留。无主且指向其他簇的链交给离线恢复工具。
static const char *cubee_compare(struct cubee_scan *s, uint32_t pos, unsigned j,
                                  uint32_t *available, struct cubee_plan *plan)
{
    const struct cubee_header *h = s->h;
    // 同一逻辑扇区的两个副本同步处理，保留镜像各自的字节原值。
    // 整个计划通过前，不能向任何一张 FAT 单独提交修改。
    // 补丁的映射值限定在本簇的四字节范围内，不挪动别的目录或数据。
    // 如果某位置存在无法解释的镜像分歧，即使另一位置可修也停止整次写入。
    cubee_sector target[2];
    for (unsigned i = 0; i < h->copies; ++i) memcpy(target[i],s->window[i]+512*j,512);
    // 每扇区 128 个 FAT32 表项，起止均由已校验的簇总数确定。
    // 位图覆盖到最后一个有效簇，不将 FAT 对齐填充计为可用文件空间。
    // 原值缓存还保留末扇区填充和各副本自己的高位，写计划只改已确认的表项。
    for (unsigned k = 0; k < 128 && pos*128+k < h->clusters+2; ++k) {
        uint32_t cluster = pos*128+k, a = cubee_le32(target[0]+4*k);
        uint32_t compare = CUBEE_MASK ^ (cluster == 1 ? CUBEE_CLEAN : 0);
        if (h->copies == 2 && ((a ^ cubee_le32(target[1]+4*k)) & compare)) return "fat_copies_differ";
        // 已引用簇在目录阶段已经核对，无论是大文件还是空目录都要原样保留。
        // 已标为坏的簇不能算入可用空间，也不会尝试从坏簇中读数据。
        // 空闲中包括现有空闲项和本次安全释放的尾簇，但不包括 FAT 保留项。
        // 未引用的整链可能仍可人工找回文件，只允许孤立的末簇元数据修整。
        if (cluster == 1) {
            for (unsigned i = 0; i < h->copies; ++i) target[i][7] |= 8;
        } else if (cluster >= 2 && (s->used[cluster/8] & (1u<<(cluster%8)))) {
            // 链验证接受的“最后一簇缺失终止项”在两副本中都读成零。
            // 只给已登记占用的簇补链尾，保留原目录和声明的文件长度；
            // 空闲孤簇仍走下方回收，不能借这条路径恢复未知归属的数据。
            for (unsigned i = 0; i < h->copies; ++i) {
                unsigned char *p = target[i]+4*k;
                if (!(cubee_le32(p) & CUBEE_MASK)) cubee_put(p,cubee_le32(p) | CUBEE_END);
            }
        } else if (cluster >= 2 && (a&CUBEE_MASK) != CUBEE_BAD) {
            // 链状孤簇可能是断开目录引用的旧文件，不自动回收。
            ++*available;
            if ((a&CUBEE_MASK) && (a&CUBEE_MASK) < CUBEE_END) return "fat_orphan_data_recovery_required";
            for (unsigned i = 0; i < h->copies; ++i) {
                unsigned char *p = target[i]+4*k;
                cubee_put(p,cubee_le32(p) & ~CUBEE_MASK);
            }
        }
    }
    for (unsigned i = 0; i < h->copies; ++i) {
        unsigned char *original = s->window[i]+512*j;
        if (!memcmp(original,target[i],512)) continue;
        // 末尾为 FSInfo 和引导记录各保留一个槽位。
        // 每个扇区至多记录一次，恢复阶段可唯一验证实际值。
        // 以此限制卡外备份体积与进入写入阶段后的不可取消工作量。
        // 超出预算时保留不一致状态并报告，不分批提交无法保证完整性的修复。
        // 扇区修改的粒度支持掉电后验证物理块完整，区分计划前后两种状态。
        // 这里只输出内存计划，没有对设备做部分写入或强制回滚。
        if (plan->count >= CUBEE_PATCHES-2) return "fat_check_limit";
        struct cubee_patch *p = cubee_patch_add(plan,h->reserved+i*h->length+pos,original);
        memcpy(p->after,target[i],512);
    }
    return NULL;
}

// 顺序比较两个 FAT 副本。位图最多约 4 MiB，检查结束立即释放。
const char *cubee_fat_plan(struct cubee_disk *disk, const struct cubee_header *h, struct cubee_plan *plan)
{
    // 容量上限针对的是可寻址簇数量，不把卡的标称 GB 当作内存预算。
    // 每一位表示一个簇是否被可达目录或文件使用，不需保留完整链表。
    // 每一条链都在计数前验证，保证释放候选不会仅凭 FAT 是否非零决定。
    // 位图只读于后续顺序扫描，任何更改按整扇区在计划中单独保存。
    if (h->clusters > 32*1024*1024) return "fat_check_limit";
    struct cubee_scan *s = calloc(1,sizeof(*s));
    if (!s) return "fat_check_limit";
    s->disk = disk;
    s->h = h;
    s->used = calloc((h->clusters+9)/8,1);
    plan->count = 0;
    const char *err = s->used ? cubee_tree(s,h->root,0,0) : "fat_check_limit";
    // 按实际数据簇覆盖 FAT 范围，末扇区会保留无效簇号之后的填充。
    // 只有同位置、同低 28 位的普通分配表项才构成可核实镜像。
    uint32_t available = 0, sectors = (h->clusters+129)/128;
    for (uint32_t pos = 0; !err && pos < sectors;) {
        uint32_t n = sectors-pos;
        if (n > CUBEE_WINDOW/512) n = CUBEE_WINDOW/512;
        for (unsigned i = 0; !err && i < h->copies; ++i)
            err = cubee_fat_read(disk,h->reserved+i*h->length+pos,s->window[i],n*512);
        for (uint32_t j = 0; !err && j < n; ++j)
            err = cubee_compare(s,pos+j,j,&available,plan);
        pos += n;
    }
    free(s->used);
    free(s);
    if (err) return err;
    // 扇区零的清洁标记最后写，不能抢在 FAT 和空闲计数之前落盘。
    // 修改顺序让数据分配表先于计数缓存和主引导状态。
    // 计数只更新主 FSInfo，不覆写格式化时留下的备用引导或其它字段。
    // 返回空计划表示无需写入，可用于修复后的完整复查。
    // 存在备份事务时，调用方必须在卷挂载前验证实际扇区和当前扫描结果。
    if (h->info_offset != 65535 && cubee_le32(h->info+488) != available)
        cubee_put(cubee_patch_add(plan,h->info_offset,h->info)->after+488,available);
    // 主引导只清除异常卸载位，保留原卷号、状态字节的其它位和任何引导填充。
    // 写入顺序由补丁位置确定，最后处理主引导能让前面的 FAT 先同步。
    // 若只存在 FAT 清洁位问题，无需人为生成主引导补丁。
    if (h->boot[65]&1) cubee_patch_add(plan,0,h->boot)->after[65] &= 0xfe;
    return NULL;
}
