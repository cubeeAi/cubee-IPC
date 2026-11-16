#!/usr/bin/env bash
# Development host only. Source this file from Bash; do not install on the board.
if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    printf 'Use: source scripts/dev-env.sh\n' >&2
    exit 2
fi

cubee_project_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)" || return 1
cubee_go_bin="$cubee_project_root/third_party/_go/go1.27.4/go/bin"
cubee_toolchain_bin="$cubee_project_root/third_party/toolchains/gcc-20250305-arm-v01c02-linux-musleabi/arm-v01c02-linux-musleabi-gcc/bin"
if [[ ! -x "$cubee_go_bin/go" || ! -x "$cubee_toolchain_bin/arm-v01c02-linux-musleabi-gcc" ]]; then
    printf 'Development tools missing; run scripts/setup-dev-env.py first.\n' >&2
    unset cubee_project_root cubee_go_bin cubee_toolchain_bin
    return 1
fi

export PATH="$cubee_go_bin:$cubee_toolchain_bin:$PATH"
export CROSS_COMPILE="$cubee_toolchain_bin/arm-v01c02-linux-musleabi-"
export GOTOOLCHAIN=local
export GOENV=off
export GOPATH="$cubee_project_root/build/_cache/go"
export GOCACHE="$cubee_project_root/build/_cache/go-build"
export GOMODCACHE="$cubee_project_root/build/_cache/go-mod"
export GOTMPDIR="$cubee_project_root/build/_cache/go-tmp"
mkdir -p -- "$GOPATH" "$GOCACHE" "$GOMODCACHE" "$GOTMPDIR" || return 1
unset cubee_project_root cubee_go_bin cubee_toolchain_bin
