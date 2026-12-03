#!/bin/bash
# Host test of boot/bootdisk.c (V1): a dynamic VHDX with data, holes and a never-written tail, stored as a
# plain (unpinned, possibly fragmented) file on a small f2fs image, read back three ways:
#   qemu-img convert -O raw (reference), vdcat (bootdisk_read), vdcat --map (bootdisk_map + pread).
# Needs sudo (loop mount). Usage: tests/boot/test-bootdisk.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
mkdir -p "$ROOT/build/boot"
WORK=$(mktemp -d -p "$ROOT/build/boot")     # /tmp may be a small tmpfs
LOOP=
MNT="$WORK/mnt"
cleanup() {
    sudo umount "$MNT" 2>/dev/null || true
    [[ -n "$LOOP" ]] && sudo losetup -d "$LOOP" 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

bash "$ROOT/build.sh" host >/dev/null
mkdir "$MNT"
# 256 MiB virtual disk: random data, a zeroed gap (left unallocated by qemu), random data, untouched tail
truncate -s 256M "$WORK/disk.raw"
dd if=/dev/urandom of="$WORK/disk.raw" bs=1M count=40 conv=notrunc status=none
dd if=/dev/urandom of="$WORK/disk.raw" bs=1M seek=100 count=60 conv=notrunc status=none
dd if=/dev/urandom of="$WORK/disk.raw" bs=4K seek=$(( (170 << 20) / 4096 + 3 )) count=5 conv=notrunc status=none
qemu-img convert -O vhdx -o subformat=dynamic,block_size=1M "$WORK/disk.raw" "$WORK/disk.vhdx"

truncate -s 512M "$WORK/f2fs.img"
mkfs.f2fs -q -f -O extra_attr,casefold -C utf8 "$WORK/f2fs.img"
LOOP=$(sudo losetup -f --show "$WORK/f2fs.img")
sudo mount -t f2fs "$LOOP" "$MNT"
sudo mkdir "$MNT/vhd"
# interleave with another file so the VHDX is not one extent
chunks=$(( ($(stat -c %s "$WORK/disk.vhdx") + (8 << 20) - 1) / (8 << 20) ))
for i in $(seq 0 $((chunks - 1))); do
    sudo dd if="$WORK/disk.vhdx" of="$MNT/vhd/t.vhdx" bs=8M skip=$i seek=$i count=1 conv=notrunc,fsync status=none
    sudo dd if=/dev/urandom of="$MNT/vhd/filler" bs=1M count=1 oflag=append conv=notrunc,fsync status=none
done
sudo umount "$MNT"
sudo losetup -d "$LOOP"
LOOP=

"$ROOT/build/host/vdcat" "$WORK/f2fs.img" /vhd/t.vhdx "$WORK/read.raw"
"$ROOT/build/host/vdcat" "$WORK/f2fs.img" /vhd/t.vhdx "$WORK/map.raw" --map 2>/dev/null || true
want=$(sha256sum < "$WORK/disk.raw" | cut -d' ' -f1)
status=0
for f in read map; do
    got=$(sha256sum < "$WORK/$f.raw" | cut -d' ' -f1)
    if [[ "$got" == "$want" ]]; then echo "OK   $f"; else echo "FAIL $f"; status=1; fi
done
exit $status
