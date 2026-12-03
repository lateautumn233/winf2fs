#!/usr/bin/env python3
"""Run the host core-library walk on every partition of the test image and compare with the kernel's manifests.

  tests/host/run.py [IMAGE_DIR]      default build/image (from tests/image/mkimage.sh)

Checked per entry: path set, type, size, link count, mtime, content SHA-256 (compressed files must be refused with
EUNSUPP), symlink target. Exit status 0 only when every partition matches.
"""
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST = ROOT / 'build/host/f2fs_host_test'


def partitions(image):
    """(name, byte offset, byte size) from the GPT, names as mkimage.sh set them (f2fs-<name>)."""
    out = json.loads(subprocess.run(['sfdisk', '--json', str(image)], capture_output=True, text=True, check=True).stdout)
    table = out['partitiontable']
    sector = table.get('sectorsize', 512)
    for p in table['partitions']:
        yield p['name'].removeprefix('f2fs-'), p['start'] * sector, p['size'] * sector


def walk(image, offset, size):
    r = subprocess.run([str(TEST), str(image), str(offset), str(size)], capture_output=True, text=True)
    got = {}
    for line in r.stdout.splitlines():
        path, typ, fsize, nlink, mtime, content, target = line.split('\t')
        got[bytes.fromhex(path).decode()] = {'type': typ, 'size': int(fsize), 'nlink': int(nlink), 'mtime_ns': int(mtime),
                                             'content': content,
                                             'target': None if target == '-' else bytes.fromhex(target).decode()}
    return r.returncode, r.stderr, got


def compare(manifest, got):
    errors = []
    want = {e['path']: e for e in manifest['entries']}
    for path in sorted(set(want) - set(got)):
        errors.append(f'missing: {path!r}')
    for path in sorted(set(got) - set(want)):
        errors.append(f'unexpected: {path!r}')
    for path in sorted(set(want) & set(got)):
        w, g = want[path], got[path]
        if w['type'] != g['type']:
            errors.append(f'{path!r}: type {g["type"]} != {w["type"]}')
            continue
        if w['nlink'] != g['nlink'] and w['type'] != 'dir':      # directory i_links is counted differently from the VFS nlink
            errors.append(f'{path!r}: nlink {g["nlink"]} != {w["nlink"]}')
        if w['mtime_ns'] != g['mtime_ns']:
            errors.append(f'{path!r}: mtime {g["mtime_ns"]} != {w["mtime_ns"]}')
        if w['type'] == 'file':
            if w['size'] != g['size']:
                errors.append(f'{path!r}: size {g["size"]} != {w["size"]}')
            expect = 'EUNSUPP' if 'compressed' in w.get('flags', []) or 'encrypted' in w.get('flags', []) else w['sha256']
            if g['content'] != expect:
                errors.append(f'{path!r}: content {g["content"]} != {expect}')
        elif w['type'] == 'symlink' and w['target'] != g['target']:
            errors.append(f'{path!r}: symlink target differs')
    return errors


def main():
    image_dir = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / 'build/image'
    image = image_dir / 'f2fs-test.img'
    ok = True
    for name, offset, size in partitions(image):
        manifest = json.loads((image_dir / f'manifest-{name}.json').read_text())
        code, stderr, got = walk(image, offset, size)
        errors = compare(manifest, got)
        if code:
            errors.insert(0, f'walk exit code {code}: {stderr.strip()}')
        status = 'OK' if not errors else f'{len(errors)} mismatches'
        print(f'[{name}] {len(got)}/{len(manifest["entries"])} entries, {status}')
        for e in errors[:30]:
            print('  ', e)
        ok &= not errors
    sys.exit(0 if ok else 1)


if __name__ == '__main__':
    main()
