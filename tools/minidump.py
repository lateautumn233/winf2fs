#!/usr/bin/env python3
"""Minimal reader for Windows 64-bit kernel minidumps (PAGEDU64 triage dumps).

  tools/minidump.py DUMP [-m]

Prints the bug check, the faulting address and every stack slot that points into a loaded image as
module+offset (look the ntoskrnl offsets up in IDA, ours with llvm-symbolizer and build/arm64/f2fs.pdb);
-m also lists the loaded modules. Offsets in the triage header are absolute file offsets.
"""
import struct
import sys


def u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def u64(b, o):
    return struct.unpack_from('<Q', b, o)[0]


def main():
    d = open(sys.argv[1], 'rb').read()
    if d[:8] != b'PAGEDU64':
        sys.exit('not a 64-bit dump')
    code = u32(d, 0x38)
    params = [u64(d, 0x40 + 8 * i) for i in range(4)]
    print(f'bugcheck {code:#x} ' + ' '.join(f'{p:#x}' for p in params))
    t = 0x2000
    fields = struct.unpack_from('<19I', d, t)
    (_, size, valid, ctx, exc, mm, unloaded, prcb, process, thread, stack, stack_size, drivers, ndrivers,
     strings, strings_size, broken, options, _pad) = fields
    top = u64(d, t + 0x48)
    # driver list: DUMP_DRIVER_ENTRY64 {ULONG DriverNameOffset; KLDR_DATA_TABLE_ENTRY64 LdrEntry}
    mods = []
    esz = 4 + 4 + 0x88       # name offset, padding, KLDR_DATA_TABLE_ENTRY (amd64/arm64 layout)
    for i in range(ndrivers):
        e = drivers + i * esz
        name_off = u32(d, e)
        ldr = e + 8
        base = u64(d, ldr + 0x30)
        img = u32(d, ldr + 0x40)
        nlen = u32(d, name_off)
        name = d[name_off + 4:name_off + 4 + nlen * 2].decode('utf-16le', 'replace')
        mods.append((base, img, name))
    mods.sort()
    def where(a):
        for base, img, name in mods:
            if base <= a < base + img:
                off = a - base
                return f'{name}+{off:#x}'
        return None

    print(f'parameter 4 as address: {where(params[3]) or hex(params[3])}')
    print(f'stack: {stack_size:#x} bytes at top {top:#x}')
    for i in range(0, stack_size, 8):
        v = u64(d, stack + i)
        w = where(v)
        if w:
            print(f'  sp+{i:#06x} {v:#x} {w}')
    if '-m' in sys.argv:
        for base, img, name in mods:
            print(f'{base:#x} {img:#x} {name}')


if __name__ == '__main__':
    main()
