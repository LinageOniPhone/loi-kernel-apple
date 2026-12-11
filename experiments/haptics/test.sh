#!/bin/sh
# Host-only tests for the d221 Taptic path. Touches no device.
#
#   sh loi-kernel-apple/experiments/haptics/test.sh [PATCHED_LINUX_TREE] [OUT_DIR]
#
# Defaults (from loi-workspace): out/linux, out/audio-haptics-work/taptic-test.
#  1. taptic-diag unit tests (bounds, waveform, parsing, uapi layout)
#  2. taptic-diag's hardcoded uapi sizes/ioctl numbers vs <sound/asound.h>
#  3. static aarch64-musl build of taptic-diag (rustc's lld, no C cross toolchain)
#  4. the d221 audio DTB built from t8015-x-audio.dtsi, and a model of the
#     kernel's slot handling + the codec/amp routing read from the tree
set -eu

here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
linux=$(realpath "${1:-out/linux}")
out=$(realpath -m "${2:-out/audio-haptics-work/taptic-test}")
mkdir -p "$out"
export CARGO_TARGET_DIR="$out/target"

echo "== 1. unit tests"
(cd "$here/taptic-diag" && cargo test --release --quiet)

echo "== 2. uapi ABI vs host headers"
cc -O0 -o "$out/abi-probe" "$here/taptic-diag/tests/abi-probe.c"
"$out/abi-probe" > "$out/abi.c.txt"
(cd "$here/taptic-diag" && cargo run --release --quiet -- abi) > "$out/abi.rs.txt"
diff -u "$out/abi.c.txt" "$out/abi.rs.txt"
echo "ABI: $(wc -l < "$out/abi.c.txt") values match"

echo "== 3. aarch64 static build"
(cd "$here/taptic-diag" && CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER=rust-lld \
    cargo build --release --quiet --target aarch64-unknown-linux-musl)
bin="$out/target/aarch64-unknown-linux-musl/release/taptic-diag"
file "$bin" | tee "$out/file.txt"
grep -q 'ARM aarch64' "$out/file.txt"
grep -q 'statically linked' "$out/file.txt"
cp "$bin" "$out/taptic-diag"
sha256sum "$out/taptic-diag"
(cd "$here/taptic-diag" && cargo run --release --quiet -- wav "$out/pulse-default.wav")

echo "== 4. DTB + routing model"
sh "$here/../audio/build-dtb.sh" d221 "$linux" "$out" >/dev/null
python3 -I "$here/routing-check.py" "$out/t8015-d221-audio.dtb" "$linux"
echo "ALL PASS"
