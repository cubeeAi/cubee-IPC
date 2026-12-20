#!/usr/bin/env bash
# Development host only. Source this file from Bash; do not install on the board.
# 本脚本必须 source，使 PATH 与交叉编译前缀作用于当前 Bash。
# 直接执行只影响子 shell，容易让后续构建误用系统工具链。
if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    printf 'Use: source scripts/dev-env.sh\n' >&2
    exit 2
fi

# 依据脚本自身位置定位仓库，避免依赖调用者工作目录。
# 交叉工具链固定在忽略目录，不使用来历不明的系统版本。
cubee_project_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)" || return 1
cubee_toolchain_bin="$cubee_project_root/third_party/toolchains/gcc-20250305-arm-v01c02-linux-musleabi/arm-v01c02-linux-musleabi-gcc/bin"
# 固定工具链缺失时停止，并移除中间变量。
# 这里不自动下载或接受厂商工具链许可。
if [[ ! -x "$cubee_toolchain_bin/arm-v01c02-linux-musleabi-gcc" ]]; then
    printf 'Development tools missing; run scripts/setup-dev-env.py first.\n' >&2
    unset cubee_project_root cubee_toolchain_bin
    return 1
fi

# 仅在显式 source 后选择本仓库工具链。
export PATH="$cubee_toolchain_bin:$PATH"
export CROSS_COMPILE="$cubee_toolchain_bin/arm-v01c02-linux-musleabi-"
# 清除辅助变量，保留有意导出的构建环境。
unset cubee_project_root cubee_toolchain_bin
