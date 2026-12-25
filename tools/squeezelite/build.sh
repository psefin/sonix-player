#!/usr/bin/env bash
# Build a private PCM/FLAC Squeezelite. Stock stdout is incompatible.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
rev=b02a9ac77794c9914fa2b70caa98010e9f23cc2d
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
src=${SQ_SOURCE:-$work/repo}
if [[ ! -d "$src" ]]; then
    git init -q "$src"
    git -C "$src" fetch --depth 1 https://github.com/ralph-irving/squeezelite.git "$rev"
fi
git -C "$src" archive "$rev" | tar -x -C "$work"
cd "$work"
git apply "$root/tools/squeezelite/sonix.patch"
cp "$root/sonix-player/src/system/remote/sq_protocol.h" .
case ${1:-target} in
    host) cc=gcc; flags=(); flac=-lFLAC; dest="$root/sonix-player/sonix-squeezelite" ;;
    target) cc="$root/sonix-player/rockbox-toolchain/bin/mipsel-rockbox-linux-gnu-gcc"
        lib="$root/sonix-player/build_target/flac"
        flac="$lib/libFLAC.a"
        if [[ ! -s "$flac" || "$root/tools/squeezelite/flac.sh" -nt "$flac" ]]; then
            "$root/tools/squeezelite/flac.sh"
        fi
        flags=(-march=mips32r2 -mno-madd4 -mplt -I"$lib" -Wl,--gc-sections)
        dest="$root/sonix-player/build_target/sonix-squeezelite" ;;
    *) exit 2 ;;
esac
"$cc" "${flags[@]}" -O2 -std=gnu99 -fcommon -DNO_MAD -DNO_MPG123 -DNO_FAAD -DLINKALL \
    main.c slimproto.c buffer.c stream.c utils.c output.c output_alsa.c output_stdout.c \
    output_pack.c decode.c pcm.c flac.c "$flac" -lpthread -lm -lrt -ldl -lasound -s -o sonix-squeezelite
install -D -m755 sonix-squeezelite "$dest"
