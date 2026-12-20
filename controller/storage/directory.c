// 录像目录所有操作相对于固定描述符，文件名禁止路径分隔符。
#include "storage_internal.h"
#include <dirent.h>
#include <sys/file.h>
#include <sys/syscall.h>

// 已打开的目录可能在卡拔出后仍可访问。每次文件操作前验证它仍是目标挂载。
int cubee_directory_check(struct cubee_directory *d)
{
    if (!d || d->fd < 0) return -EBADF;
    // 检查使用调用者当前挂载命名空间，与实际文件操作所在环境一致。
    // 限制总读取大小，异常挂载清单直接失败，不在内存保留无界文本。
    // 调用期间挂载仍可能变化，因此实际写操作还必须坚持 fd 相对寻址。
    struct cubee_storage_report report = {0};
    int rc = cubee_mount_status(&d->options,d->device,false,&report);
    if (rc) return rc;
    // 同时核对可见挂载点和挂载 ID，拒绝旧卷及被覆盖的目录。
    // 同路径上后来覆盖另一卷不能让旧描述符获得继续写入的授权。
    // 复用严格挂载解析，禁止后来出现的嵌套或堆叠挂载。
    if (*report.reason || report.mount_id != d->mount_id) return -ESTALE;
    struct stat st;
    // 最后核对仍然打开的目录对象，不能用 pathname 的 stat 替代。
    // 即使检查与卸载交错，fd 也只指向原卷，卡错误由系统调用返回。
    if (fstat(d->fd,&st)) return -errno;
    return (uint64_t)st.st_dev == d->device ? 0 : -ESTALE;
}

// 非阻塞打开可避免恶意命名管道阻塞控制线程。
// 文件类型在打开后检查，消除先 stat 后 open 的时间窗口。
static int cubee_regular(struct cubee_directory *d, const char *name, int flags)
{
    if (!cubee_leaf(name)) return -EINVAL;
    int rc = cubee_directory_check(d);
    if (rc) return rc;
    // NOFOLLOW 约束最后一级，与打开根目录时的逐级检查配合。
    // openat 始终相对固定根 fd，绝对路径仅用于诊断而不再解析。
    // 创建权限为 0600，FAT 实际权限还受已验证挂载掩码约束。
    int fd = openat(d->fd,name,flags|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK,0600);
    if (fd < 0) return -errno;
    struct stat st;
    // 对已经打开的对象检查类型，不能仅依据目录条目的名称。
    // 只有普通文件类型验证通过才移交关闭职责。
    // 此前的失败路径均在本函数释放描述符，调用者不会拿到半有效对象。
    if (fstat(fd,&st)) return cubee_done(fd,-errno);
    return S_ISREG(st.st_mode) ? fd : cubee_done(fd,-EINVAL);
}

// 新录像使用排他创建。已有成品只允许读取。
// create=true 时排他创建，绝不截断同名历史录像。
// 所有返回文件的关闭职责移交调用者。
int cubee_directory_open(struct cubee_directory *d, const char *name, bool create)
{
    return cubee_regular(d,name,create ? O_RDWR|O_CREAT|O_EXCL : O_RDONLY);
}

// 恢复只针对时序未完成的临时录像，拒绝对成品重新打开写端。
// 恢复者须先核对索引与分片摘要，再显式截取最后已提交边界。
// 恢复入口不含 CREAT 或 TRUNC，文件不存在时不能生成空替代物。
// 验证内容后截尾由上层显式执行，此函数只移交可写描述符。
int cubee_directory_writable(struct cubee_directory *d, const char *name)
{
    if (!name || strlen(name) < 8 || strcmp(name+strlen(name)-8,".partial")) return -EINVAL;
    return cubee_regular(d,name,O_RDWR);
}

// 唯一录像器持有独立锁描述符。读取目录的回放不争用这把锁。
int cubee_directory_lock(struct cubee_directory *d)
{
    // 锁文件可复用但绝不截断，内容不作为进程仍存活的证据。
    // 内核 flock 随描述符关闭释放，断电后留下零字节文件不阻止恢复。
    int fd = cubee_regular(d,".cubee-recorder.lock",O_RDWR|O_CREAT);
    if (fd < 0) return fd;
    // 非阻塞获取保证重复写入器立即失败，不在后台等待接管未知代际。
    // 上层持锁范围覆盖恢复、正常录制、循环删除及最终文件提交。
    return flock(fd,LOCK_EX|LOCK_NB) ? cubee_done(fd,-errno) : fd;
}

// 由内核原子执行禁止覆盖语义；旧内核不支持时返回真实错误。
// musl 的不同版本不都提供 renameat2 包装，因此使用 Linux 系统调用。
int cubee_directory_rename(struct cubee_directory *d, const char *old, const char *name, bool replace)
{
    // 调用者持有录像器排他锁，replace=false 时拒绝覆盖历史目标。
    // 索引快照允许替换已有索引，媒体发布与墓碑创建禁止覆盖。
    if (!cubee_leaf(old) || !cubee_leaf(name)) return -EINVAL;
    int rc = cubee_directory_check(d);
    if (rc) return rc;
    unsigned flags = replace ? 0 : 1u; // RENAME_NOREPLACE
    return syscall(SYS_renameat2,d->fd,old,d->fd,name,flags) ? -errno : 0;
}

// 不提供递归或目录删除语义。
// 上层必须先验证本应用文件标识、提交状态和删除事务。
// 是否属于已完成录像由上层索引事务确认，存储层不猜测可删除历史。
int cubee_directory_remove(struct cubee_directory *d, const char *name)
{
    if (!cubee_leaf(name)) return -EINVAL;
    int rc = cubee_directory_check(d);
    if (rc) return rc;
    return unlinkat(d->fd,name,0) ? -errno : 0;
}

// 重新打开同一目录获得独立偏移，从而允许同时扫描回放和索引。
// readdir 分批读取，逐个传递名称。中断回调后不再访问下一条。
int cubee_directory_names(struct cubee_directory *d, int (*visit)(const char *, void *), void *ctx)
{
    if (!visit) return -EINVAL;
    int rc = cubee_directory_check(d);
    if (rc) return rc;
    // 为每次遍历单独打开目录流，偏移不污染长期持有的根描述符。
    // 不按路径重新打开根，卸载后也不会开始扫描同名 NAND 目录。
    int fd = openat(d->fd,".",CUBEE_DIR_FLAGS);
    if (fd < 0) return -errno;
    DIR *dir = fdopendir(fd);
    if (!dir) return cubee_done(fd,-errno);
    while (!rc) {
        // 需要区分正常遍历结束和读取错误。
        // 回调中其他系统调用遗留的 errno 不参与下一次判断。
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            rc = -errno;
            break;
        }
        const char *s = entry->d_name;
        if (strcmp(s,".") && strcmp(s,"..")) rc = visit(s,ctx);
    }
    return closedir(dir) && !rc ? -errno : rc;
}

// 快照验证只查询同一已固定目录内的文件，不跟随链接。
// 将时间转为纳秒前检查范围，不能让畸形时间戳引起有符号溢出。
// 文件快照在固定根描述符上读取文件元数据。它只用于发现快照是否需要重读索引。
// 调用方须先打开并核对当前挂载，实际读写仍走完整的存储检查。
int cubee_directory_stamp(struct cubee_directory *d, const char *name, struct cubee_file_stamp *stamp)
{
    if (!d || !stamp || !cubee_leaf(name)) return -EINVAL;
    struct stat st;
    if (fstatat(d->fd,name,&st,AT_SYMLINK_NOFOLLOW)) return -errno;
    if (!S_ISREG(st.st_mode)) return -EINVAL;
    int64_t ns;
    if (__builtin_mul_overflow((int64_t)st.st_mtim.tv_sec,INT64_C(1000000000),&ns) ||
        __builtin_add_overflow(ns,st.st_mtim.tv_nsec,&ns)) return -EOVERFLOW;
    *stamp = (struct cubee_file_stamp){st.st_size,ns};
    return 0;
}

// 录制期间只需确认容量，不反复读取引导扇区。
int cubee_directory_capacity(struct cubee_directory *d, uint64_t *total, uint64_t *available)
{
    if (!total || !available) return -EINVAL;
    int rc = cubee_directory_check(d);
    if (rc) return rc;
    // 容量查询不重新按绝对路径 statfs，保持与正在写入的固定文件系统一致。
    // 删除后的实际簇释放也通过下一次此检查确认，而非凭逻辑字节猜测。
    struct cubee_storage_report r = {0};
    rc = cubee_capacity(d->fd,NULL,&r);
    if (rc) return rc;
    if (!r.ready && strcmp(r.reason,"no_available_space")) return -EROFS;
    *total = r.total_bytes;
    *available = r.available_bytes;
    return 0;
}

// 索引重命名后由提交方决定何时同步目录元数据。
// Sync 持久提交目录项，失败必须向上报告，不能伪造文件已发布。
int cubee_directory_sync(struct cubee_directory *d)
{
    return !d ? -EINVAL : fsync(d->fd) ? -errno : 0;
}

// 先使句柄失效，避免 close 失败后的重试误关已复用的描述符。
// Close 释放唯一的根目录描述符，调用方须先关闭所有子文件。
// 关闭对象之后不得再次调用其他方法。
int cubee_directory_close(struct cubee_directory *d)
{
    if (!d || d->fd < 0) return -EBADF;
    int fd = d->fd;
    d->fd = -1;
    return cubee_done(fd,0);
}
