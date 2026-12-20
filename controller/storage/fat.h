// 受限 FAT32 修复器的内部结构。检查、生成计划、持久化与执行各自分离。
#ifndef CUBEE_FAT_H
#define CUBEE_FAT_H
// 启动快检只根据介质上的状态标记决定是否扫描，不以挂载成功代替一致性判断。
// 脏卷路径分为目录遍历和 FAT 顺序扫描。前者核对每个发布的数据范围，后者统计实际余量。
// 文件媒体区在这两阶段均不读取，用户文件名不会传出检查器。
// 计划阶段没有写描述符依赖，发现晚到的异常时丢弃内存中的全部修改。
// 录像文件的原始簇链和文件名始终由现有目录决定，快检不会创建替代索引。
// 双 FAT 的任一副本存在歧义时整卷保留现场，不能仅凭副本序号挑选。
#include "storage_internal.h"
#include "cubee_storage_service.h"
#include <time.h>

// 单次修复最多 128 个元数据扇区，单份 FAT 窗口 128 KiB。
// ARM 栈上不放窗口、位图和补丁数组。
// 簇指针只有低 28 位有效，不能把 FAT 表项的高四位混成地址。
// FAT32 将 0x0ffffff8 及更大的值留给链尾，坏簇使用独立的前一个值。
// 录制卷的启动状态同时涉及 Linux 的卷头状态位和 FAT 规范的保留项标记。
enum { CUBEE_WINDOW = 128*1024, CUBEE_PATCHES = 128, CUBEE_MASK = 0xfffffff,
       CUBEE_END = 0xffffff8, CUBEE_CLEAN = 1<<27, CUBEE_BAD = 0xffffff7 };
typedef unsigned char cubee_sector[512];

// before 和 after 允许重启时验证一部分已写、一部分未写的状态。
// Sector 不是包含分区表的整卡 LBA，不能直接用于整卡读写。
// Before 记录保护性回读所需的完整块，包括未改动的保留字节。
// After 是扫描确认的目标块。预期值和原值不同才有必要记录补丁。
struct cubee_patch { uint32_t sector; cubee_sector before, after; };
// Identity 同时绑定 CID、容量和卷序列，换卡不会继承旧修复授权。
// Patches 按验证后的提交顺序存放整扇区，便于续接和回读。
// 结构不存挂载路径、用户媒体数据或采集状态。
struct cubee_plan {
    struct cubee_mount_identity id;
    unsigned count;
    struct cubee_patch items[CUBEE_PATCHES];
};

// 只在重新推导计划时使用 overlay，此时读到修复前的扇区。
// deadline 为单调时钟秒，进入已备份的短写入阶段后不再主动中断。
struct cubee_disk {
    int fd;
    time_t deadline;
    const atomic_bool *stop;
    const struct cubee_plan *overlay;
};

// 仅在经过 FAT32 身份和几何校验后使用这些偏移。
struct cubee_header {
    uint32_t reserved, copies, length, root, cluster_size, start, clusters, info_offset;
    cubee_sector boot, info;
    bool dirty;
};

// 使用显式小端序写入，保留 FAT 表项的高四位。
static inline void cubee_put(unsigned char *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(n >> (8*i));
}
// FAT 逻辑函数返回稳定的设备属性原因；NULL 表示该阶段成功。
const char *cubee_fat_read(struct cubee_disk *disk, uint32_t sector, void *out, size_t size);
const char *cubee_fat_header(struct cubee_disk *disk, const struct cubee_mount_identity *id,
                             struct cubee_header *h);
const char *cubee_fat_plan(struct cubee_disk *disk, const struct cubee_header *h,
                           struct cubee_plan *plan);
// 日志在卡外，补丁重新推导一致后才可恢复。调用方负责独占分区。
int cubee_plan_load(const char *path, struct cubee_plan *plan);
int cubee_plan_save(const char *path, const struct cubee_plan *plan);
const char *cubee_fat_repair(struct cubee_disk *disk, const struct cubee_mount_identity *id,
                             const char *path, const struct cubee_plan *pending);
int cubee_startup_card(struct cubee_startup_check *check, int fd, uint64_t device,
                       const struct cubee_storage_options *o, const struct cubee_mount_identity *id);
// 挂载选择同时供格式化复核与启动创建目录使用。
int cubee_prepared(const struct cubee_storage_options *o, uint64_t device, bool *exists);
int cubee_empty_target(const char *path);
int cubee_prepare_tree(const struct cubee_storage_options *o, uint64_t device, const atomic_bool *stop);
#endif
