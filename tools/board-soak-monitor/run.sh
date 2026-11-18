#!/bin/sh
# Read-only BusyBox ash soak monitor. Never stops or restarts the application.
# 只读取指定进程和内存。
# 不停止、重启或重配媒体服务。
set -u
# cubee_read_value 查找 proc 指定键。
# 缺失返回失败，不制造真实采样值。
cubee_read_value() {
    while read -r cubee_key cubee_value cubee_rest; do
        if [ "$cubee_key" = "$2" ]; then
            printf '%s' "$cubee_value"
            return 0
        fi
    done < "$1"
    return 1
}
if [ "$#" -ne 3 ]; then
    echo 'usage: soak-monitor.sh PID_FILE EXPECTED_EXECUTABLE NEW_OUTPUT_DIRECTORY' >&2
    exit 2
fi
# PID 文件与可执行路径都由调用者给定。
cubee_pid_file=$1
cubee_executable=$2
cubee_output=$3
# 输入须为绝对路径，输出为 /run 新目录。
# 采样不写 NAND。
case "$cubee_pid_file:$cubee_executable:$cubee_output" in
    /*:/*:/run/*) ;;
    *) echo 'absolute inputs and a new /run output directory are required' >&2; exit 2 ;;
esac
# PID 来自已有服务，监控不另建主控。
cubee_pid=$(cat "$cubee_pid_file") || exit 1
case "$cubee_pid" in ''|*[!0-9]*) echo 'invalid application PID' >&2; exit 2;; esac
if [ "$cubee_pid" -le 1 ] || [ "$(readlink "/proc/$cubee_pid/exe")" != "$cubee_executable" ]; then
    echo 'application identity does not match; refusing to monitor another process' >&2
    exit 1
fi
# 保存路径与内核启动时刻。
# PID 被复用后不能沿用原监视身份。
cubee_started=$(cut -d ' ' -f22 "/proc/$cubee_pid/stat") || exit 1
# 私有目录须新建，不覆盖原挂测证据。
umask 077
mkdir "$cubee_output" || exit 1
# 列名标明单位，CPU 保留 ticks。
# RSS、Linux 余量与 MMZ 分别记录。
cubee_header='unix_s,uptime_s,pid,rss_kib,hwm_kib,available_kib,mmz_used_kib,cpu_ticks,oom_kill,alive'
printf '%s\n' "$cubee_header" > "$cubee_output/samples.csv" || exit 1
# 每轮只记录一次观测快照。
while :; do
    cubee_now=$(date +%s) || exit 1
    cubee_uptime=$(cut -d. -f1 /proc/uptime) || exit 1
    cubee_available=$(cubee_read_value /proc/meminfo MemAvailable:) || exit 1
    cubee_mmz=$(sed -n 's/.*used=\([0-9]*\)KB.*/\1/p' /proc/umap/media-mem | tail -n 1)
    # OOM 计数取全局内核统计，不推测具体受害者。
    cubee_oom=$(cubee_read_value /proc/vmstat oom_kill) || exit 1
    # 死亡时仍写 alive=0 的最后样本。
    # 可选字段用零占位，结合 alive 解释。
    cubee_rss=0; cubee_hwm=0; cubee_ticks=0; cubee_alive=0
    # 每次重新核对进程身份。
    if [ "$(readlink "/proc/$cubee_pid/exe" 2>/dev/null)" = "$cubee_executable" ] &&
       [ "$(cut -d ' ' -f22 "/proc/$cubee_pid/stat" 2>/dev/null)" = "$cubee_started" ]; then
        cubee_alive=1
        cubee_rss=$(cubee_read_value "/proc/$cubee_pid/status" VmRSS:)
        cubee_hwm=$(cubee_read_value "/proc/$cubee_pid/status" VmHWM:)
        cubee_user=$(cut -d ' ' -f14 "/proc/$cubee_pid/stat") || cubee_user=0
        cubee_system=$(cut -d ' ' -f15 "/proc/$cubee_pid/stat") || cubee_system=0
        # CPU 累计用户与内核 ticks，不伪装成百分比。
        cubee_ticks=$((cubee_user+cubee_system))
    fi
    # 退出竞态使 proc 字段消失时归零，保持列数。
    [ -n "$cubee_rss" ] || cubee_rss=0
    [ -n "$cubee_hwm" ] || cubee_hwm=0
    [ -n "$cubee_mmz" ] || cubee_mmz=0
    [ -n "$cubee_ticks" ] || cubee_ticks=0
    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' "$cubee_now" "$cubee_uptime" "$cubee_pid" "$cubee_rss" "$cubee_hwm" "$cubee_available" "$cubee_mmz" "$cubee_ticks" "$cubee_oom" "$cubee_alive" >> "$cubee_output/samples.csv" || exit 1
    # Keep a bounded 24-hour rolling window, on tmpfs rather than NAND.
    # 保留表头与最近 1440 个样本。
    # 临时文件改名提交约一天滚动窗口。
    printf '%s\n' "$cubee_header" > "$cubee_output/.samples-new" || exit 1
    tail -n 1440 "$cubee_output/samples.csv" | sed '/^unix_s,/d' >> "$cubee_output/.samples-new" || exit 1
    mv "$cubee_output/.samples-new" "$cubee_output/samples.csv" || exit 1
    # 写完最后样本后退出，不执行恢复动作。
    [ "$cubee_alive" -eq 1 ] || exit 0
    # 一分钟采样与 1440 条窗口约对应一天。
    sleep 60
done
