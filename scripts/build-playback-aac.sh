#!/usr/bin/env bash
# 开发机编译独立的 AAC 定点解码器，只安装到当前仓库的构建目录。
# 用法：source scripts/dev-env.sh，然后 bash scripts/build-playback-aac.sh armv7 [本地源码包]。
set -eu
case "${1:-}" in
    armv7|host) target=$1 ;;
    *) echo 'expected armv7 or host' >&2; exit 2 ;;
esac
root=$(cd "$(dirname "$0")/.." && pwd)
work="$root/build/playback-aac/$target"
archive=${2:-"$root/downloads/ffmpeg-6.1.2.tar.xz"}
mkdir -p "$work/src" "$work/objects"
# 包可由开发机离线提供，所有输入都用同一固定 SHA-256 核对。
if [[ ! -f "$archive" ]]; then
    mkdir -p "$(dirname "$archive")"
    curl --fail --location --proto '=https' https://ffmpeg.org/releases/ffmpeg-6.1.2.tar.xz -o "$archive"
fi
echo "3b624649725ecdc565c903ca6643d41f33bd49239922e45c9b1442c63dca4e38  $archive" | sha256sum -c -
tar -xJf "$archive" -C "$work/src"
cd "$work/objects"
flags=(--disable-x86asm)
if [[ "$target" == armv7 ]]; then
    # 使用单板匹配的 softfp 工具链，编解码不依赖 SDK 私有设备节点。
    flags=(--enable-cross-compile --cross-prefix="${CROSS_COMPILE:?source scripts/dev-env.sh}" --arch=arm --cpu=cortex-a7 --target-os=linux)
fi
# 只链接 AAC-LC 定点解码及必要工具函数。无格式探测、文件协议、网络或外部编解码器。
"$work/src/ffmpeg-6.1.2/configure" --prefix="$work/install" --disable-autodetect --disable-everything \
    --disable-programs --disable-doc --disable-debug --disable-network --disable-avformat --disable-avfilter \
    --disable-avdevice --disable-swscale --disable-swresample --enable-small --enable-decoder=aac_fixed "${flags[@]}"
make -j4
make install
