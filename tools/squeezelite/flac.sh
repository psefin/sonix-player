#!/usr/bin/env bash
# A static decoder so that the card build works with the stock root filesystem.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
out="$root/sonix-player/build_target"
mkdir -p "$out"
archive="$out/flac-1.5.0.tar.xz"
if [[ ! -s "$archive" ]]; then
    curl -fsSL https://downloads.xiph.org/releases/flac/flac-1.5.0.tar.xz -o "$archive.part"
    mv "$archive.part" "$archive"
fi
echo "f2c1c76592a82ffff8413ba3c4a1299b6c7ab06c734dee03fd88630485c2b920  $archive" | sha256sum -c -
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
tar -xf "$archive" -C "$work"
cd "$work/flac-1.5.0"
export PATH="$root/sonix-player/rockbox-toolchain/bin:$PATH"
CFLAGS="-O2 -march=mips32r2 -mno-madd4 -mplt -ffunction-sections -fdata-sections" \
    ./configure --host=mipsel-rockbox-linux-gnu --disable-shared --enable-static \
    --disable-programs --disable-ogg --disable-examples --disable-cpplibs --disable-doxygen-docs
make -C src/libFLAC -j4 libFLAC.la
mkdir -p "$out/flac"
cp -r include/FLAC "$out/flac/"
cp COPYING.Xiph "$out/flac/"
cp src/libFLAC/.libs/libFLAC.a "$out/flac/"
