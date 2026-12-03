#!/bin/bash
# In-place write test (P4), end to end:
#   tests/guest/write.sh [IMAGE_DIR]      default build/image (from tests/image/mkimage.sh)
#  1. the guest takes the test disk offline, the fresh image is written in place, the disk comes back;
#  2. InPlaceWrite=1: writetest.exe ... pinned on both volumes, then the pinned VHDX on each volume is
#     attached, initialized (GPT + NTFS), written and detached;
#  3. InPlaceWrite=2: writetest.exe ... any (holes and unwritten blocks are refused);
#  4. InPlaceWrite=0, volumes dismounted (flush), disk offline, image pulled back, disk online;
#  5. tests/host/check_write.py compares the pulled image with the original (needs sudo).
# The driver must be loaded (tools/deploy.sh).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
IMAGE_DIR="${1:-$ROOT/build/image}"
OUT="$ROOT/build/write"
GUEST="${GUEST:-USER@192.168.1.121}"
PASS="${GUEST_PASS:-DroidVM}"
LLVM_MINGW="${LLVM_MINGW:-/opt/llvm-mingw/bin}"
SSH=(sshpass -p "$PASS" ssh -o StrictHostKeyChecking=no -o ConnectTimeout=10 "$GUEST")
KEY='HKLM:\SYSTEM\CurrentControlSet\Services\f2fs'
DISK_NUMBER="${DISK_NUMBER:-1}"       # the test disk in the guest (Get-Disk)

guest() { "${SSH[@]}" "$@" | tr -d '\r'; }
policy() { guest "Set-ItemProperty $KEY -Name InPlaceWrite -Value $1 -Type DWord"; }
# dismount both volumes (flushes) and touch them so they mount again with the current policy
remount() {
    guest "foreach (\$n in 'phone','full') { \$d = (Get-Volume -FileSystemLabel f2fs-\$n).DriveLetter;
           fsutil volume dismount \${d}: | Out-Null; \$null = Get-ChildItem \${d}:\\ }"
}
drive() { guest "(Get-Volume -FileSystemLabel f2fs-$1).DriveLetter" | tr -d ' \n'; }

mkdir -p "$OUT"
"$LLVM_MINGW/aarch64-w64-mingw32-clang" -O2 -Wall -o "$OUT/writetest.exe" "$ROOT/tests/guest/writetest.c"
guest "New-Item -ItemType Directory -Force C:\\winf2fs\\test | Out-Null"
sshpass -p "$PASS" scp -q -o StrictHostKeyChecking=no "$OUT/writetest.exe" "$GUEST:/C:/winf2fs/test/"

echo "== fresh image"
guest "Set-Disk -Number $DISK_NUMBER -IsOffline \$true"
python3 "$ROOT/tools/vmdisk.py" push --live "$IMAGE_DIR/f2fs-test.img" >/dev/null
guest "Set-Disk -Number $DISK_NUMBER -IsOffline \$false; Start-Sleep 2"

status=0
echo "== InPlaceWrite=1 (pinned files)"
policy 1
remount
: > "$OUT/vhd-hashes.txt"
for name in phone full; do
    d=$(drive $name)
    guest "C:\\winf2fs\\test\\writetest.exe ${d}: pinned" || status=1
    hash=$(guest "\$ErrorActionPreference = 'Stop'
        \$img = '${d}:\\vhd\\disk.vhdx'
        \$disk = Mount-DiskImage -ImagePath \$img -PassThru | Get-Disk
        Initialize-Disk -Number \$disk.Number -PartitionStyle GPT
        \$p = New-Partition -DiskNumber \$disk.Number -UseMaximumSize -AssignDriveLetter
        Format-Volume -Partition \$p -FileSystem NTFS -NewFileSystemLabel vhd-$name -Confirm:\$false | Out-Null
        \$l = (Get-Partition -DiskNumber \$disk.Number -PartitionNumber \$p.PartitionNumber).DriveLetter
        Set-Content \"\${l}:\\hello-from-windows.txt\" 'written by Windows into a VHDX on f2fs'
        \$b = New-Object byte[] (4MB); (New-Object Random 11).NextBytes(\$b)
        [IO.File]::WriteAllBytes(\"\${l}:\\random-4m.bin\", \$b)
        (Get-FileHash \"\${l}:\\random-4m.bin\").Hash
        Dismount-DiskImage -ImagePath \$img | Out-Null" | tail -1)
    if [[ ${#hash} -eq 64 ]]; then
        echo "vhdx ${d}: attached, NTFS formatted, written, detached"
        echo "$name $hash" >> "$OUT/vhd-hashes.txt"
    else
        echo "FAIL vhdx ${d}: $hash"
        status=1
    fi
done

echo "== InPlaceWrite=2 (any plain file)"
policy 2
remount
for name in phone full; do
    guest "C:\\winf2fs\\test\\writetest.exe $(drive $name): any" || status=1
done

echo "== back to read-only, pull the disk"
policy 0
remount
guest "Set-Disk -Number $DISK_NUMBER -IsOffline \$true"
python3 "$ROOT/tools/vmdisk.py" pull "$OUT/pulled.img"
guest "Set-Disk -Number $DISK_NUMBER -IsOffline \$false"

echo "== host check"
python3 "$ROOT/tests/host/check_write.py" "$IMAGE_DIR/f2fs-test.img" "$OUT/pulled.img" "$OUT/vhd-hashes.txt" || status=1
exit $status
