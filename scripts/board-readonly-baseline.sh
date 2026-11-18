#!/bin/sh
# BusyBox ash-compatible. Read-only board inventory; no service or hardware writes.
# cubee_show_file 只输出存在且可读的证据文件。
# 缺少节点表示本板没有该证据，不生成默认硬件数值。
cubee_show_file()
{
    if [ -r "$1" ]; then
        printf '\nFILE %s\n' "$1"
        cat "$1"
    fi
}

# cat 是实际读取基线必需的命令，缺失时明确失败。
# 其余工具按存在性选择，适配精简的 BusyBox 镜像。
if ! command -v cat >/dev/null 2>&1; then
    printf 'Required command missing: cat\n' >&2
    exit 1
fi

# 起止标记便于保存完整的只读基线。
# 内核版本、启动参数、分区、Linux/MMZ 内存和 boot_id 分别记录。
printf 'CUBEE_BOARD_BASELINE_BEGIN\n'
# 系统版本来自实际内核。
if command -v uname >/dev/null 2>&1; then
    uname -a
fi
if command -v date >/dev/null 2>&1; then
    date -u
    # 文本日期与 Unix 秒同时记录便于核对。
    date +%s
fi
# proc 中的真实信息用于后续核对 SDK 与内存布局。
# 本脚本不写入 sysctl，不加载驱动，也不改变采集所有权。
for cubee_path in /proc/version /proc/cmdline /proc/mtd /proc/meminfo \
    /proc/umap/media-mem /proc/sys/kernel/random/boot_id; do
    cubee_show_file "$cubee_path"
done
# 网络工具只查询地址，不配置接口、路由或服务。
if command -v ifconfig >/dev/null 2>&1; then
    ifconfig
# 精简镜像可以使用另一查询入口。
elif command -v ip >/dev/null 2>&1; then
    ip address show
fi
# 仅报告证书库文件是否存在，不输出凭据内容。
# 文件存在不等同于目标服务的 TLS 链已验证。
for cubee_ca in /etc/ssl/certs/ca-certificates.crt /etc/ssl/cert.pem; do
    if [ -r "$cubee_ca" ]; then
        printf 'CA_FILE_PRESENT %s\n' "$cubee_ca"
    fi
done
# 记录后续可能使用的传输和校验工具是否实际包含在镜像中。
# 不因开发机有这些命令就假定板端可用。
for cubee_tool in sha256sum openssl curl wget scp sftp; do
    if command -v "$cubee_tool" >/dev/null 2>&1; then
        printf 'COMMAND_PRESENT %s\n' "$cubee_tool"
    fi
done
# 结束标记表示只读采集流程已经走完。
printf 'CUBEE_BOARD_BASELINE_END\n'
