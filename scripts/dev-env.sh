#!/usr/bin/env bash
# Development host only. Source this file from Bash; do not install on the board.
# 本脚本必须 source，使 PATH 与缓存变量作用于当前 Bash。
# 直接执行只影响子 shell，容易让后续构建误用系统工具链。
if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    printf 'Use: source scripts/dev-env.sh\n' >&2
    exit 2
fi

# 依据脚本自身位置定位仓库，避免依赖调用者工作目录。
# Go 与交叉工具链都固定在忽略目录，不使用来历不明的系统版本。
cubee_project_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)" || return 1
cubee_go_bin="$cubee_project_root/third_party/_go/go1.27.4/go/bin"
cubee_toolchain_bin="$cubee_project_root/third_party/toolchains/gcc-20250305-arm-v01c02-linux-musleabi/arm-v01c02-linux-musleabi-gcc/bin"
# 任一固定工具缺失时停止，并移除中间变量。
# 这里不自动下载或接受厂商工具链许可。
if [[ ! -x "$cubee_go_bin/go" || ! -x "$cubee_toolchain_bin/arm-v01c02-linux-musleabi-gcc" ]]; then
    printf 'Development tools missing; run scripts/setup-dev-env.py first.\n' >&2
    unset cubee_project_root cubee_go_bin cubee_toolchain_bin
    return 1
fi

# 仅在显式 source 后选择本仓库工具链。
# 禁用 Go 自动切换工具链，确保验证使用固定版本。
# 所有构建缓存与临时文件放入 build，避免混入源码交付。
export PATH="$cubee_go_bin:$cubee_toolchain_bin:$PATH"
export CROSS_COMPILE="$cubee_toolchain_bin/arm-v01c02-linux-musleabi-"
export GOTOOLCHAIN=local
export GOENV=off
export GOPATH="$cubee_project_root/build/_cache/go"
export GOCACHE="$cubee_project_root/build/_cache/go-build"
export GOMODCACHE="$cubee_project_root/build/_cache/go-mod"
export GOTMPDIR="$cubee_project_root/build/_cache/go-tmp"
mkdir -p -- "$GOPATH" "$GOCACHE" "$GOMODCACHE" "$GOTMPDIR" || return 1
# 清除辅助变量，保留有意导出的构建环境。
unset cubee_project_root cubee_go_bin cubee_toolchain_bin
