#!/usr/bin/env python3
"""Attach the f2fs test disk to the DroidVM Windows VM.

  vmdisk.py push IMG      copy IMG to the phone as the test disk (owner fixed so the app's daemon can open it)
  vmdisk.py push --live IMG   rewrite the attached disk in place (take it offline in the guest first)
  vmdisk.py push --gz IMG     same as push, gzip-compressed on the way (images that are mostly zeros)
  vmdisk.py pull IMG      copy the test disk from the phone to IMG (take it offline in the guest first)
  vmdisk.py attach        add "--block <test disk>,lock=false" to the Windows VM's extra_options
  vmdisk.py attach --opts K=V[,K=V]   same, with more crosvm block options (e.g. async-executor=uring);
                          an already attached disk keeps its place
  vmdisk.py detach        remove it again
  vmdisk.py start|stop|status
--disk NAME (before the command) picks another disk file in the same phone folder (default f2fs-test.img),
e.g. the boot test disk of tests/boot/mkbootdisk.sh.

Only the test disk's two extra_options entries are touched; every other setting made in the app (CPU pinning, disks,
network...) is kept: the VM's current vms.json entry is read back and replaced through the daemon's configuration
transaction. The daemon IPC is the iOS tool's (imported, never modified).
"""
import argparse
import importlib.util
import json
import os
import shlex
import sys
from pathlib import Path

IOS_TOOL = Path.home() / 'crosvm/ios/tools/droidvm-app.py'
VM_ID = '33a5c535-5578-4bee-90e4-7a7f8139aca8'          # "Windows 11 ARM64 (DroidVM)"
FOLDER = '/data/media/0/DroidVM/winf2fs'
DISK_NAME = 'f2fs-test.img'
REFERENCE = '/data/media/0/DroidVM/Windows 11 ARM64 (DroidVM)_2/win11-droidvm-final.qcow2'   # owner template

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('ios_droidvm_app', IOS_TOOL)
ios = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ios)
ios.SERIAL = os.environ.get('WINF2FS_PHONE', '192.168.1.203:33445')   # rig.env's PHONE may name another phone


def su(command, **kw):
    return ios.adb('shell', 'su -c ' + shlex.quote(command), **kw)


ios.sh = su      # adbd is not root on this phone: the daemon's port/token files need su


def vm_entry():
    vms = json.loads(su(f'cat {ios.APP}/files/vms.json'))['vms']
    return next(v for v in vms if v['id'] == VM_ID)


def vm_row(ipc):
    return next((r for r in ipc.call('vm_list').get('data', []) if r['id'] == VM_ID), None)


def replace(ipc, vm):
    status = ipc.call('vm_config_status')
    reply = ipc.call('vm_config_apply', revision=status['revision'], operations=[{'op': 'replace', 'config': vm}])
    print('replace', reply.get('success'), reply.get('message', ''), reply.get('error', ''))
    if not reply.get('success'):
        raise SystemExit(1)


def strip_disk(options):
    out, i = [], 0
    while i < len(options):
        if options[i] == '--block' and i + 1 < len(options) and options[i + 1].split(',')[0] == disk_path():
            i += 2
            continue
        out.append(options[i])
        i += 1
    return out


def set_disk(attach, opts=''):
    ipc = ios.Ipc()
    row = vm_row(ipc)
    if row and row.get('state') != 'STOPPED':
        raise SystemExit(f'stop the VM first ({row.get("state")})')
    vm = vm_entry()
    old = vm.get('extra_options', [])
    value = disk_path() + ',lock=false' + (',' + opts if opts else '')
    at = next((i for i in range(len(old) - 1) if old[i] == '--block' and old[i + 1].split(',')[0] == disk_path()), None)
    if attach and at is not None:
        # keep its place: the order of the --block options is the order of the PCI slots in the guest
        options = old[:at + 1] + [value] + old[at + 2:]
    else:
        options = strip_disk(old)
        if attach:
            options += ['--block', value]
    vm['extra_options'] = options
    replace(ipc, vm)
    print('extra_options:', options)


def disk_path():
    return f'{FOLDER}/{DISK_NAME}'


def push(image, live=False, gz=False):
    tmp = '/data/local/tmp/winf2fs-disk.img'
    DISK = disk_path()
    if gz:
        import subprocess
        import tempfile
        with tempfile.NamedTemporaryFile(suffix='.gz', dir=os.path.dirname(os.path.abspath(image))) as packed:
            subprocess.run(['gzip', '-1', '-c', image], stdout=packed, check=True)
            ios.adb('push', packed.name, tmp + '.gz', timeout=900)
        su(f'rm -f {tmp} && gzip -d {tmp}.gz')
    else:
        ios.adb('push', image, tmp, timeout=900)
    if live:
        # crosvm keeps the attached file open: rewrite it in place (same inode, same size) instead of
        # replacing it. Take the disk offline in the guest first.
        su(f'dd if={tmp} of={DISK} bs=4M conv=notrunc,fsync 2>&1 | tail -1 && rm -f {tmp}')
        print(su(f'ls -l {DISK}').strip())
        return
    su(f'mkdir -p {FOLDER} && mv -f {tmp} {DISK} && '
       f'chown $(stat -c %u:%g "{REFERENCE}") {FOLDER} {DISK} && chmod 770 {FOLDER} && chmod 660 {DISK} && ls -l {DISK}')
    print(su(f'ls -l {DISK}').strip())


def pull(image):
    tmp = '/data/local/tmp/winf2fs-pull.img'
    DISK = disk_path()
    su(f'cp {DISK} {tmp} && chmod 644 {tmp}')
    ios.adb('pull', tmp, image, timeout=900)
    su(f'rm -f {tmp}')


def control(cmd):
    ipc = ios.Ipc()
    row = vm_row(ipc)
    if cmd == 'status':
        print(row.get('state') if row else 'missing', VM_ID)
        print('extra_options:', vm_entry().get('extra_options'))
    else:
        print(cmd, ipc.call('vm_' + cmd, vm_id=VM_ID).get('success'))


def main():
    global DISK_NAME
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--disk', default=DISK_NAME, help='disk file name in the phone folder')
    sub = p.add_subparsers(dest='cmd', required=True)
    pp = sub.add_parser('push')
    pp.add_argument('image')
    sub.add_parser('pull').add_argument('image')
    pp.add_argument('--live', action='store_true',
                    help='overwrite the attached image in place (disk offline in the guest, same size)')
    pp.add_argument('--gz', action='store_true', help='compress on the way (mostly-zero images)')
    sub.add_parser('attach').add_argument('--opts', default='', help='more crosvm block options, K=V[,K=V]')
    for name in ('detach', 'start', 'stop', 'status'):
        sub.add_parser(name)
    args = p.parse_args()
    DISK_NAME = args.disk
    if args.cmd == 'push':
        push(args.image, args.live, args.gz)
    elif args.cmd == 'pull':
        pull(args.image)
    elif args.cmd in ('attach', 'detach'):
        set_disk(args.cmd == 'attach', getattr(args, 'opts', ''))
    else:
        control(args.cmd)


if __name__ == '__main__':
    main()
