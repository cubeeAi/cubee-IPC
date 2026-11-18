#!/bin/sh
# BusyBox ash. This whole-board policy test requires explicit user authorization.
# No boot configuration, RTC, Linux/MMZ boundaries, or persistent sysctl is changed.
set -u
# 会临时改变全板 overcommit 策略。
# 只有显式授权标记才能执行。
# 本次注释任务只验证语法，不运行此测试。
if [ "$#" -lt 8 ] || [ "$2" != '--authorized-test' ]; then
    echo 'usage: run-with-temporary-overcommit.sh GUARD --authorized-test SECONDS RSS_KIB RESERVE_KIB CHILD_LOG -- PROGRAM [ARGS]' >&2
    exit 2
fi
# 守护器路径由调用者明确指定。
cubee_guard=$1
# 授权标记在传递诊断参数前移除。
shift 2
case "$1" in ''|*[!0-9]*) echo 'invalid test duration' >&2; exit 2;; esac
if [ "$1" -lt 1 ] || [ "$1" -gt 3600 ] || [ ! -x "$cubee_guard" ]; then
    echo 'invalid guard or duration' >&2
    exit 2
fi
# 目录锁确保同一时刻只有一位恢复责任人。
# owned 与 changed 分别跟踪锁和策略。
cubee_lock=/run/cubee-memory-test.lock
cubee_owned=0
cubee_changed=0
# 空值表示当前未持有待清理子进程。
cubee_child=
# cubee_cleanup 先停止子进程再恢复策略。
# 读回确认后才释放锁。
# 失败不能报告恢复成功。
cubee_cleanup() {
    if [ -n "$cubee_child" ]; then
        # 只终止本轮记录的诊断守护器。
        kill -TERM "$cubee_child" 2>/dev/null || :
        # 先等待子任务结束，再恢复全板策略。
        wait "$cubee_child" 2>/dev/null || :
        cubee_child=
    fi
    # 仅本轮进入修改阶段时才负责恢复。
    # 原策略预先要求为零。
    if [ "$cubee_changed" -eq 1 ]; then
        if ! printf '0\n' > /proc/sys/vm/overcommit_memory; then
            echo 'ERROR: restoring vm.overcommit_memory failed' >&2
            return 1
        fi
        # 写入成功还需读回核对。
        cubee_after=$(cat /proc/sys/vm/overcommit_memory) || return 1
        if [ "$cubee_after" != 0 ]; then
            echo 'ERROR: vm.overcommit_memory restore did not read back as 0' >&2
            return 1
        fi
        cubee_changed=0
        echo 'policy restored=0'
    fi
    # 只释放本轮拥有的锁。
    if [ "$cubee_owned" -eq 1 ]; then
        rmdir "$cubee_lock" || return 1
        cubee_owned=0
    fi
}
# cubee_exit_cleanup 先解除 trap，避免递归。
# 恢复失败使用退出码 126。
cubee_exit_cleanup() {
    trap - EXIT HUP INT TERM
    if ! cubee_cleanup; then
        exit 126
    fi
}
# 先装恢复钩子，再取锁并写策略。
# 信号转为明确退出码。
trap 'cubee_exit_cleanup' EXIT
trap 'exit 130' INT
trap 'exit 143' HUP TERM
if ! mkdir "$cubee_lock"; then
    echo 'another policy test owns the lock; refusing' >&2
    exit 126
fi
# 成功建目录后才取得锁所有权。
cubee_owned=1
# 未知原策略不得自动覆盖。
cubee_before=$(cat /proc/sys/vm/overcommit_memory) || exit 126
if [ "$cubee_before" != 0 ]; then
    echo 'expected unchanged original policy 0; refusing' >&2
    exit 126
fi
# Mark ownership before writing so cleanup also covers interruption at this point.
# 先标记责任再写，覆盖中途信号窗口。
cubee_changed=1
if ! printf '1\n' > /proc/sys/vm/overcommit_memory; then
    exit 126
fi
# 启用后也须读回，失败进入恢复。
cubee_active=$(cat /proc/sys/vm/overcommit_memory) || exit 126
if [ "$cubee_active" != 1 ]; then
    exit 126
fi
# 日志只描述读回确认过的临时状态。
echo 'policy original=0 active=1 authorized_test_only=1'
# 守护器仍限制时长、RSS 和余量。
# 允许 overcommit 不会增加物理内存。
"$cubee_guard" "$@" &
cubee_child=$!
wait "$cubee_child"
# 保留实际诊断结果，恢复错误优先报告。
cubee_result=$?
cubee_child=
if ! cubee_cleanup; then
    exit 126
fi
# 正常清理完成才解除恢复钩子。
trap - EXIT HUP INT TERM
# 清理成功后返回原诊断退出码。
exit "$cubee_result"
