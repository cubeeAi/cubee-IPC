// 移植设备启动诊断。整机诊断读取 boot_id，应用实例在启动时读取一次 uuid。
// 无法区分上电、软件重启等原因时，平台只接收 UNKNOWN。
#define _POSIX_C_SOURCE 200809L
#include "cubee_boot.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// cubee_evidence 读取 procfs/sysfs 中的短文本，目录 fd 由调用者持有。
// 文件大小不能反映虚拟文件的实际内容，因此额外读取一个字节识别超限。
// 任何内部 NUL 都会影响字符串解析，必须在 trim 之前拒绝。
static int cubee_evidence(int dir, const char *path, char *text, size_t limit)
{
    // 相对名称只在已验证的目录内解析。
    // 不创建缺失的内核节点。
    int fd = openat(dir, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    size_t n = 0;
    int rc = 0;
    // 调用者预留 limit+1 字节。
    // 恰好达到上限时仍检查下一字节。
    while (n <= limit) {
        ssize_t got = read(fd, text + n, limit + 1 - n);
        // 信号打断不消耗长度预算。
        // 保留之前已读取的前缀。
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) rc = -errno;
        if (got <= 0) break;
        n += (size_t)got;
    }
    // 读和关闭都可能失败，优先保留前者。
    if (close(fd) && !rc) rc = -errno;
    if (rc) return rc;
    // 先检查长度再写字符串结束符，防止越界。
    if (n > limit || memchr(text, 0, n)) return -EPROTO;
    // 内核节点通常以换行结束。只移除两端空白，不压缩内部字符。
    while (n && isspace((unsigned char)text[n-1])) --n;
    text[n] = 0;
    // 空白与正文可能重叠。
    // 移动时一并保留结尾 NUL。
    size_t first = 0;
    while (first < n && isspace((unsigned char)text[first])) ++first;
    if (first) memmove(text, text + first, n - first + 1);
    return 0;
}

// cubee_reset_status 只接受 watchdog 后跟一至四个数字的实例。
// 通过目录 fd 定位状态文件，禁止根据未检查的目录项拼接任意路径。
// 全一值常见于无效硬件读数，即使 CARDRESET 位存在也不采用。
static bool cubee_reset_status(int root, const char *name)
{
    if (strncmp(name, "watchdog", 8)) return false;
    // 只允许一到四位编号。
    // 排除空编号和路径分隔符。
    size_t n = strlen(name + 8);
    if (!n || n > 4 || strspn(name + 8, "0123456789") != n) return false;
    // sysfs 的实例通常为符号链接。
    // 打开其目标目录后再寻找状态节点。
    int dir = openat(root, name, O_RDONLY | O_CLOEXEC | O_DIRECTORY);
    if (dir < 0) return false;
    // 状态值的缓冲区和启动 UUID 分开设置上限。
    char raw[33];
    int rc = cubee_evidence(dir, "bootstatus", raw, 32);
    // 拒绝符号、进制前缀及内部空格。
    // 避免数值库接受协议之外的文本。
    if (close(dir) || rc || !*raw || raw[strspn(raw, "0123456789")]) return false;
    // ARM 的 unsigned long 宽度与主机可能不同，显式限制为无符号 32 位。
    errno = 0;
    // 转换前清零 errno，排除目录操作遗留的错误。
    unsigned long value = strtoul(raw, NULL, 10);
    return !errno && value < UINT32_MAX && (value & 0x20u);
}

// cubee_boot_read 先确认启动身份，再查询可选的复位证据。
// 任何实例的明确复位记录都有效，但异常庞大的目录不能提供可靠结论。
int cubee_boot_read(const char *uuid_path, const char *watchdogs, struct cubee_boot *out)
{
    // 设备入口只传入内核标准路径。
    // 替换路径仅供隔离证据测试。
    if (!uuid_path || !watchdogs || !out) return -EINVAL;
    char id[65];
    int rc = cubee_evidence(AT_FDCWD, uuid_path, id, 64);
    if (rc) return rc;
    // 全零 ID 虽然格式合法，却不能区分两次启动。
    if (strlen(id) != 36 || !strcmp(id, "00000000-0000-0000-0000-000000000000"))
        return -EPROTO;
    // 严格核对四处连字符。拒绝大写、自由格式及应用自行填充的身份。
    for (unsigned i = 0; i < 36; ++i) {
        bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? id[i] != '-' : !strchr("0123456789abcdef", id[i])) return -EPROTO;
    }
    // 完整校验后才对调用者公开 ID。
    memcpy(out->id, id, sizeof(out->id));
    out->reason = "UNKNOWN";
    // 缺失目录时保留未知分类。
    // 不要从缺失证据推断上电启动。
    DIR *dir = opendir(watchdogs);
    if (!dir) return 0;
    unsigned count = 0;
    bool reset = false;
    // 最多检查十六个目录项。读到第十七项即丢弃先前原因，保留启动 ID。
    for (;;) {
        // 上一轮打开实例的错误可能影响 errno，必须逐次清零。
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            // 目录读取不完整时撤销已经识别的复位原因。
            if (errno) reset = false;
            break;
        }
        // 自身与父目录不属于实例，不占用十六项预算。
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (++count > 16) {
            reset = false;
            break;
        }
        // 找到有效状态后只需要继续核对项数。
        // 避免重复访问其他硬件实例。
        if (!reset) reset = cubee_reset_status(dirfd(dir), entry->d_name);
    }
    // 缺失或读取异常的复位证据不影响真实 boot_id。
    if (!closedir(dir) && reset) out->reason = "WATCHDOG_RESET";
    return 0;
}
