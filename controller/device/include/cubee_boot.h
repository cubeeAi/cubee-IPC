// 启动证据仅从 Linux 的只读节点获取，不接触 watchdog 字符设备。
#ifndef CUBEE_BOOT_H
#define CUBEE_BOOT_H

// id 必须是本次系统启动的非零小写 UUID。
// reason 借用静态字符串，不由调用方释放。
struct cubee_boot {
    char id[37];
    const char *reason;
};

// cubee_boot_read 允许测试传入隔离的证据目录。
// 缺失 bootstatus 保留 UNKNOWN，boot_id 无效时返回负 errno。
int cubee_boot_read(const char *uuid_path, const char *watchdogs, struct cubee_boot *out);

#endif
