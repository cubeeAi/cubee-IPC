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

static void cubee_signal(int signo)
{
    cubee_interrupted = signo;
}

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

static int cubee_metric(const char *path, const char *key, unsigned long *value)
{
    char line[256];
    char units[8];
    FILE *file = fopen(path, "r");
    int found = -1;
    if (!file) {
        return -1;
    }
    while (fgets(line, sizeof(line), file)) {
        if (strncmp(line, key, strlen(key)) == 0) {
            if (sscanf(line + strlen(key), "%lu %7s", value, units) == 2 &&
                strcmp(units, "kB") == 0) {
                found = 0;
            }
            break;
        }
    }
    int read_error = ferror(file);
    int close_error = fclose(file);
    if (read_error || close_error != 0) {
        return -1;
    }
    return found;
}

static unsigned long long cubee_milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return ULLONG_MAX;
    }
    return (unsigned long long)now.tv_sec * 1000 + (unsigned long long)now.tv_nsec / 1000000;
}

static int cubee_limit(int resource, rlim_t value)
{
    struct rlimit limit = {value, value};
    return setrlimit(resource, &limit);
}

static void cubee_child(const char *output, char **command, unsigned long seconds)
{
    int fd;
    if (setpgid(0, 0) != 0) {
        _exit(126);
    }
    fd = open(output, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) {
        _exit(126);
    }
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
    fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
    if (fd < 0 || write(fd, "1000", 4) != 4) {
        perror("child oom_score_adj");
        _exit(126);
    }
    if (close(fd) != 0) {
        _exit(126);
    }
    execvp(command[0], command);
    perror("child exec");
    _exit(126);
}

static void cubee_stop(pid_t child)
{
    if (kill(-child, SIGKILL) != 0 && errno != ESRCH) {
        perror("kill diagnostic group");
    }
    if (kill(child, SIGKILL) != 0 && errno != ESRCH) {
        perror("kill diagnostic child");
    }
}

int main(int argc, char **argv)
{
    unsigned long seconds, rss_limit, reserve, available;
    unsigned long min_available, max_sample_rss = 0;
    unsigned long long started, now, reported = 0;
    const char *reason = "child_exit";
    struct rusage usage;
    struct sigaction action;
    struct timespec interval = {0, 10000000};
    char status_path[64];
    pid_t child, waited;
    int status = 0, result = 0;

    if (argc < 7 || strcmp(argv[5], "--") != 0 ||
        cubee_number(argv[1], 3600, &seconds) != 0 || seconds == 0 ||
        cubee_number(argv[2], 1048576, &rss_limit) != 0 || rss_limit == 0 ||
        cubee_number(argv[3], 1000000000, &reserve) != 0) {
        fprintf(stderr, "usage: %s SECONDS MAX_RSS_KIB MIN_AVAILABLE_KIB CHILD_LOG -- PROGRAM [ARGS]\n", argv[0]);
        return 2;
    }
    if (cubee_metric("/proc/meminfo", "MemAvailable:", &available) != 0) {
        fprintf(stderr, "cannot read MemAvailable; child not started\n");
        return 126;
    }
    if (available <= reserve) {
        printf("refused available_kib=%lu reserve_kib=%lu\n", available, reserve);
        return 125;
    }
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
    fflush(NULL);
    child = fork();
    if (child < 0) {
        perror("fork");
        return 126;
    }
    if (child == 0) {
        cubee_child(argv[4], &argv[6], seconds);
    }
    if (setpgid(child, child) != 0 && errno != EACCES && errno != ESRCH) {
        perror("parent setpgid");
        cubee_stop(child);
        result = 126;
        reason = "group_setup";
    }
    if (snprintf(status_path, sizeof(status_path), "/proc/%ld/status", (long)child) >= (int)sizeof(status_path)) {
        cubee_stop(child);
        result = 126;
        reason = "status_path";
    }
    printf("guard child=%ld rss_limit_kib=%lu reserve_kib=%lu poll_ms=10 as_limit_mib=1024 data_limit_mib=64\n", (long)child, rss_limit, reserve);
    fflush(stdout);
    for (;;) {
        unsigned long rss = 0;
        waited = wait4(child, &status, WNOHANG, &usage);
        if (waited == child) {
            break;
        }
        if (waited < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("wait4");
            cubee_stop(child);
            return 126;
        }
        now = cubee_milliseconds();
        if (now == ULLONG_MAX || cubee_metric("/proc/meminfo", "MemAvailable:", &available) != 0) {
            if (!result) { result = 126; reason = "monitor_failed"; }
        } else {
            if (available < min_available) { min_available = available; }
            /* /proc may disappear or omit VmRSS as the child exits. wait4
             * supplies the kernel peak even when the final sample is absent.
             */
            (void)cubee_metric(status_path, "VmRSS:", &rss);
            if (rss > max_sample_rss) { max_sample_rss = rss; }
            if (!result && (available <= reserve || rss > rss_limit)) {
                result = 125; reason = "memory_budget";
            }
            if (!result && now - started >= seconds * 1000ULL) {
                result = 124; reason = "deadline";
            }
            if (now - started >= reported) {
                printf("sample elapsed_ms=%llu rss_kib=%lu available_kib=%lu\n", now-started, rss, available);
                fflush(stdout);
                reported = now - started + 1000;
            }
        }
        if (!result && cubee_interrupted) {
            result = 128 + cubee_interrupted; reason = "interrupted";
        }
        if (result) {
            cubee_stop(child);
        }
        while (nanosleep(&interval, NULL) != 0 && errno == EINTR) { }
    }
    if (!result && (unsigned long)usage.ru_maxrss > rss_limit) {
        result = 125; reason = "post_exit_rss_budget";
    }
    if (!result) {
        result = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    now = cubee_milliseconds();
    printf("result code=%d reason=%s elapsed_ms=%llu sampled_rss_kib=%lu peak_rss_kib=%ld min_available_kib=%lu user_ms=%lld system_ms=%lld child_status=%d\n",
        result, reason, now == ULLONG_MAX ? 0 : now-started, max_sample_rss,
        usage.ru_maxrss, min_available,
        (long long)usage.ru_utime.tv_sec*1000 + usage.ru_utime.tv_usec/1000,
        (long long)usage.ru_stime.tv_sec*1000 + usage.ru_stime.tv_usec/1000, status);
    return result;
}
