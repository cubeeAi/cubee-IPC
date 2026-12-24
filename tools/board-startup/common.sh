# Shared BusyBox ash helpers. Configuration is root-owned code; secrets are data.
# 公共辅助函数面向 BusyBox ash。
# runtime.conf 是 root 管理的代码配置。
# 凭据文件按数据读取，不通过 source 执行。
CUBEE_PREFIX=${CUBEE_PREFIX:-/opt/cubee}
CUBEE_ETC=${CUBEE_ETC:-/etc/cubee}
CUBEE_RUN=${CUBEE_RUN:-/run/cubee}
CUBEE_PROC=${CUBEE_PROC:-/proc}
CUBEE_SYS=${CUBEE_SYS:-/sys}
. "$CUBEE_ETC/runtime.conf" || exit 1
PATH="$CUBEE_PREFIX/bin:${CUBEE_SYSTEM_PATH:-/sbin:/bin:/usr/sbin:/usr/bin}"
export PATH CUBEE_PREFIX CUBEE_ETC CUBEE_RUN CUBEE_PROC CUBEE_SYS
# 新建状态和临时文件默认只允许所有者访问。
umask 077

# 旧系统从私有配置目录读取凭据。新镜像显式指定只读出厂卷，
# 缺卷或身份无效时拒绝启动，不能回退到根文件系统中的其他身份。
CUBEE_IDENTITY=${CUBEE_FACTORY_DIR:-$CUBEE_ETC}
# cubee_factory_id 只接受适合作为 JSON 字符串字面量的单行编号。
# 卷根和文件的所有权由制包工具固定，编号和密钥均不得作为脚本执行。
cubee_factory_id() {
    [ "$(stat -c %u:%a "$CUBEE_IDENTITY")" = 0:700 ] || return 1
    cubee_private "$CUBEE_IDENTITY/device-id" || return 1
    [ "$(wc -c < "$CUBEE_IDENTITY/device-id")" -le 129 ] || return 1
    IFS= read -r cubee_sn < "$CUBEE_IDENTITY/device-id" || return 1
    case "$cubee_sn" in ''|*[!A-Za-z0-9_-]*) return 1;; esac
    [ "$(wc -c < "$CUBEE_IDENTITY/device-id")" -eq "$((${#cubee_sn} + 1))" ]
}

# cubee_main_config 在私有运行目录派生本次配置，保留受安装清单保护的公共模板。
# 这里只替换经过字符白名单检查的编号，密钥仍单独读取，不写入 JSON。
cubee_main_config() {
    [ -n "${CUBEE_FACTORY_DIR:-}" ] || return 0
    cubee_factory_id || return 1
    grep -q '"device_id": "@CUBEE_DEVICE_ID@"' "$CUBEE_APP_CONFIG" || return 1
    sed "s/@CUBEE_DEVICE_ID@/$cubee_sn/" "$CUBEE_APP_CONFIG" > "$CUBEE_RUN/device.json.tmp" || return 1
    mv "$CUBEE_RUN/device.json.tmp" "$CUBEE_RUN/device.json" || return 1
    CUBEE_APP_CONFIG=$CUBEE_RUN/device.json
}
# cubee_fail 输出上下文并返回失败。
# 调用方决定是否终止当前服务。
cubee_fail() { printf 'Cubee: %s\n' "$*" >&2; return 1; }
# cubee_uint 只接受非空 ASCII 数字。
# 具体范围在调用点检查。
cubee_uint() { case "$1" in ''|*[!0-9]*) return 1;; esac; }
# cubee_uptime 读取系统运行整秒。
# 不受 NTP 调整墙上时间影响。
cubee_uptime() { cut -d. -f1 "$CUBEE_PROC/uptime"; }
# cubee_private 核对普通文件、无符号链接、root 所有及权限 0600。
# 配置与密钥共用这项前置检查。
cubee_private() {
    [ -f "$1" ] && [ ! -L "$1" ] && [ "$(stat -c %u "$1")" = 0 ] &&
        [ "$(stat -c %a "$1")" = 600 ]
}
# cubee_alive 检查大于 1 的存活 PID。
# kill -0 不发送终止信号。
cubee_alive() {
    cubee_uint "$1" && [ "$1" -gt 1 ] && kill -0 "$1" 2>/dev/null
}
# cubee_app_running 同时核对 PID 与实际可执行路径。
# 避免认领旧 PID 指向的不相关进程。
cubee_app_running() {
    [ -r "$CUBEE_MAIN_PID" ] || return 1
    cubee_observed_pid=$(cat "$CUBEE_MAIN_PID")
    cubee_alive "$cubee_observed_pid" &&
        [ "$(readlink "$CUBEE_PROC/$cubee_observed_pid/exe")" = "$CUBEE_APP" ]
}
# cubee_time_sane 检查配置下限到 2100 年之间的 UTC 秒。
# 大整数比较交由固定 BusyBox 的 test。
cubee_time_sane() {
    cubee_epoch=$(date -u +%s) || return 1
    cubee_uint "$cubee_epoch" && [ "$cubee_epoch" -ge "$CUBEE_TIME_MIN" ] &&
        "$CUBEE_PREFIX/bin/busybox-net" test "$cubee_epoch" -le 4102444800
}
# cubee_ipv4 检查四段十进制 IPv4 文本。
# 先限制字符，再逐段检查长度与范围。
cubee_ipv4() {
    case "$1" in ''|*[!0-9.]*|.*|*.|*..*) return 1;; esac
    cubee_saved_ifs=$IFS; IFS=.; set -- $1; IFS=$cubee_saved_ifs
    [ "$#" = 4 ] || return 1
    for cubee_octet do
        [ "${#cubee_octet}" -le 3 ] && [ "$cubee_octet" -le 255 ] || return 1
    done
}
# cubee_ready_network 要求租约标记与物理载波同时存在。
# 旧标记不能掩盖当前断线。
cubee_ready_network() {
    [ -f "$CUBEE_RUN/network.ready" ] &&
        [ "$(cat "$CUBEE_SYS/class/net/$CUBEE_IFACE/carrier" 2>/dev/null)" = 1 ]
}
# cubee_supervised 同时核对监督器 PID 和内核启动时刻。
# 防止 PID 复用造成误判。
cubee_supervised() {
    [ -r "$CUBEE_RUN/runsvdir.pid" ] && [ -r "$CUBEE_RUN/runsvdir.started" ] || return 1
    cubee_master=$(cat "$CUBEE_RUN/runsvdir.pid")
    cubee_alive "$cubee_master" &&
        [ "$(cut -d ' ' -f22 "$CUBEE_PROC/$cubee_master/stat")" = "$(cat "$CUBEE_RUN/runsvdir.started")" ]
}
# cubee_unicast 排除零网段、环回与组播。
# 用于校验租约地址、网关和 DNS。
cubee_unicast() {
    cubee_ipv4 "$1" || return 1
    cubee_first=${1%%.*}
    [ "$cubee_first" -gt 0 ] && [ "$cubee_first" -lt 224 ] && [ "$cubee_first" -ne 127 ]
}
