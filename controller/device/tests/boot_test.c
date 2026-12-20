// 测试仅创建临时普通文件，不打开真实 watchdog。
#define _POSIX_C_SOURCE 200809L
#include "cubee_boot.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// cubee_write_test 只写本次创建的隔离目录内的证据。
// 每次模拟内核节点都关闭文件，确保下一次检查读到完整内容。
static void cubee_write_test(const char *path, const char *value)
{
    FILE *f = fopen(path, "w");
    assert(f && fputs(value, f) >= 0 && !fclose(f));
}

// main 分别验证身份校验、复位证据缺失和 32 位边界。
// 只有身份非法才让启动诊断本身失败。
int main(void)
{
    char tmp[] = "/tmp/cubee-boot-XXXXXX";
    // 切换工作目录只影响测试进程。
    // 相对路径不会指向真实设备。
    assert(mkdtemp(tmp) && !chdir(tmp));
    struct cubee_boot boot;
    // 内核 UUID 不存在时，不能生成替代值。
    assert(cubee_boot_read("id", "wd", &boot) == -ENOENT);
    // 全零身份与缺失文件必须返回不同的错误。
    cubee_write_test("id", "00000000-0000-0000-0000-000000000000\n");
    assert(cubee_boot_read("id", "wd", &boot) == -EPROTO);
    // 合法身份允许状态目录缺失，不能凭此判断为上电启动。
    cubee_write_test("id", "12345678-abcd-4321-8000-abcd12345678\n");
    assert(!cubee_boot_read("id", "wd", &boot) && !strcmp(boot.reason, "UNKNOWN"));
    // 两级目录对应类目录和实例目录，测试读取实际的 bootstatus 文件。
    assert(!mkdir("wd", 0700) && !mkdir("wd/watchdog0", 0700));
    const char *path = "wd/watchdog0/bootstatus";
    // 位 0x20 可以与其他标志同时存在。
    cubee_write_test(path, "33\n");
    assert(!cubee_boot_read("id", "wd", &boot) && !strcmp(boot.reason, "WATCHDOG_RESET"));
    // 全一值与超出 uint32 的数都不能成为有效证据。
    // 全一值包含复位标志，但不能作为有效的硬件记录。
    cubee_write_test(path, "4294967295");
    assert(!cubee_boot_read("id", "wd", &boot) && !strcmp(boot.reason, "UNKNOWN"));
    // 超限值的低位也包含该标志。
    // 若先截断再判断会错误报告复位。
    cubee_write_test(path, "4294967328");
    assert(!cubee_boot_read("id", "wd", &boot) && !strcmp(boot.reason, "UNKNOWN"));
    // 仅清理本次测试拥有的路径。
    assert(!unlink(path) && !rmdir("wd/watchdog0") && !rmdir("wd"));
    // 退出临时目录后再删除空目录。
    // 避免遗留测试资源。
    assert(!unlink("id") && !chdir("/") && !rmdir(tmp));
    return 0;
}
