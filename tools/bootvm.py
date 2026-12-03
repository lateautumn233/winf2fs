#!/usr/bin/env python3
"""The VHDX boot test VM (docs/vhdx-boot-plan.md), visible in the app.

  bootvm.py create     add "winf2fs VHDX boot test" to the app: the Windows VM's settings (firmware, display,
                       GPU, CPUs...) with the boot test disk as its only disk; the Windows VM is not touched
  bootvm.py esp [EFI]  write build/boot/f2fsboot.efi (or EFI) as \\EFI\\BOOT\\BOOTAA64.EFI into the ESP of the
                       boot test disk on the phone, in place (both VMs must be stopped)
  bootvm.py serial [PORT]   the VM's serial console log (sbsa1, the port EMS and the firmware use; or serial1),
                       ANSI control sequences stripped
  bootvm.py start|stop|status|delete

The boot test disk is also attached to the Windows VM (vmdisk.py --disk bootdisk.img attach) for installing
into the VHDX: never run both VMs at once.
"""
import argparse
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location('vmdisk', ROOT / 'tools/vmdisk.py')
vmdisk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vmdisk)
ios, su = vmdisk.ios, vmdisk.su

VM_ID = str(uuid.uuid5(uuid.NAMESPACE_DNS, 'winf2fs-vhdx-boot.droidvm'))
NAME = 'winf2fs VHDX boot test'
DISK = vmdisk.FOLDER + '/bootdisk.img'
ESP_OFFSET_MIB = 1          # tests/boot/mkbootdisk.sh: p1 starts at sector 2048
ESP_MB = 64


def row(ipc, vm_id):
    return next((r for r in ipc.call('vm_list').get('data', []) if r['id'] == vm_id), None)


def require_stopped(ipc, *ids):
    for vm_id in ids:
        r = row(ipc, vm_id)
        if r and r.get('state') != 'STOPPED':
            raise SystemExit(f'stop {r.get("name", vm_id)} first ({r.get("state")})')


def create():
    ipc = ios.Ipc()
    if row(ipc, VM_ID):
        raise SystemExit(f'already there: {VM_ID}')
    vm = json.loads(json.dumps(vmdisk.vm_entry()))
    # the app only accepts disks registered in its disk library; an extra --block needs no registration
    vm.update(id=VM_ID, name=NAME, auto_up=False, networks=[], disks=[],
              extra_options=['--block', DISK + ',lock=false'])
    vm['boot']['uefi']['vars'] = ''
    status = ipc.call('vm_config_status')
    reply = ipc.call('vm_config_apply', revision=status['revision'], operations=[{'op': 'create', 'config': vm}])
    print('create', reply.get('success'), reply.get('message', ''), reply.get('error', ''))
    if not reply.get('success'):
        raise SystemExit(1)


def esp(efi):
    ipc = ios.Ipc()
    require_stopped(ipc, VM_ID, vmdisk.VM_ID)
    with tempfile.TemporaryDirectory() as tmp:
        img = os.path.join(tmp, 'esp.img')
        env = dict(os.environ, MTOOLS_SKIP_CHECK='1')
        subprocess.run(['mkfs.vfat', '-F', '32', '-n', 'EFI', '-C', img, str(ESP_MB * 1024)], check=True,
                       capture_output=True)
        subprocess.run(['mmd', '-i', img, '::/EFI', '::/EFI/BOOT'], check=True, env=env)
        subprocess.run(['mcopy', '-i', img, efi, '::/EFI/BOOT/BOOTAA64.EFI'], check=True, env=env)
        remote = '/data/local/tmp/winf2fs-esp.img'
        ios.adb('push', img, remote, timeout=300)
    print(su(f'dd if={remote} of={DISK} bs=1M seek={ESP_OFFSET_MIB} conv=notrunc,fsync 2>&1 | tail -1; '
             f'rm -f {remote}').strip())


def serial(port):
    import re
    log = f'/data/data/{ios.APP.rsplit("/", 1)[-1]}/cache/console_{VM_ID}_{port}.log'
    text = su(f'cat {log}')
    text = re.sub(r'\x1b\[[0-9;=?]*[A-Za-z]', '\n', text).replace('\r', '')
    print(re.sub(r'\n\s*\n+', '\n', text).strip())


def control(cmd):
    ipc = ios.Ipc()
    r = row(ipc, VM_ID)
    if cmd == 'status':
        print(r.get('state') if r else 'missing', VM_ID)
        return
    if not r:
        raise SystemExit('not created')
    if cmd == 'start':
        require_stopped(ipc, vmdisk.VM_ID)
    print(cmd, ipc.call('vm_' + cmd, vm_id=VM_ID).get('success'))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='cmd', required=True)
    sub.add_parser('create')
    sub.add_parser('esp').add_argument('efi', nargs='?', default=str(ROOT / 'build/boot/f2fsboot.efi'))
    sub.add_parser('serial').add_argument('port', nargs='?', default='sbsa1')
    for name in ('start', 'stop', 'status', 'delete'):
        sub.add_parser(name)
    args = p.parse_args()
    if args.cmd == 'create':
        create()
    elif args.cmd == 'esp':
        esp(args.efi)
    elif args.cmd == 'serial':
        serial(args.port)
    else:
        control(args.cmd)


if __name__ == '__main__':
    main()
