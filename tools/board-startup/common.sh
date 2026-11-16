# Shared BusyBox ash helpers. Configuration is root-owned code; secrets are data.
CUBEE_PREFIX=${CUBEE_PREFIX:-/opt/cubee}
CUBEE_ETC=${CUBEE_ETC:-/etc/cubee}
CUBEE_RUN=${CUBEE_RUN:-/run/cubee}
CUBEE_PROC=${CUBEE_PROC:-/proc}
CUBEE_SYS=${CUBEE_SYS:-/sys}
. "$CUBEE_ETC/runtime.conf" || exit 1
PATH="$CUBEE_PREFIX/bin:${CUBEE_SYSTEM_PATH:-/sbin:/bin:/usr/sbin:/usr/bin}"
export PATH CUBEE_PREFIX CUBEE_ETC CUBEE_RUN CUBEE_PROC CUBEE_SYS
umask 077
cubee_fail() { printf 'Cubee: %s\n' "$*" >&2; return 1; }
cubee_uint() { case "$1" in ''|*[!0-9]*) return 1;; esac; }
cubee_uptime() { cut -d. -f1 "$CUBEE_PROC/uptime"; }
cubee_private() {
    [ -f "$1" ] && [ ! -L "$1" ] && [ "$(stat -c %u "$1")" = 0 ] &&
        [ "$(stat -c %a "$1")" = 600 ]
}
cubee_alive() {
    cubee_uint "$1" && [ "$1" -gt 1 ] && kill -0 "$1" 2>/dev/null
}
cubee_app_running() {
    [ -r "$CUBEE_MAIN_PID" ] || return 1
    cubee_observed_pid=$(cat "$CUBEE_MAIN_PID")
    cubee_alive "$cubee_observed_pid" &&
        [ "$(readlink "$CUBEE_PROC/$cubee_observed_pid/exe")" = "$CUBEE_APP" ]
}
cubee_time_sane() {
    cubee_epoch=$(date -u +%s) || return 1
    cubee_uint "$cubee_epoch" && [ "$cubee_epoch" -ge "$CUBEE_TIME_MIN" ] &&
        "$CUBEE_PREFIX/bin/busybox-net" test "$cubee_epoch" -le 4102444800
}
cubee_ipv4() {
    case "$1" in ''|*[!0-9.]*|.*|*.|*..*) return 1;; esac
    cubee_saved_ifs=$IFS; IFS=.; set -- $1; IFS=$cubee_saved_ifs
    [ "$#" = 4 ] || return 1
    for cubee_octet do
        [ "${#cubee_octet}" -le 3 ] && [ "$cubee_octet" -le 255 ] || return 1
    done
}
cubee_ready_network() {
    [ -f "$CUBEE_RUN/network.ready" ] &&
        [ "$(cat "$CUBEE_SYS/class/net/$CUBEE_IFACE/carrier" 2>/dev/null)" = 1 ]
}
cubee_supervised() {
    [ -r "$CUBEE_RUN/runsvdir.pid" ] && [ -r "$CUBEE_RUN/runsvdir.started" ] || return 1
    cubee_master=$(cat "$CUBEE_RUN/runsvdir.pid")
    cubee_alive "$cubee_master" &&
        [ "$(cut -d ' ' -f22 "$CUBEE_PROC/$cubee_master/stat")" = "$(cat "$CUBEE_RUN/runsvdir.started")" ]
}
cubee_unicast() {
    cubee_ipv4 "$1" || return 1
    cubee_first=${1%%.*}
    [ "$cubee_first" -gt 0 ] && [ "$cubee_first" -lt 224 ] && [ "$cubee_first" -ne 127 ]
}
