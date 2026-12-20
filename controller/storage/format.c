// 格式化只允许已挂载、卷身份已核实的专用 FAT32 分区。
// 操作前必须在卡外保存原卷和截止时间，重启禁止自行重做格式化。
// 卷号相同不能单独构成格式化授权。
// 物理 CID、主次设备号和分区几何必须与格式化前读取值一致。
// 只处理单一分区，不写入整卡分区表。
#include "fat.h"
#include <signal.h>
#include <sys/mount.h>
#include <sys/wait.h>

// 退出请求和超时使用同一路径停止工作，单调时钟不受校时影响。
static int cubee_time_left(const struct cubee_format_job *job, time_t deadline)
{
    // 本轮有独立于网络超时的介质操作预算。
    // 系统调用已经进入内核时，取消只影响后续阶段。
    if (job->stop && atomic_load(job->stop)) return -ECANCELED;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now)) return -errno;
    return now.tv_sec < deadline ? 0 : -ETIMEDOUT;
}

// 仅对忙状态短时间重试，不使用延迟卸载或强制卸载。
// 每轮重新检查专属挂载，热插拔后不继续操作同一路径。
static int cubee_unmount(const struct cubee_storage_options *o, const struct cubee_format_job *job,
                         uint64_t device)
{
    // 卸载阶段共享四秒预算。
    // 忙状态可以来自尚未关闭的目录句柄，等待期间不强行抢占。
    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC,&start)) return -errno;
    for (;;) {
        bool exists;
        int rc = cubee_prepared(o,device,&exists);
        if (rc || !exists) return rc ? rc : -ESTALE;
        rc = cubee_time_left(job,start.tv_sec+4);
        if (rc) return rc;
        // 卸载成功后再次读取挂载表。
        // 如果管理程序已经将卡重新挂载，禁止启动格式化工具。
        if (!umount2(o->mount_point,0)) {
            rc = cubee_prepared(o,device,&exists);
            return rc ? rc : exists ? -EBUSY : 0;
        }
        // 只有明确的 EBUSY 可能通过等待自行解除。
        // 权限和身份不一致需要上层重新判断。
        if (errno != EBUSY) return -errno;
        if (nanosleep(&(struct timespec){.tv_nsec=200000000},NULL) && errno != EINTR) return -errno;
    }
}

// 指定唯一格式化程序和卷标。工具只接收从已验证分区继承的 fd 3。
// fork 后仅调用异步信号安全函数，不从 PATH 查找或拼接设备名。
static int cubee_mkfs(int fd, const struct cubee_format_job *job, time_t deadline)
{
    int rc = cubee_time_left(job,deadline);
    if (rc) return rc;
    // 子进程不会继承非必要环境变量。
    // 命令行由固定常量构成，不能注入平台下发的选项。
    pid_t pid = fork();
    if (pid < 0) return -errno;
    if (!pid) {
        // 原分区可能已经占用描述符 3。
        // 此时 dup2 不清除 CLOEXEC，必须显式更新标志。
        if (dup2(fd,3) < 0 || fcntl(3,F_SETFD,0) < 0) _exit(126);
        // 工具输出可能包含卷标或设备信息，不进入平台日志。
        // 失败只通过进程状态向上报告。
        int nullfd = open("/dev/null",O_RDWR|O_CLOEXEC);
        if (nullfd < 0 || dup2(nullfd,0) < 0 || dup2(nullfd,1) < 0 || dup2(nullfd,2) < 0) _exit(126);
        char *args[] = {"/sbin/mkfs.vfat","-n","CUBEE_REC","/proc/self/fd/3",NULL};
        char *env[] = {"PATH=/sbin:/bin",NULL};
        execve(args[0],args,env);
        _exit(127);
    }
    // 父进程保留原分区描述符直到新卷号已确认。
    // 只等待本次派生的进程，不能回收媒体进程。
    int status;
    for (;;) {
        pid_t done = waitpid(pid,&status,WNOHANG);
        // 信号中止不算格式化成功。
        // 即使退出码为零，之后仍要核对启动扇区。
        if (done == pid) return WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : -EIO;
        if (done < 0 && errno != EINTR) return -errno;
        rc = cubee_time_left(job,deadline);
        if (rc) break;
        if (nanosleep(&(struct timespec){.tv_nsec=100000000},NULL) && errno != EINTR) {
            rc = -errno;
            break;
        }
    }
    // 取消后必须等待子进程退出，不能让它继续写入随后被重新挂载的分区。
    if (kill(pid,SIGKILL) && errno != ESRCH) return -errno;
    while (waitpid(pid,&status,0) < 0) if (errno != EINTR) return -errno;
    return rc;
}

// 重启只允许对已经提交新卷号的作业执行该步骤。
int cubee_storage_verify(const struct cubee_storage_options *o, const struct cubee_mount_identity *id,
                         struct cubee_storage_report *report)
{
    // 只有挂载、容量和卷号全部通过才能对平台报告成功。
    // 验证缺少必要条件不会触发新的破坏性动作。
    if (!report) return -EINVAL;
    bool mounted;
    int rc = cubee_storage_prepare(o,id,&mounted);
    if (!rc) rc = cubee_storage_probe(o,report);
    if (!rc && (!report->ready || strcasecmp(report->volume_id,id->volume_id))) rc = -ESTALE;
    return rc;
}

// 原卡允许空间耗尽。未预设身份时仍从系统设备树读取 CID 和分区几何。
// 全部破坏性动作前都保留同一块设备的描述符，不重新解析设备路径。
int cubee_storage_format(const struct cubee_storage_options *o, const struct cubee_mount_identity *id,
                         const struct cubee_format_job *job, struct cubee_storage_report *report)
{
    // 调用者必须已经释放录像、回放和待机目录。
    // 进度函数是后续危险操作的必要前提，没有日志时拒绝执行。
    if (!job || !job->progress || !report || cubee_storage_validate(o,id)) return -EINVAL;
    struct timespec start;
    if (clock_gettime(CLOCK_MONOTONIC,&start)) return -errno;
    int rc = cubee_time_left(job,start.tv_sec+180);
    if (!rc) rc = cubee_storage_probe(o,report);
    if (rc) return rc;
    // 卡满仍可执行维护。
    // 缺少由内核和引导扇区共同确认的卷号则不允许继续。
    if (!cubee_volume_valid(report->volume_id) || (!report->ready && strcmp(report->reason,"no_available_space")) ||
        (id && strcasecmp(report->volume_id,id->volume_id))) return -ESTALE;
    // major:minor 来自已打开对象的 st_rdev，不能用设备节点所在的 st_dev 替代。
    // 设备号复用仍需后面的 CID、边界和卷序列再次确认。
    int fd = open(o->device,CUBEE_PART_FLAGS);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd,&st)) return cubee_done(fd,-errno);
    if (!S_ISBLK(st.st_mode)) return cubee_done(fd,-ENOTBLK);
    uint64_t device = st.st_rdev;
    struct cubee_mount_identity current;
    // 预设卡沿用原始配置的 CID 和几何信息。
    // 未预设的卡只能核对当前真实设备，不能猜测容量。
    if (id) {
        current = *id;
        memcpy(current.volume_id,report->volume_id,9);
    } else rc = cubee_card_read(o,device,report->volume_id,&current);
    if (!rc) rc = cubee_card_match(fd,o,device,&current);
    // 验证板上工具存在且具有执行权限。
    // 无法执行时不应先卸载可用卷。
    if (!rc && (stat("/sbin/mkfs.vfat",&st) || !S_ISREG(st.st_mode) || !(st.st_mode&0111))) rc = -ENOEXEC;
    bool exists;
    if (!rc) rc = cubee_prepared(o,device,&exists);
    if (!rc && !exists) rc = -ESTALE;
    // 持久化失败必须在卸载前返回。
    if (!rc) rc = job->progress(job->ctx,"formatting",&current);
    // 卸载会触发内核写回和 FAT 清洁标志更新。
    // 工具运行前必须再次以原描述符验证介质。
    if (!rc) rc = cubee_unmount(o,job,device);
    if (!rc) rc = cubee_card_match(fd,o,device,&current);
    if (!rc) rc = cubee_mkfs(fd,job,start.tv_sec+180);
    // 工具退出后显式同步分区。
    // 禁止从格式化工具文本输出提取新卷身份。
    if (!rc && fsync(fd)) rc = -errno;
    unsigned char sector[512];
    if (!rc && pread(fd,sector,512,0) != 512) rc = -EIO;
    // FAT 序列按小端读取后转为规范十六进制数值，避免把字节显示顺序误当序列。
    // 匹配头部只证明可尝试挂载，最终还须内核挂载及目录后置检查通过。
    if (!rc) rc = cubee_fat_serial(sector,current.volume_id);
    if (!rc) rc = cubee_card_match(fd,o,device,&current);
    // 该阶段持久化后重启只允许重验新卷。
    // 旧卷号不能继续用于接单或删除。
    if (!rc) rc = job->progress(job->ctx,"verifying",&current);
    if (!rc) rc = cubee_time_left(job,start.tv_sec+180);
    if (!rc) rc = cubee_storage_verify(o,&current,report);
    return cubee_done(fd,rc);
}
