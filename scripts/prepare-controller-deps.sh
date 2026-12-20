#!/usr/bin/env bash
# 仅用于开发机。第三方源码集中在忽略目录，构建和补丁在 build 内执行。
# 目录已有其他版本或本地改动时直接报告，不切分支或覆盖用户内容。
# 依赖下载的任何一个步骤失败都不发布目标目录。
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
mkdir -p third_party

# cubee_verify 校验固定提交，并防止混入本地修改过的头文件、源文件。
# 必须验证仓库根，避免子目录缺失 .git 时误查外层 IPC 仓库。
cubee_verify() {
    local dir=$1 revision=$2
    # 只接受已登记的完整提交。
    # 即使上游默认分支发生变化也不能自动切换。
    if [[ ! -e "$dir/.git" || "$(git -C "$dir" rev-parse HEAD)" != "$revision" ||
          -n "$(git -C "$dir" status --porcelain --untracked-files=normal)" ]]; then
        printf 'Expected clean %s at %s\n' "$dir" "$revision" >&2
        return 1
    fi
}

# cubee_fetch 仅在首次准备时访问上游，后续构建可离线完成。
# 传输失败保留独立暂存目录供排查，未验证的内容不会成为构建输入。
cubee_fetch() {
    local dir=third_party/$1 repo=$2 revision=$3 stage
    if [[ ! -e "$dir" ]]; then
        # 暂存目录和最终路径在同一文件系统。
        # 未完成的拉取不会被后续离线构建误用。
        stage=$(mktemp -d "third_party/.$1.XXXXXXXX")
        git init -q "$stage"
        git -C "$stage" remote add origin "https://github.com/$repo.git"
        # 只需要指定提交的工作树，不下载上游完整历史。
        git -C "$stage" fetch -q --depth 1 origin "$revision"
        git -C "$stage" checkout -q --detach "$revision"
        # mbedTLS 的 CMake 配置依赖上游固定的 framework 子模块。
        if [[ "$1" == mbedtls-3.6.6 ]]; then
            git -C "$stage" submodule update --init --depth 1 framework
        fi
        cubee_verify "$stage" "$revision"
        # 使用不覆盖的目录移动，避免并发准备破坏已存在的源码。
        mv -Tn -- "$stage" "$dir"
    fi
    # 即使其他进程抢先放入目标，也要核对版本和工作区。
    cubee_verify "$dir" "$revision"
}

# 协议和 nanopb 同源，避免使用与生成描述表不匹配的运行库。
cubee_fetch livekit-esp32-0.3.13 livekit/client-sdk-esp32 dcb6a57bf37f115f1f1a3082981aedc51cc350c5
# WebRTC 仅取媒体传输及其 PIC 工具和公共头，不引入厂商信令客户端。
cubee_fetch webrtc-c-1.20.2 awslabs/amazon-kinesis-video-streams-webrtc-sdk-c daa6be1ead78ab511218a772af4a4a2baa9e945c
cubee_fetch kvs-producer-1.6.4 awslabs/amazon-kinesis-video-streams-producer-c c7546829290ccd2fd8c4b7329c58ff3493180b63
cubee_fetch kvs-pic-1.3.2 awslabs/amazon-kinesis-video-streams-pic 4fd552530474531fc4543b303a694f53a42fc583
# DTLS、SRTP 和数据通道分别由以下库提供。
cubee_fetch mbedtls-3.6.6 Mbed-TLS/mbedtls 0bebf8b8c7f07abe3571ded48a11aa907a1ffb20
# 子模块有独立工作区，必须另外核实实际检出提交。
cubee_verify third_party/mbedtls-3.6.6/framework dff9da04438d712f7647fd995bc90fadd0c0e2ce
cubee_fetch libsrtp-2 cisco/libsrtp bd0f27ec0e299ad101a396dde3f7c90d48efc8fc
cubee_fetch usrsctp sctplab/usrsctp 1ade45cbadfd19298d2c47dc538962d4425ad2dd
# 只启用 HTTP/WebSocket 与 TLS，信令与 WebRTC 共用 mbedTLS。
cubee_fetch curl-8.24.0 curl/curl e84766b621302deca6061aa5687a24e73bfaabbe
# 配置和平台信封共用严格 JSON 解析，禁止非标准扩展。
cubee_fetch yyjson-0.12.0 ibireme/yyjson 8b4a38dc994a110abaec8a400615567bd996105f
