// 开发诊断守护器：限制本次子进程组，并采样 Linux 内存余量。
// RSS 与 MemAvailable 采样存在时间间隙，不是内核物理内存硬限制。
// 只终止自己创建的进程组，不操作正在运行的正式媒体服务。
// 返回码区分预算拒绝、超时、监控故障与子进程原始退出结果。
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// 诊断日志使用内核文件大小限制，避免长时间测试写满存储。
// 编译时允许配置预算，但范围必须保持在 1 KiB 到 1 MiB。
#ifndef CUBEE_GUARD_MAX_FILE_BYTES
#define CUBEE_GUARD_MAX_FILE_BYTES (128 * 1024)
#endif
#if CUBEE_GUARD_MAX_FILE_BYTES < 1024 || CUBEE_GUARD_MAX_FILE_BYTES > 1024 * 1024
#error "diagnostic file limit must be between 1 KiB and 1 MiB"
#endif

/* Developer diagnostic only. RSS/available-memory checks are sampled, not a
 * kernel-enforced physical-memory limit. Only the child process group is killed.
 */
static volatile sig_atomic_t cubee_interrupted;

// cubee_signal 只记录中断编号，停止动作由采样循环执行。
// 避免在信号上下文里运行日志、等待或资源清理。
static void cubee_signal(int signo)
{
    cubee_interrupted = signo;
}

// cubee_number 严格解析有上限的无符号十进制参数。
// 拒绝符号、尾部字符和溢出；是否允许零由具体参数决定。
static int cubee_number(const char *text, unsigned long maximum, unsigned long *value)
{
    char *end;
    errno = 0;
    if (*text < '0' || *text > '9') {
        return -1;
    }
    *value = strtoul(text, &end, 10);
    return errno || *end || *value > maximum ? -1 : 0;
}

// cubee_metric 在 proc 文本中查找指定的 KiB 指标。
// 固定行缓冲与单位检查避免把其他格式误认为内存数字。
// 读取或关闭失败都返回错误，调用方决定是否停止诊断。
static int cubee_metric(const char *path, const char *key, unsigned long *value)
{
    // proc 行读取使用固定缓冲。
    // 不按不受信任内容长度分配。
    char line[256];
    char units[8];
    FILE *file = fopen(path, "r");
    int found = -1;
    if (!file) {
        return -1;
    }
    while (fgets(line, sizeof(line), file)) {
        // 只匹配预期字段开头。
        // 不从其他内存指标猜测目标值。
        if (strncmp(line, key, strlen(key)) == 0) {
            if (sscanf(line + strlen(key), "%lu %7s", value, units) == 2 &&
                strcmp(units, "kB") == 0) {
                found = 0;
            }
            break;
        }
    }
    // 读错误与关闭错误分别保存。
    // 不能成功解析一行就忽略后续文件故障。
    int read_error = ferror(file);
    int close_error = fclose(file);
    if (read_error || close_error != 0) {
        return -1;
    }
    return found;
}

// cubee_milliseconds 读取单调毫秒用于运行预算。
// 读取失败使用 ULLONG_MAX 哨兵，不与正常零时长混淆。
static unsigned long long cubee_milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return ULLONG_MAX;
    }
    return (unsigned long long)now.tv_sec * 1000 + (unsigned long long)now.tv_nsec / 1000000;
}

// cubee_limit 同时设置软硬资源上限。
// 只在 fork 后的诊断子进程调用，不改变父进程或其他服务。
static int cubee_limit(int resource, rlim_t value)
{
    // 软硬限制同步收紧。
    // 子进程不能简单调高软限制绕过。
    struct rlimit limit = {value, value};
    return setrlimit(resource, &limit);
}

// cubee_child 为待测程序建立独立进程组和私有新日志。
// 禁止 core，限制日志大小、CPU、句柄、地址空间和数据段。
// 明确提高子进程 OOM 评分后 exec，任一前置操作失败退出 126。
// 地址空间限制不是实时物理内存保证，仍需父进程采样。
static void cubee_child(const char *output, char **command, unsigned long seconds)
{
    int fd;
    // 先建立独立进程组再执行程序。
    // 后续终止范围限定于本次诊断。
    if (setpgid(0, 0) != 0) {
        _exit(126);
    }
    // 日志要求全新路径且权限 0600，不覆盖既有诊断或应用文件。
    // stdout 和 stderr 统一定向到受大小限制的文件。
    fd = open(output, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) {
        _exit(126);
    }
    // 资源限制全部在 exec 前落实，失败时不启动待测程序。
    // 1 GiB 虚拟地址上限与 64 MiB 数据段上限不等于可用实时内存。
    if (close(fd) != 0 || cubee_limit(RLIMIT_CORE, 0) != 0 ||
        cubee_limit(RLIMIT_FSIZE, CUBEE_GUARD_MAX_FILE_BYTES) != 0 ||
        cubee_limit(RLIMIT_CPU, seconds + 2) != 0 ||
        cubee_limit(RLIMIT_NOFILE, 32) != 0 ||
        cubee_limit(RLIMIT_AS, (rlim_t)1024 * 1024 * 1024) != 0 ||
        cubee_limit(RLIMIT_DATA, (rlim_t)64 * 1024 * 1024) != 0) {
        perror("child resource limits");
        _exit(126);
    }
    /* Prefer this diagnostic child if the kernel nevertheless encounters OOM.
     * This is not prevention and does not replace the sampling reserve.
     */
    // 仅提高诊断子进程的 OOM 评分。
    // 不改变正式服务的优先级。
    fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, "1000", 4) != 4) {
        perror("child oom_score_adj");
        _exit(126);
    }
    if (close(fd) != 0) {
        _exit(126);
    }
    // 替换完成后没有额外 shell。
    // 参数保持调用者原来提供的边界。
    execvp(command[0], command);
    perror("child exec");
    _exit(126);
}

// cubee_stop 尝试终止本次诊断的进程组及直接子进程。
// 负 PID 只指向本次已建立的组，ESRCH 视为目标已退出。
// 单独终止子进程覆盖组建立失败的情况。
static void cubee_stop(pid_t child)
{
    if (kill(-child, SIGKILL) != 0 && errno != ESRCH) {
        perror("kill diagnostic group");
    }
    if (kill(child, SIGKILL) != 0 && errno != ESRCH) {
        perror("kill diagnostic child");
    }
}

// main 在内存余量满足条件后启动并监视一个诊断命令。
// 每十毫秒检查子进程状态、RSS、全局余量及总运行时限。
// 命中预算或取消时终止本次进程组，并等待内核回收统计。
// 汇总同时保留采样峰值与 wait4 的真实峰值，不以理论值代替。
int main(int argc, char **argv)
{
    unsigned long seconds, rss_limit, reserve, available;
    unsigned long min_available, max_sample_rss = 0;
    unsigned long long started, now, reported = 0;
    // 默认按子进程自然退出分类。
    // 守护器触发原因只记录第一次。
    const char *reason = "child_exit";
    struct rusage usage;
    struct sigaction action;
    // 每十毫秒采样存在不可见间隙。
    // 峰值还须参考 wait4 的内核统计。
    struct timespec interval = {0, 10000000};
    char status_path[64];
    pid_t child, waited;
    int status = 0, result = 0;

    // 参数使用固定位置，分隔符后保留程序及其完整参数。
    // 时长最多一小时，RSS 必须非零，保留余量允许为零。
    if (argc < 7 || strcmp(argv[5], "--") != 0 ||
        cubee_number(argv[1], 3600, &seconds) != 0 || seconds == 0 ||
        cubee_number(argv[2], 1048576, &rss_limit) != 0 || rss_limit == 0 ||
        cubee_number(argv[3], 1000000000, &reserve) != 0) {
        fprintf(stderr, "usage: %s SECONDS MAX_RSS_KIB MIN_AVAILABLE_KIB CHILD_LOG -- PROGRAM [ARGS]\n", argv[0]);
        return 2;
    }
    // 先读取实际 MemAvailable，缺失或不足时拒绝 fork。
    // 此处检查的是 Linux 内存，不包含 MMZ 或存储空间。
    if (cubee_metric("/proc/meminfo", "MemAvailable:", &available) != 0) {
        fprintf(stderr, "cannot read MemAvailable; child not started\n");
        return 126;
    }
    // 启动前余量不足直接拒绝。
    // 拒绝码与待测程序失败分别报告。
    if (available <= reserve) {
        printf("refused available_kib=%lu reserve_kib=%lu\n", available, reserve);
        return 125;
    }
    // 最低余量从本次真实读数初始化。
    // 不填预估的 Linux 可用容量。
    min_available = available;
    started = cubee_milliseconds();
    if (started == ULLONG_MAX) {
        return 126;
    }
    memset(&action, 0, sizeof(action));
    action.sa_handler = cubee_signal;
    if (sigemptyset(&action.sa_mask) != 0 || sigaction(SIGINT, &action, NULL) != 0 ||
        sigaction(SIGTERM, &action, NULL) != 0) {
        perror("signal setup");
        return 126;
    }
    // fork 前刷新输出，避免父子进程重复冲刷同一缓冲。
    // 父子双方尝试建立进程组，覆盖 exec 与调度顺序的竞争。
    fflush(NULL);
    child = fork();
    if (child < 0) {
        perror("fork");
        return 126;
    }
    if (child == 0) {
        cubee_child(argv[4], &argv[6], seconds);
    }
    // 父进程也建立组以覆盖调度竞争。
    // 组设置失败立即终止诊断。
    if (setpgid(child, child) != 0 && errno != EACCES && errno != ESRCH) {
        perror("parent setpgid");
        cubee_stop(child);
        result = 126;
        reason = "group_setup";
    }
    // proc 路径使用固定缓冲并检查截断，禁止采样错误 PID 路径。
    if (snprintf(status_path, sizeof(status_path), "/proc/%ld/status", (long)child) >= (int)sizeof(status_path)) {
        cubee_stop(child);
        result = 126;
        reason = "status_path";
    }
    // 输出记录实际 PID 和本轮预算。
    // 不把地址空间上限描述成物理可用内存。
    printf("guard child=%ld rss_limit_kib=%lu reserve_kib=%lu poll_ms=10 as_limit_mib=1024 data_limit_mib=64\n", (long)child, rss_limit, reserve);
    fflush(stdout);
    for (;;) {
        // 每轮重置可选 RSS，避免沿用已退出进程的旧读数。
        unsigned long rss = 0;
        // WNOHANG 保证监视循环不会阻塞等待进程结束。
        // 子进程退出时同时取得 rusage，用于覆盖最终采样缺口。
        waited = wait4(child, &status, WNOHANG, &usage);
        // 只有目标子进程回收后退出采样。
        // rusage 此时才是完整运行统计。
        if (waited == child) {
            break;
        }
        // EINTR 可以继续等待。
        // 其他回收错误不能继续假装监视有效。
        if (waited < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("wait4");
            cubee_stop(child);
            return 126;
        }
        // 时钟或全局内存指标失效即停止诊断，不能在失去监视后继续运行。
        now = cubee_milliseconds();
        if (now == ULLONG_MAX || cubee_metric("/proc/meminfo", "MemAvailable:", &available) != 0) {
            if (!result) { result = 126; reason = "monitor_failed"; }
        } else {
            // Linux 余量与子进程 RSS 分别取极值。
            // 不能用其中一项替代另一项。
            if (available < min_available) { min_available = available; }
            /* /proc may disappear or omit VmRSS as the child exits. wait4
             * supplies the kernel peak even when the final sample is absent.
             */
            (void)cubee_metric(status_path, "VmRSS:", &rss);
            // 采样峰值只包含采到的时刻。
            // 不与内核全运行峰值混为一谈。
            if (rss > max_sample_rss) { max_sample_rss = rss; }
            // 首次触发原因优先保留，后续采样不覆盖已有失败分类。
            // 余量不足和 RSS 超限均为预算终止，而不是普通成功退出。
            if (!result && (available <= reserve || rss > rss_limit)) {
                result = 125; reason = "memory_budget";
            }
            // 运行时间同样有硬预算。
            // 内存未超限也不能无限执行。
            if (!result && now - started >= seconds * 1000ULL) {
                result = 124; reason = "deadline";
            }
            // 日志每秒汇总一次，监控本身仍保持十毫秒采样周期。
            // 避免把高频监控输出变成额外存储和调度压力。
            if (now - started >= reported) {
                printf("sample elapsed_ms=%llu rss_kib=%lu available_kib=%lu\n", now-started, rss, available);
                fflush(stdout);
                reported = now - started + 1000;
            }
        }
        // 收到外部信号后转换为常用的 128 加信号编号返回码。
        // 与预算失败一样经本次子进程组清理，不直接退出遗留子进程。
        if (!result && cubee_interrupted) {
            result = 128 + cubee_interrupted; reason = "interrupted";
        }
        // 已经触发停止则继续终止到子进程退出。
        // 最终仍走 wait4 回收资源。
        if (result) {
            cubee_stop(child);
        }
        // 采样间隔可被信号打断。
        // 循环继续前重新完成短暂停顿。
        while (nanosleep(&interval, NULL) != 0 && errno == EINTR) { }
    }
    // 短时峰值可能发生在两次采样之间。
    // 退出后再核对内核峰值，发现超限仍判预算失败。
    if (!result && (unsigned long)usage.ru_maxrss > rss_limit) {
        result = 125; reason = "post_exit_rss_budget";
    }
    // 没有守护器自身故障时，保留子进程退出或信号结果。
    // 最终报告中的 RSS、时间和余量均来自本次实际观测。
    // 没有守护错误时透传程序结论。
    if (!result) {
        result = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    // 最终耗时来自单调时钟。
    // 时钟失效不伪造实际持续时间。
    now = cubee_milliseconds();
    printf("result code=%d reason=%s elapsed_ms=%llu sampled_rss_kib=%lu peak_rss_kib=%ld min_available_kib=%lu user_ms=%lld system_ms=%lld child_status=%d\n",
        result, reason, now == ULLONG_MAX ? 0 : now-started, max_sample_rss,
        // 峰值与最低余量来自观测。
        // 单位沿用 Linux 的 KiB。
        usage.ru_maxrss, min_available,
        (long long)usage.ru_utime.tv_sec*1000 + usage.ru_utime.tv_usec/1000,
        (long long)usage.ru_stime.tv_sec*1000 + usage.ru_stime.tv_usec/1000, status);
    return result;
}
