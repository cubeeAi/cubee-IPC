#!/bin/sh
# BusyBox ash. This whole-board policy test requires explicit user authorization.
# No boot configuration, RTC, Linux/MMZ boundaries, or persistent sysctl is changed.
set -u
if [ "$#" -lt 8 ] || [ "$2" != '--authorized-test' ]; then
    echo 'usage: run-with-temporary-overcommit.sh GUARD --authorized-test SECONDS RSS_KIB RESERVE_KIB CHILD_LOG -- PROGRAM [ARGS]' >&2
    exit 2
fi
cubee_guard=$1
shift 2
case "$1" in ''|*[!0-9]*) echo 'invalid test duration' >&2; exit 2;; esac
if [ "$1" -lt 1 ] || [ "$1" -gt 3600 ] || [ ! -x "$cubee_guard" ]; then
    echo 'invalid guard or duration' >&2
    exit 2
fi
cubee_lock=/run/cubee-memory-test.lock
cubee_owned=0
cubee_changed=0
cubee_child=
cubee_cleanup() {
    if [ -n "$cubee_child" ]; then
        kill -TERM "$cubee_child" 2>/dev/null || :
        wait "$cubee_child" 2>/dev/null || :
        cubee_child=
    fi
    if [ "$cubee_changed" -eq 1 ]; then
        if ! printf '0\n' > /proc/sys/vm/overcommit_memory; then
            echo 'ERROR: restoring vm.overcommit_memory failed' >&2
            return 1
        fi
        cubee_after=$(cat /proc/sys/vm/overcommit_memory) || return 1
        if [ "$cubee_after" != 0 ]; then
            echo 'ERROR: vm.overcommit_memory restore did not read back as 0' >&2
            return 1
        fi
        cubee_changed=0
        echo 'policy restored=0'
    fi
    if [ "$cubee_owned" -eq 1 ]; then
        rmdir "$cubee_lock" || return 1
        cubee_owned=0
    fi
}
cubee_exit_cleanup() {
    trap - EXIT HUP INT TERM
    if ! cubee_cleanup; then
        exit 126
    fi
}
trap 'cubee_exit_cleanup' EXIT
trap 'exit 130' INT
trap 'exit 143' HUP TERM
if ! mkdir "$cubee_lock"; then
    echo 'another policy test owns the lock; refusing' >&2
    exit 126
fi
cubee_owned=1
cubee_before=$(cat /proc/sys/vm/overcommit_memory) || exit 126
if [ "$cubee_before" != 0 ]; then
    echo 'expected unchanged original policy 0; refusing' >&2
    exit 126
fi
# Mark ownership before writing so cleanup also covers interruption at this point.
cubee_changed=1
if ! printf '1\n' > /proc/sys/vm/overcommit_memory; then
    exit 126
fi
cubee_active=$(cat /proc/sys/vm/overcommit_memory) || exit 126
if [ "$cubee_active" != 1 ]; then
    exit 126
fi
echo 'policy original=0 active=1 authorized_test_only=1'
"$cubee_guard" "$@" &
cubee_child=$!
wait "$cubee_child"
cubee_result=$?
cubee_child=
if ! cubee_cleanup; then
    exit 126
fi
trap - EXIT HUP INT TERM
exit "$cubee_result"
