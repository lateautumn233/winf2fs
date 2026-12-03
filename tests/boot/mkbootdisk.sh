#!/bin/bash
# Build the VHDX boot test disk (docs/vhdx-boot-plan.md): a raw GPT image with
#   p1 "EFI"       FAT32 ESP; \EFI\BOOT\BOOTAA64.EFI = build/boot/f2fsboot.efi when it exists
#   p2 "f2fs-boot" f2fs with the phone's /data feature set, holding
#        /vhd/pe.vhdx   fixed VHDX, pinned, every block written (in-place writes only), empty virtual disk
#        /iso/pe.iso    the WinPE ISO, for installing PE into the VHDX from the Windows VM (V0)
# Usage: tests/boot/mkbootdisk.sh [ISO] [VHDX_GIB]    default ~/BYDJ-PE-v4.0.3-VI.iso, 6; needs sudo.
# Output: build/boot/bootdisk.img
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
ISO="${1:-$HOME/BYDJ-PE-v4.0.3-VI.iso}"
VHDX_GIB="${2:-6}"
OUT="$ROOT/build/boot"
IMG="$OUT/bootdisk.img"
ESP_MB=64
F2FS_MB=$(( VHDX_GIB * 1024 + $(stat -c %s "$ISO") / 1048576 + 1024 ))     # VHDX + ISO + f2fs overhead
ESP_TYPE=C12A7328-F81F-11D2-BA4B-00A0C93EC93B
BASIC_DATA=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7
FEATURES="encrypt,extra_attr,project_quota,quota,verity,casefold"

mkdir -p "$OUT"
rm -f "$IMG"
truncate -s $(( (ESP_MB + F2FS_MB + 2) * 1024 * 1024 )) "$IMG"
sgdisk -Z "$IMG" >/dev/null
sgdisk -n "1:0:+${ESP_MB}M" -t "1:$ESP_TYPE" -c 1:EFI "$IMG" >/dev/null
sgdisk -n "2:0:+${F2FS_MB}M" -t "2:$BASIC_DATA" -c 2:f2fs-boot "$IMG" >/dev/null

# the VHDX, trimmed to where its last structure ends: qemu leaves unused space at the end and vhdmp
# would shrink the file on attach, which in-place writes cannot do
VHDX="$OUT/pe.vhdx.tmp"
qemu-img create -q -f vhdx -o subformat=fixed "$VHDX" "${VHDX_GIB}G"
size=$(python3 - "$VHDX" <<'EOF'
# qemu's "fixed" VHDX only preallocates the file: its BAT says ZERO for every block. vhdmp lays the
# payload blocks out right after the regions when it first writes them, and wants the file to end there.
import struct, sys
f = open(sys.argv[1], 'rb')
def at(off, n):
    f.seek(off)
    return f.read(n)
rt = at(192 * 1024, 64 * 1024)
end, md = 0, None
for i in range(struct.unpack_from('<I', rt, 8)[0]):
    e = rt[16 + 32 * i:48 + 32 * i]
    off, length = struct.unpack_from('<QI', e, 16)
    end = max(end, off + length)
    if e[:16] == bytes.fromhex('06a27c8b90479a4bb8fe575f050f886e'):
        md = at(off, length)
items = {}
for i in range(struct.unpack_from('<H', md, 10)[0]):
    e = md[32 + 32 * i:64 + 32 * i]
    off, length = struct.unpack_from('<II', e, 16)
    items[e[:16].hex()] = md[off:off + length]
block = struct.unpack_from('<I', items['3767a1ca36fa434db3b633f0aa44e76b'])[0]
disk = struct.unpack_from('<Q', items['2442a52f1bcd7648b2115dbed83bf4b8'])[0]
print(end + (disk + block - 1) // block * block)
EOF
)
truncate -s "$size" "$VHDX"

LOOP=$(sudo losetup -fP --show "$IMG")
MNT=$(mktemp -d)
cleanup() {
    sudo umount "$MNT" 2>/dev/null || true
    sudo losetup -d "$LOOP" 2>/dev/null || true
    rmdir "$MNT" 2>/dev/null || true
    rm -f "$VHDX"
}
trap cleanup EXIT

sudo mkfs.vfat -F 32 -n EFI "${LOOP}p1" >/dev/null
if [[ -f "$OUT/f2fsboot.efi" ]]; then
    sudo mount "${LOOP}p1" "$MNT"
    sudo mkdir -p "$MNT/EFI/BOOT"
    sudo cp "$OUT/f2fsboot.efi" "$MNT/EFI/BOOT/BOOTAA64.EFI"
    sudo umount "$MNT"
fi

sudo mkfs.f2fs -q -f -l f2fs-boot -O "$FEATURES" -C utf8 "${LOOP}p2"
sudo mount -t f2fs "${LOOP}p2" "$MNT"
sudo mkdir "$MNT/vhd" "$MNT/iso"
sudo touch "$MNT/vhd/pe.vhdx"
sudo f2fs_io pinfile set "$MNT/vhd/pe.vhdx" >/dev/null
sudo fallocate -l "$size" "$MNT/vhd/pe.vhdx"
sudo dd if="$VHDX" of="$MNT/vhd/pe.vhdx" bs=4M conv=notrunc,fsync status=none
sudo cp "$ISO" "$MNT/iso/pe.iso"
sync
sudo umount "$MNT"
sudo fsck.f2fs -f "${LOOP}p2" > "$OUT/fsck.log" 2>&1 || { echo "fsck failed, see $OUT/fsck.log" >&2; exit 1; }
sudo chown "$(id -u):$(id -g)" "$IMG"
echo "image: $IMG ($(( $(stat -c %s "$IMG") >> 20 )) MiB), VHDX $size bytes"
