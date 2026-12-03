#!/bin/bash
# Fill a mounted f2fs volume with test content. Each item notes the code path it exercises.
# Usage (root): populate.sh MOUNTPOINT NAME(phone|full)
set -euo pipefail
M="$1"
NAME="$2"
cd "$M"

rnd() { head -c "$2" /dev/urandom > "$1"; }

mkdir -p files dirs links special

# --- file data paths ---
: > files/empty.bin                                  # i_size = 0
printf 'hello f2fs\n' > files/hello.txt              # inline data
rnd files/inline-max.bin 3000                        # inline data near its limit
rnd files/just-over-inline.bin 3600                  # past the inline limit -> regular blocks
rnd files/one-block.bin 4096
rnd files/unaligned.bin 12345                        # partial last block
rnd files/direct-1m.bin $((1024 * 1024))             # inode i_addr only
rnd files/indirect-8m.bin $((8 * 1024 * 1024))       # direct nodes (> 923 blocks)
rnd files/indirect-40m.bin $((40 * 1024 * 1024))     # indirect nodes (> 923 + 2*1018 blocks)
# sparse files: holes read as zeros; data at 6 GiB needs the double-indirect node
truncate -s 100M files/sparse-100m.bin
printf 'middle' | dd of=files/sparse-100m.bin bs=1 seek=$((50 * 1024 * 1024)) conv=notrunc status=none
truncate -s $((6 * 1024 * 1024 * 1024 + 4096)) files/sparse-6g.bin
printf 'tail-after-6g' | dd of=files/sparse-6g.bin bs=1 seek=$((6 * 1024 * 1024 * 1024)) conv=notrunc status=none
# pinned + fallocate: the VHDX case (preallocated blocks that GC does not move)
: > files/pinned.bin
f2fs_io pinfile set files/pinned.bin >/dev/null
fallocate -l $((16 * 1024 * 1024)) files/pinned.bin
dd if=/dev/urandom of=files/pinned.bin bs=1M count=4 seek=2 conv=notrunc status=none
# fallocated but never written: reads as zeros (NEW_ADDR, or allocated but unwritten)
fallocate -l $((2 * 1024 * 1024)) files/fallocated-zero.bin

# --- directory paths ---
mkdir -p dirs/inline-small                           # inline dentries
for i in $(seq 1 5); do echo "$i" > "dirs/inline-small/f$i"; done
mkdir -p dirs/many                                   # multi-block, multi-level hashed directory
for i in $(seq 1 3000); do : > "dirs/many/entry-$(printf %05d "$i")"; done
mkdir -p dirs/deep/a/b/c/d/e/f/g/h/i/j
echo deep > dirs/deep/a/b/c/d/e/f/g/h/i/j/leaf.txt
mkdir -p dirs/unicode
echo zh > "dirs/unicode/中文文件名.txt"
echo emoji > "dirs/unicode/emoji-😀.txt"
echo accent > "dirs/unicode/café.txt"
LONG=$(printf 'n%.0s' $(seq 1 250))
echo long > "dirs/unicode/$LONG.txt"                 # 254-byte name (limit 255)
mkdir -p dirs/winbad                                 # names with characters Windows rejects
echo colon > 'dirs/winbad/a:b.txt'
echo star > 'dirs/winbad/star*.txt'
echo back > 'dirs/winbad/back\slash.txt'
echo trail > 'dirs/winbad/trailing-dot.'
mkdir -p dirs/case
echo lower > dirs/case/readme.txt
echo upper > dirs/case/README.TXT                    # two names differing only in case (not casefolded)
mkdir -p dirs/casefold
chattr +F dirs/casefold                              # casefolded directory (different name hash)
echo cf > dirs/casefold/MixedCase.txt
for i in $(seq 1 300); do : > "dirs/casefold/CF-$i"; done

# --- links and special files ---
ln -s ../files/hello.txt links/rel-symlink
ln -s /no/such/target links/dangling-symlink
LONGT=$(printf 'x%.0s' $(seq 1 3000))
ln -s "$LONGT" links/long-symlink                    # target not inline
ln files/hello.txt links/hardlink-hello.txt
mkfifo special/fifo
mknod special/chardev c 1 3

# --- executables: run hello.exe from the volume; it imports helper.dll (image sections, loader) ---
if [[ -n "${EXEC_DIR:-}" ]]; then
    mkdir -p exec
    cp "$EXEC_DIR"/hello.exe "$EXEC_DIR"/helper.dll exec/
fi

# --- in-place write target: a fixed VHDX, pinned, every block written (no NEW_ADDR left) ---
mkdir -p vhd
qemu-img create -q -f vhdx -o subformat=fixed /tmp/winf2fs-disk.vhdx 32M
# qemu leaves 4 MiB of unused zeros at the end; vhdmp trims a VHDX to its last region on attach, and the
# driver never changes a file size, so store it at the size Windows expects (qemu-img check stays clean)
truncate -s 36M /tmp/winf2fs-disk.vhdx
: > vhd/disk.vhdx
f2fs_io pinfile set vhd/disk.vhdx >/dev/null
fallocate -l "$(stat -c %s /tmp/winf2fs-disk.vhdx)" vhd/disk.vhdx   # pinned files only take in-place writes
dd if=/tmp/winf2fs-disk.vhdx of=vhd/disk.vhdx bs=1M conv=notrunc status=none
rm -f /tmp/winf2fs-disk.vhdx

# --- full partition only: a compressed file (the first driver version must refuse it) ---
if [[ "$NAME" == full ]]; then
    mkdir -p compressed
    chattr +c compressed
    python3 -c "import sys; sys.stdout.write(('compressible line of text\\n' * 50000)[:1048576])" > compressed/text-1m.txt
    sync
fi
