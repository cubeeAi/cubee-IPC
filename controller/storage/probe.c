// 预检路径全程只读。普通文件、软链接和未挂载的空目录都不能充当录像卡。
#include "storage_internal.h"
#include <inttypes.h>
#include <sys/ioctl.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>

// 从根开始逐个目录打开。每一次都禁止跟随符号链接。
// 成功时只剩最后一个目录描述符，调用者负责释放。
// 三个路径必须是规范绝对路径，录像目录必须严格位于挂载点之下。
// 调用者须先完成规范路径校验。
int cubee_walk(const char *path)
{
    if (!cubee_clean_path(path)) return -EINVAL;
    // 逐级拆分只改写临时副本。
    // 调用者可能同时持有只读配置。
    char *copy = strdup(path);
    if (!copy) return -ENOMEM;
    // 首层本身是绝对路径，直接以 NOFOLLOW 打开；后续段均基于父 fd。
    // 避免在模拟器使用工具链 sysroot 作为临时目录的起点。
    char *rest = strchr(copy+1,'/');
    if (rest) *rest++ = 0;
    int fd = open(copy,CUBEE_DIR_FLAGS);
    if (fd < 0) fd = -errno;
    char *tail = NULL;
    for (char *p = rest ? strtok_r(rest,"/",&tail) : NULL; fd >= 0 && p; p = strtok_r(NULL,"/",&tail)) {
        // 逐级 O_NOFOLLOW 确保任一祖先目录都不能用链接跳到其他卷。
        // 失败时释放刚取得的唯一描述符，不保留半初始化对象。
        int next = openat(fd,p,CUBEE_DIR_FLAGS);
        int rc = cubee_done(fd,next < 0 ? -errno : 0);
        if (rc && next >= 0) rc = cubee_done(next,rc);
        fd = rc ? rc : next;
    }
    free(copy);
    return fd;
}

// 只有目录文件系统的内核卷号和分区启动扇区一致才发布卷号。
// 部分内核不提供 ioctl，普通容量探测仍可使用，删除和格式化保持关闭。
static void cubee_volume(int fd, const unsigned char *p, struct cubee_storage_report *r)
{
    // volume_id 只报告已由引导扇区和挂载目录共同确认的 FAT 卷序列。
    // mountID 绑定本次卷号观测，打开写入目录时只复用同一挂载代际的结果。
    char volume[9], mounted[9];
    uint32_t serial;
    uint64_t id;
    // FAT_IOCTL_GET_VOLUME_ID 返回的是 32 位序列号。
    // 统一格式后才能和引导扇区、平台下发的十六进制值对应。
    if (cubee_fat_serial(p,volume) || ioctl(fd,0x80047213UL,&serial) ||
        snprintf(mounted,sizeof(mounted),"%08" PRIX32,serial) != 8 || strcmp(volume,mounted) ||
        cubee_mount_id(fd,&id) || id != r->mount_id) return;
    memcpy(r->volume_id,volume,sizeof(volume));
}

// 用户可用块数不包含内核保留区，不能由总量减已用量推算。
// 容量字段在 ARMv7 也统一使用 64 位，乘法前检查上界。
int cubee_capacity(int fd, const unsigned char *sector, struct cubee_storage_report *r)
{
    // 从已打开目录读取实际文件系统统计，不重新根据路径查找。
    // 目录被卸载时此描述符仍指向原文件系统，不会自动转到 NAND。
    struct statfs fs;
    if (fstatfs(fd,&fs)) return -errno;
    // 挂载表之后再次检查只读状态，覆盖检查期间改为只读的情况。
    // 设备健康和写入成功仍需后续实测，不能由本标志推断。
    if (fs.f_flags & ST_RDONLY) {
        r->reason = "read_only_filesystem";
        return 0;
    }
    // 块大小为零不能用于容量换算。
    // 空闲块超过总块数时应拒绝相减，避免计算出错误的已用容量。
    if (fs.f_bsize <= 0 || fs.f_bfree > fs.f_blocks) return -EINVAL;
    uint64_t block = (uint64_t)fs.f_bsize;
    if (fs.f_blocks > UINT64_MAX/block || fs.f_bavail > UINT64_MAX/block) return -EOVERFLOW;
    // 总容量与当前可用空间均按文件系统提供的块大小换算。
    // 不把设备标称容量或 Linux/MMZ 内存当作录像可用空间。
    r->used_bytes = (fs.f_blocks-fs.f_bfree)*block;
    r->available_bytes = fs.f_bavail*block;
    r->total_bytes = fs.f_blocks*block;
    // 使用当前目录的文件系统类型和描述符核实卷号。卡满时仍可报告已确认的标识。
    if (sector && fs.f_type == 0x4d44) cubee_volume(fd,sector,r);
    // 这里只拒绝完全无空间，未来录像器还须施加片段与保留余量预算。
    // 本工具不会为了通过检查而删除最旧文件。
    r->ready = r->available_bytes != 0;
    r->reason = r->ready ? "read_only_preflight_passed" : "no_available_space";
    return 0;
}

// 保留分区描述符直至目录和卷身份核对完毕，避免两次打开跨越换卡。
// 业务性拒绝保留 reason，系统调用失败另带负 errno。
static int cubee_probe_partition(int part, const struct cubee_storage_options *o,
                                 struct cubee_storage_report *r)
{
    struct stat st;
    // fstat 查询刚刚打开的对象，不能只检查同名路径的文件属性。
    // rdev 表示设备身份，dev 表示设备节点所在文件系统，两者不可混用。
    if (fstat(part,&st)) return -errno;
    // 常规文件或字符设备即使含有 FAT 签名也不能通过。
    // 此拒绝表示设备类型不符合要求，区别于读取失败。
    if (!S_ISBLK(st.st_mode)) {
        r->reason = "not_block_device";
        return 0;
    }
    // 最多读取一扇区，输出仅为已识别的类型，不输出原始内容。
    // 不完整扇区也必须报告读取失败。
    unsigned char sector[512];
    ssize_t bytes = pread(part,sector,sizeof(sector),0);
    if (bytes != 512) return bytes < 0 ? -errno : -EIO;
    // 类型提示只用于说明兼容性，不触发驱动加载或介质转换。
    // 后续始终依据真实挂载表选择文件系统和设备。
    r->signature = cubee_signature(sector);
    uint64_t device = st.st_rdev;
    // 身份使用无符号内核设备号，避免 ARMv7 整数宽度截断。
    // 相同挂载点名称仍可能来自 U 盘或根分区，必须核对 major:minor。
    int rc = cubee_mount_status(o,device,false,r);
    if (rc || *r->reason) return rc;
    // 只有独立挂载点与设备身份确认后才报告实际文件系统。
    // 未挂载时保留字段为空，不能把引导签名当作挂载成功。
    int fd = cubee_walk(o->recording_root);
    if (fd < 0) {
        r->reason = "recording_directory_unavailable";
        return fd;
    }
    // 设备号二次核对可发现检查挂载表后目录被替换的多数情况。
    if (fstat(fd,&st)) rc = -errno;
    else if ((uint64_t)st.st_dev != device) r->reason = "directory_device_changed";
    else rc = cubee_capacity(fd,sector,r);
    return cubee_done(fd,rc);
}

// 失败快照不会沿用上一次成功的容量或卡号。
int cubee_storage_probe(const struct cubee_storage_options *o, struct cubee_storage_report *out)
{
    if (!out) return -EINVAL;
    // 所有早退都不能留下虚假的容量或成功标志。
    *out = (struct cubee_storage_report){.reason="", .signature=""};
    int rc = cubee_storage_validate(o,NULL);
    if (rc) return rc;
    // O_NOFOLLOW 拒绝设备路径末端的符号链接。
    // 不运行外部命令，不让环境变量决定目标设备。
    int part = open(o->device,CUBEE_PART_FLAGS);
    if (part < 0) {
        out->reason = "device_unavailable";
        return -errno;
    }
    rc = cubee_done(part,cubee_probe_partition(part,o,out));
    if (rc) out->ready = false;
    return rc;
}

// 允许卡满时打开删除句柄，但不绕过只读、挂载身份和卷号检查。
// 目录身份包含 inode，避免重建目录后继续命中原有回放缓存。
int cubee_storage_open(const struct cubee_storage_options *o, bool allow_full,
                       struct cubee_directory *out)
{
    if (!out) return -EINVAL;
    *out = (struct cubee_directory){.fd=-1};
    // 第一次 Probe 排除未挂载、错分区、只读及软链接等配置问题。
    // 这只是快照，接下来必须固定描述符并再次核对挂载代际。
    // 本入口不创建目录，介质准备与实际写入授权在调用之前完成。
    struct cubee_storage_report r;
    int rc = cubee_storage_probe(o,&r);
    if (rc) return rc;
    if (!r.ready && (!allow_full || strcmp(r.reason,"no_available_space"))) return -ENODEV;
    // 先记录实际对象的设备号，再读 fdinfo 获取挂载身份，二者含义不同。
    // 同设备号重新插卡或重新挂载仍需新对象，不能沿用旧目录作为写许可。
    int fd = cubee_walk(o->recording_root);
    if (fd < 0) return fd;
    struct stat st;
    if (fstat(fd,&st)) return cubee_done(fd,-errno);
    struct cubee_directory d = {.fd=fd,.options=*o,.device=st.st_dev};
    rc = cubee_mount_id(fd,&d.mount_id);
    if (!rc && d.mount_id != r.mount_id) rc = -ESTALE;
    if (!rc) rc = cubee_directory_check(&d);
    if (rc) return cubee_done(fd,rc);
    // 探测和固定写入目录之间可能换卡。同一代际才允许把探测到的卷号交给录像索引。
    memcpy(d.volume_id,r.volume_id,9);
    int n = snprintf(d.identity,sizeof(d.identity),"%" PRIu64 ":%" PRIu64 ":%" PRIu64,
                     d.mount_id,d.device,(uint64_t)st.st_ino);
    if (n < 0 || (size_t)n >= sizeof(d.identity)) return cubee_done(fd,-EOVERFLOW);
    *out = d;
    return 0;
}
