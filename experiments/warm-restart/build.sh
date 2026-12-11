#!/usr/bin/env bash
# Build from loi-workspace. Keep this experiment separate from Android.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$PWD/out/d221
dest=$PWD/out/warm-d221
boot=$dest/out/d221/boot
tools=${1:?pass the Orchard published tools directory}
mkdir -p "$boot"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for bin in busybox orchard-warm-restart; do
    file "$tools/$bin" | grep -q 'ARM aarch64.*statically linked'
done
for feature in KEXEC_FILE USB_G_SERIAL U_SERIAL_CONSOLE RD_GZIP DEVTMPFS; do
    grep -qx "CONFIG_$feature=y" out/kernel/artifacts/config
done
grep -qx CONFIG_NVME_APPLE=m out/kernel/artifacts/config
fdtget "$src/boot/t8015-d221.dtb" / compatible |grep -q '^apple,d221 '
mkdir -p "$tmp"/{bin,proc,sys,dev}
install -m755 "$tools/busybox" "$tmp/bin/"
install -m755 "$here/init" "$tmp/init"
pack() {
    (cd "$tmp"; find . -print0 | sort -z | cpio --null -o -H newc --owner=0:0 --quiet) | gzip -1n > "$1"
}
touch "$tmp/second-stage"
pack "$boot/second.gz"
rm "$tmp/second-stage"
mkdir "$tmp/next"
mv "$boot/second.gz" "$tmp/next/initrd"
gzip -dc "$src/boot/linux" > "$tmp/next/Image"
install -m755 "$tools/orchard-warm-restart" "$here/ram-hop" "$tmp/bin/"
echo 'nr_cpus=1 rdinit=/init module_blacklist=nvme,nvme_apple panic=0 g_serial.enable=1 g_serial.idVendor=0x05ac g_serial.idProduct=0x4144 console=ttyGS0,115200 loglevel=7' > "$tmp/next/cmdline"
(cd "$tmp/next"; sha256sum Image initrd cmdline >checksums)
pack "$boot/initrd"
cp "$src/boot/"{linux,t8015-d221.dtb} "$boot/"
cp loi-workspace.toml "$dest/"
ln -sfn "$PWD/orchard" "$dest/orchard"
ln -sfn "$PWD/out/m1n1" "$dest/out/m1n1"
python3 - "$src" "$dest" "$tmp" <<'PY'
import json,sys
from pathlib import Path
src,dest,tmp=map(Path,sys.argv[1:])
record=json.loads((src/'install-record.json').read_text())
args=(tmp/'next/cmdline').read_text().split()
record['entry']['cmdline']=[a for a in args if not a.startswith(('g_serial.', 'console='))]
(dest/'out/d221/install-record.json').write_text(json.dumps(record))
PY
