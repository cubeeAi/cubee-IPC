#!/bin/sh
# Read-only BusyBox ash soak monitor. Never stops or restarts the application.
set -u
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
cubee_pid_file=$1
cubee_executable=$2
cubee_output=$3
case "$cubee_pid_file:$cubee_executable:$cubee_output" in
    /*:/*:/run/*) ;;
    *) echo 'absolute inputs and a new /run output directory are required' >&2; exit 2 ;;
esac
cubee_pid=$(cat "$cubee_pid_file") || exit 1
case "$cubee_pid" in ''|*[!0-9]*) echo 'invalid application PID' >&2; exit 2;; esac
if [ "$cubee_pid" -le 1 ] || [ "$(readlink "/proc/$cubee_pid/exe")" != "$cubee_executable" ]; then
    echo 'application identity does not match; refusing to monitor another process' >&2
    exit 1
fi
cubee_started=$(cut -d ' ' -f22 "/proc/$cubee_pid/stat") || exit 1
umask 077
mkdir "$cubee_output" || exit 1
cubee_header='unix_s,uptime_s,pid,rss_kib,hwm_kib,available_kib,mmz_used_kib,cpu_ticks,oom_kill,alive'
printf '%s\n' "$cubee_header" > "$cubee_output/samples.csv" || exit 1
while :; do
    cubee_now=$(date +%s) || exit 1
    cubee_uptime=$(cut -d. -f1 /proc/uptime) || exit 1
    cubee_available=$(cubee_read_value /proc/meminfo MemAvailable:) || exit 1
    cubee_mmz=$(sed -n 's/.*used=\([0-9]*\)KB.*/\1/p' /proc/umap/media-mem | tail -n 1)
    cubee_oom=$(cubee_read_value /proc/vmstat oom_kill) || exit 1
    cubee_rss=0; cubee_hwm=0; cubee_ticks=0; cubee_alive=0
    if [ "$(readlink "/proc/$cubee_pid/exe" 2>/dev/null)" = "$cubee_executable" ] &&
       [ "$(cut -d ' ' -f22 "/proc/$cubee_pid/stat" 2>/dev/null)" = "$cubee_started" ]; then
        cubee_alive=1
        cubee_rss=$(cubee_read_value "/proc/$cubee_pid/status" VmRSS:)
        cubee_hwm=$(cubee_read_value "/proc/$cubee_pid/status" VmHWM:)
        cubee_user=$(cut -d ' ' -f14 "/proc/$cubee_pid/stat") || cubee_user=0
        cubee_system=$(cut -d ' ' -f15 "/proc/$cubee_pid/stat") || cubee_system=0
        cubee_ticks=$((cubee_user+cubee_system))
    fi
    [ -n "$cubee_rss" ] || cubee_rss=0
    [ -n "$cubee_hwm" ] || cubee_hwm=0
    [ -n "$cubee_mmz" ] || cubee_mmz=0
    [ -n "$cubee_ticks" ] || cubee_ticks=0
    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' "$cubee_now" "$cubee_uptime" "$cubee_pid" "$cubee_rss" "$cubee_hwm" "$cubee_available" "$cubee_mmz" "$cubee_ticks" "$cubee_oom" "$cubee_alive" >> "$cubee_output/samples.csv" || exit 1
    # Keep a bounded 24-hour rolling window, on tmpfs rather than NAND.
    printf '%s\n' "$cubee_header" > "$cubee_output/.samples-new" || exit 1
    tail -n 1440 "$cubee_output/samples.csv" | sed '/^unix_s,/d' >> "$cubee_output/.samples-new" || exit 1
    mv "$cubee_output/.samples-new" "$cubee_output/samples.csv" || exit 1
    [ "$cubee_alive" -eq 1 ] || exit 0
    sleep 60
done
