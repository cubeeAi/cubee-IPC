// 扇区读取只处理元数据。不得因卷未正常卸载而直接重建文件系统。
#include "fat.h"

// 每次元数据读取前检查总时限。拒绝短读以防误把缺失表项当作空簇。
const char *cubee_fat_read(struct cubee_disk *disk, uint32_t sector, void *out, size_t size)
{
    // 同步 pread 进入内核后由存储驱动控制，取消只阻止下一次读取。
    // 内核读取失败与到达检查期限使用不同原因，供遥测区分。
    if (disk->stop && atomic_load(disk->stop)) return "fat_check_canceled";
    struct timespec now;
    // 检查时钟故障时拒绝继续长时间扫描。
    // 已开始写回的有限元数据另有同步边界。
    if (disk->deadline && (clock_gettime(CLOCK_MONOTONIC,&now) || now.tv_sec >= disk->deadline))
        return "fat_check_timed_out";
    if (pread(disk->fd,out,size,(off_t)sector*512) != (ssize_t)size) return "fat_io_error";
    // 断电恢复按原始视图重新推导补丁。候选扇区数受日志上限约束。
    // 只有完整的、按扇区对齐的读取才允许进到这里。
    const struct cubee_plan *plan = disk->overlay;
    // 其余区段直接使用实际数据，目录和非补丁位置若发生变化仍参与二次检查。
    // 跨扇区的窗口也逐段使用正确起点，避免误叠加到相邻簇项上。
    if (plan) for (unsigned i = 0; i < plan->count; ++i) {
        const struct cubee_patch *p = &plan->items[i];
        if (p->sector >= sector && p->sector-sector < size/512)
            memcpy((unsigned char *)out+(p->sector-sector)*512,p->before,512);
    }
    return NULL;
}

// 先读取固定数量的元数据扇区。干净卷不分配全盘所有权位图。
const char *cubee_fat_header(struct cubee_disk *disk, const struct cubee_mount_identity *id,
                             struct cubee_header *h)
{
    const char *err = cubee_fat_read(disk,0,h->boot,512);
    if (err) return err;
    // 两种读视图都要重新验证 FAT32 卷序列和分区长度。
    // 卷标和物模型使用的卷序列分别属于已登记数据，自动修复不重写。
    // 所有后续相对扇区读写都保持在这次确认的分区范围内。
    unsigned char *b = h->boot;
    if (cubee_fat_verify(b,id)) return "fat_metadata_invalid";
    h->reserved = cubee_le16(b+14);
    h->copies = b[16];
    h->length = cubee_le32(b+36);
    h->root = cubee_le32(b+44);
    h->cluster_size = b[13];
    h->info_offset = cubee_le16(b+48);
    uint32_t backup = cubee_le16(b+50);
    // 身份校验已限制保留区和 FAT 表的总长度小于分区。
    // 不支持关闭镜像同步的卷，避免选择错误的活动表。
    // FSInfo 位置与引导备份不得落在 FAT 或文件区，避免把计数计划写入目录。
    // 镜像被禁用时无法把不活动副本当作等价表，本实现报告不支持。
    h->start = h->reserved + h->length*h->copies;
    if (cubee_le16(b+40) || !h->info_offset ||
        (h->info_offset != 65535 && h->info_offset >= h->reserved) ||
        (backup && backup != 65535 && (backup >= h->reserved || backup == h->info_offset)))
        return "fat_metadata_unsupported";
    // 元数据之后必须容纳 FAT32 所规定的最小簇数。
    // 最后不足一簇的扇区不映射到文件，所有权表覆盖的是实际可用簇号。
    // FAT 填充区由格式化器对齐，检查不将任意填充内容解释成录像分配。
    // 根簇必须落在数据区，目录遍历不推断缺损卷的根位置。
    h->clusters = (cubee_le32(b+32)-h->start)/h->cluster_size;
    if (h->clusters < 65525 || h->clusters > CUBEE_MASK-16 || h->root >= h->clusters+2 ||
        h->clusters+2 > (uint64_t)h->length*128) return "fat_metadata_invalid";
    h->dirty = (b[65]&1) != 0;
    if (h->info_offset != 65535) {
        // FSInfo 可能记录未知剩余容量，0xffffffff 属于合法值。
        // FSInfo 是缓存而不是簇所有权证据。0xffffffff 表示未知，内核可重算。
        // 明显越界的已知计数可以触发全扫，但只能以实际 FAT 和目录扫描结果更新。
        // 主 FSInfo 缺少签名时不从备用位置猜测替换数据。
        // 其它字段包括分配提示。修复只更新计数，提示与保留字节按原扇区保留。
        err = cubee_fat_read(disk,h->info_offset,h->info,512);
        if (err) return err;
        if (cubee_le32(h->info) != 0x41615252 || cubee_le32(h->info+484) != 0x61417272 ||
            cubee_le32(h->info+508) != 0xaa550000) return "fat_metadata_invalid";
        uint32_t available = cubee_le32(h->info+488);
        if (available != UINT32_MAX && available > h->clusters) h->dirty = true;
    }
    if (backup && backup != 65535) {
        // 引导副本可有不同的脏标记，但几何、序列号和类型必须相同。
        // Linux 在主引导设置当前挂载状态。备份中的旧状态不代表几何分叉。
        // 比较的是 BPB、卷身份、标签和签名，引导加载代码不参与录像读写。
        // 备份不存在的合法布局不创建新的保留扇区或搬动元数据。
        // 一旦两份几何不一致，尤其是起始簇或 FAT 长度，不能安全猜测真实目录。
        cubee_sector copy;
        err = cubee_fat_read(disk,backup,copy,512);
        if (err) return err;
        if (memcmp(b+11,copy+11,54) || memcmp(b+66,copy+66,24) || cubee_le16(copy+510) != 0xaa55)
            return "fat_boot_copies_differ";
    }
    // 簇 0、1 是 FAT 保留项，处理时不套用普通文件链的终止值判断。
    // 簇 1 的读写错误位取反表示硬件错误，清洁位取反表示异常退出。
    // 当前健康卷每个副本只读首扇区。真正的文件所有权验证留给带异常标记的卷。
    // 对比首扇区也能发现两份头部中的分配项冲突，出现冲突时保持原状。
    cubee_sector head[2];
    for (unsigned i = 0; i < h->copies; ++i) {
        err = cubee_fat_read(disk,h->reserved+i*h->length,head[i],512);
        if (err) return err;
        uint32_t first = cubee_le32(head[i]) & CUBEE_MASK;
        uint32_t flags = cubee_le32(head[i]+4) & CUBEE_MASK;
        // I/O 错误位清零说明介质存在硬件读写风险，禁止自动清除。
        if (!(flags & (1u<<26))) return "fat_io_error";
        if (first != (0xfffff00u|b[21]) || (flags & (CUBEE_CLEAN-1)) != CUBEE_CLEAN-1)
            return "fat_metadata_invalid";
        if (!(flags & CUBEE_CLEAN)) h->dirty = true;
        head[i][7] |= 8;
    }
    // 同步过程中仅清洁位允许不同，其余差异不自动选择覆盖方向。
    // 快速检查不会在两个副本之间推断哪份目录信息更新。
    // 可识别的清洁位差异用全量核对判定，副本内容的其它分歧直接阻止写入。
    if (h->copies == 2 && memcmp(head[0],head[1],512)) return "fat_copies_differ";
    return NULL;
}
