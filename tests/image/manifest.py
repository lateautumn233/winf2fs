#!/usr/bin/env python3
"""Write the JSON manifest of a mounted f2fs volume: every entry's type, size, SHA-256 (regular files),
symlink target, link count, mtime and inode flags (FS_IOC_GETFLAGS: compressed/casefold/verity/encrypted/inline...).
Usage (root): manifest.py MOUNTPOINT > manifest.json"""
import array
import fcntl
import hashlib
import json
import os
import stat
import sys

FS_IOC_GETFLAGS = 0x80086601
FLAG_NAMES = {0x00000004: 'compressed', 0x00000010: 'immutable', 0x00000800: 'encrypted', 0x00001000: 'indexed',
              0x00100000: 'verity', 0x10000000: 'inline_data', 0x40000000: 'casefold'}


def flags(path):
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    except OSError:
        return []
    try:
        buf = array.array('l', [0])
        fcntl.ioctl(fd, FS_IOC_GETFLAGS, buf, True)
        return [n for bit, n in FLAG_NAMES.items() if buf[0] & bit]
    except OSError:
        return []
    finally:
        os.close(fd)


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def entry(root, path):
    st = os.lstat(path)
    rel = os.path.relpath(path, root)
    e = {'path': '' if rel == '.' else rel.replace(os.sep, '/'), 'ino': st.st_ino, 'nlink': st.st_nlink,
         'mtime_ns': st.st_mtime_ns, 'mode': st.st_mode & 0o7777}
    if stat.S_ISREG(st.st_mode):
        e.update(type='file', size=st.st_size, sha256=sha256(path), allocated=st.st_blocks * 512)
    elif stat.S_ISDIR(st.st_mode):
        e.update(type='dir', children=len(os.listdir(path)))
    elif stat.S_ISLNK(st.st_mode):
        e.update(type='symlink', target=os.readlink(path), size=st.st_size)
    else:
        e.update(type='fifo' if stat.S_ISFIFO(st.st_mode) else 'chardev' if stat.S_ISCHR(st.st_mode) else 'other')
    if not stat.S_ISLNK(st.st_mode):
        e['flags'] = flags(path)
    return e


def main():
    root = sys.argv[1]
    entries = [entry(root, root)]
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        for name in sorted(dirnames + filenames):
            entries.append(entry(root, os.path.join(dirpath, name)))
    sv = os.statvfs(root)
    json.dump({'block_size': sv.f_frsize, 'blocks': sv.f_blocks, 'free': sv.f_bfree, 'entries': entries},
              sys.stdout, indent=1, ensure_ascii=False)
    print()


if __name__ == '__main__':
    main()
