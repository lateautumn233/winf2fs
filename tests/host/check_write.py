#!/usr/bin/env python3
"""Check a test disk pulled back after tests/guest/write.sh against the image it started from.

  tests/host/check_write.py ORIG.img PULLED.img [VHD_HASHES]      (needs sudo for loop mounts)

Per f2fs partition:
  - fsck.f2fs of the pulled partition is clean;
  - every entry other than the write targets is unchanged (type, size, mode, link target, content);
  - files/pinned.bin is the original with exactly the patterns writetest.c wrote;
  - vhd/disk.vhdx passes qemu-img check, and the NTFS volume Windows created in it holds
    hello-from-windows.txt and random-4m.bin with the SHA-256 the guest reported (VHD_HASHES: lines
    "<partition> <sha256>").
"""
import hashlib
import os
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

MIB = 1 << 20
WRITE_TARGETS = {'files/pinned.bin', 'vhd/disk.vhdx'}
NAMES = ['phone', 'full']


def pattern(which, n):
    mul, add = {'A': (7, 1), 'B': (13, 5), 'C': (3, 11)}[which]      # writetest.c pattern()
    return bytes((i * mul + add) & 0xFF for i in range(n))


def expected_pinned(orig):
    data = bytearray(orig)
    for off, which, n in ((2 * MIB, 'A', MIB), (3 * MIB + 4196, 'B', 65536), (4 * MIB, 'C', 65536)):
        data[off:off + n] = pattern(which, n)
    return bytes(data)


def run(*cmd, check=True, **kw):
    return subprocess.run(cmd, check=check, capture_output=True, text=True, **kw)


def sudo_read(path):
    return subprocess.run(['sudo', 'cat', path], check=True, capture_output=True).stdout


def sudo_sha256(path):
    return run('sudo', 'sha256sum', path).stdout.split()[0]


def walk(root):
    """{relative path: (kind, size, mode, target)} via sudo find (the mounts are root-only)"""
    out = run('sudo', 'find', root, '-mindepth', '1', '-printf', r'%P\0%y\0%s\0%m\0%l\0').stdout.split('\0')
    entries = {}
    for i in range(0, len(out) - 4, 5):
        rel, kind, size, mode, target = out[i:i + 5]
        entries[rel] = (kind, int(size) if kind == 'f' else 0, mode, target)
    return entries


class Mounted:
    """loop-mount an image read-only with its partitions"""

    def __init__(self, image):
        self.image = image

    def __enter__(self):
        self.loop = run('sudo', 'losetup', '-fP', '--show', '-r', self.image).stdout.strip()
        return self.loop

    def __exit__(self, *exc):
        run('sudo', 'losetup', '-d', self.loop, check=False)


def mount(dev, fstype=None):
    mnt = tempfile.mkdtemp(prefix='winf2fs-')
    opts = ['-o', 'ro'] + (['-t', fstype] if fstype else [])
    run('sudo', 'mount', *opts, dev, mnt)
    return mnt


def umount(mnt):
    run('sudo', 'umount', mnt, check=False)
    os.rmdir(mnt)


def check_vhdx(path, want_hashes, failures, label):
    work = Path(tempfile.mkdtemp(prefix='winf2fs-vhd-'))
    try:
        vhdx, raw = work / 'disk.vhdx', work / 'disk.raw'
        vhdx.write_bytes(sudo_read(path))
        r = run('qemu-img', 'check', str(vhdx), check=False)
        if r.returncode:
            failures.append(f'{label}: qemu-img check: {r.stdout.strip()} {r.stderr.strip()}')
            return
        run('qemu-img', 'convert', '-O', 'raw', str(vhdx), str(raw))
        with Mounted(str(raw)) as loop:
            # blkid probes directly (lsblk depends on udev having seen the new loop partitions)
            parts = sorted(str(p) for p in Path('/dev').glob(Path(loop).name + 'p*'))
            ntfs = [p for p in parts
                    if run('sudo', 'blkid', '-o', 'value', '-s', 'TYPE', p, check=False).stdout.strip() == 'ntfs']
            if not ntfs:
                failures.append(f'{label}: no NTFS partition in the VHDX ({parts})')
                return
            mnt = mount(ntfs[0], 'ntfs3' if Path('/sys/module/ntfs3').exists() else 'ntfs-3g')
            try:
                hello = sudo_read(f'{mnt}/hello-from-windows.txt').decode('utf-8', 'replace').strip()
                if hello != 'written by Windows into a VHDX on f2fs':
                    failures.append(f'{label}: hello-from-windows.txt = {hello!r}')
                got = sudo_sha256(f'{mnt}/random-4m.bin').upper()
                if want_hashes is not None and got != want_hashes:
                    failures.append(f'{label}: random-4m.bin {got} != guest {want_hashes}')
            finally:
                umount(mnt)
    finally:
        for f in work.iterdir():
            f.unlink()
        work.rmdir()


def main():
    orig, pulled = sys.argv[1], sys.argv[2]
    hashes = {}
    if len(sys.argv) > 3:
        for line in Path(sys.argv[3]).read_text().split('\n'):
            if line.split():
                name, h = line.split()
                hashes[name] = h.upper()
    failures = []
    with Mounted(orig) as lo, Mounted(pulled) as lp:
        for i, name in enumerate(NAMES, 1):
            r = run('sudo', 'fsck.f2fs', '-f', f'{lp}p{i}', check=False)
            if r.returncode or 'Fail' in r.stdout:
                failures.append(f'{name}: fsck.f2fs failed:\n{r.stdout[-2000:]}')
            mo, mp = mount(f'{lo}p{i}', 'f2fs'), mount(f'{lp}p{i}', 'f2fs')
            try:
                eo, ep = walk(mo), walk(mp)
                if set(eo) != set(ep):
                    failures.append(f'{name}: entries differ: {sorted(set(eo) ^ set(ep))[:10]}')
                for rel in sorted(set(eo) & set(ep)):
                    if eo[rel] != ep[rel]:
                        failures.append(f'{name}: {rel}: {eo[rel]} != {ep[rel]}')
                    elif eo[rel][0] == 'f' and rel not in WRITE_TARGETS:
                        if run('sudo', 'cmp', '-s', f'{mo}/{rel}', f'{mp}/{rel}', check=False).returncode:
                            failures.append(f'{name}: {rel}: content changed')
                if sudo_read(f'{mp}/files/pinned.bin') != expected_pinned(sudo_read(f'{mo}/files/pinned.bin')):
                    failures.append(f'{name}: files/pinned.bin is not the original plus the written patterns')
                check_vhdx(f'{mp}/vhd/disk.vhdx', hashes.get(name), failures, name)
            finally:
                umount(mo)
                umount(mp)
            print(f'[{name}] checked {len(eo)} entries')
    for f in failures:
        print('FAIL', f)
    print('OK' if not failures else f'FAILED: {len(failures)} problems')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
