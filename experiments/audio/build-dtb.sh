#!/bin/sh
set -eu

if [ "$#" -ne 3 ]; then
    echo "usage: $0 {d22|d221} PATCHED_LINUX_TREE OUTPUT_DIR" >&2
    exit 2
fi
board=$1
case "$board" in
    d22|d221) ;;
    *) echo "expected d22 or d221" >&2; exit 2 ;;
esac

here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
source=$(realpath "$2")
out=$3
apple="$source/arch/arm64/boot/dts/apple"
if [ ! -f "$apple/t8015-$board.dts" ]; then
    echo "missing kernel source: $apple/t8015-$board.dts" >&2
    exit 2
fi

mkdir -p -- "$out"
tmp=$(mktemp -d "$out/.audio-dtb.XXXXXX")
trap 'rm -f -- "$tmp/test.dts" "$tmp/test.pre.dts" "$tmp/test.dtb"; rmdir -- "$tmp"' EXIT
printf '#include "t8015-%s.dts"\n#include "t8015-x-audio.dtsi"\n' "$board" > "$tmp/test.dts"
clang -E -x assembler-with-cpp -nostdinc -undef -D__DTS__ \
    -I "$apple" -I "$source/scripts/dtc/include-prefixes" -I "$here" \
    "$tmp/test.dts" -o "$tmp/test.pre.dts"
dtc -I dts -O dtb -i "$apple" -o "$tmp/test.dtb" "$tmp/test.pre.dts"
mv -- "$tmp/test.dtb" "$out/t8015-$board-audio.dtb"
printf '%s\n' "$out/t8015-$board-audio.dtb"
