#!/bin/bash
# Build the f2fs test disk: a raw GPT image with two Basic Data partitions (Windows only creates
# volumes for that type).
#   p1 "phone": the feature set of the phone's /data (encrypt,extra_attr,project_quota,quota,verity,casefold)
#   p2 "full" : plus inode_checksum,flexible_inline_xattr,inode_crtime,sb_checksum,compression,lost_found
# Both get the same content (populate.sh) and their own manifest-<name>.json.
# Usage: tests/image/mkimage.sh [OUTPUT_DIR]   default build/image; needs sudo (loop mounts).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:-$HERE/../../build/image}"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
IMG="$OUT/f2fs-test.img"
PART_MB=256
BASIC_DATA=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7

declare -A FEATURES=(
    [phone]="encrypt,extra_attr,project_quota,quota,verity,casefold"
    [full]="encrypt,extra_attr,project_quota,quota,verity,casefold,inode_checksum,flexible_inline_xattr,inode_crtime,sb_checksum,compression,lost_found"
)
NAMES=(phone full)

rm -f "$IMG"
truncate -s $(( (PART_MB * ${#NAMES[@]} + 2) * 1024 * 1024 )) "$IMG"
sgdisk -Z "$IMG" >/dev/null
for i in "${!NAMES[@]}"; do
    n=$((i + 1))
    sgdisk -n "$n:0:+${PART_MB}M" -t "$n:$BASIC_DATA" -c "$n:f2fs-${NAMES[$i]}" "$IMG" >/dev/null
done

# executables for exec/ (built before any sudo step)
bash "$HERE/../guest/exec/build.sh" "$OUT/exec"

LOOP=$(sudo losetup -fP --show "$IMG")
MNT=$(mktemp -d)
cleanup() {
    sudo umount "$MNT" 2>/dev/null || true
    sudo losetup -d "$LOOP" 2>/dev/null || true
    rmdir "$MNT" 2>/dev/null || true
}
trap cleanup EXIT

for i in "${!NAMES[@]}"; do
    name=${NAMES[$i]}
    dev="${LOOP}p$((i + 1))"
    sudo mkfs.f2fs -q -f -l "f2fs-$name" -O "${FEATURES[$name]}" -C utf8 "$dev"
    sudo mount -t f2fs "$dev" "$MNT"
    sudo EXEC_DIR="$OUT/exec" bash "$HERE/populate.sh" "$MNT" "$name"
    sync
    sudo python3 "$HERE/manifest.py" "$MNT" > "$OUT/manifest-$name.json"
    sudo umount "$MNT"
    sudo fsck.f2fs -f "$dev" > "$OUT/fsck-$name.log" 2>&1 || { echo "fsck of $name failed, see $OUT/fsck-$name.log" >&2; exit 1; }
done
sudo chown -R "$(id -u):$(id -g)" "$OUT"
echo "image: $IMG"
ls -l "$OUT"
