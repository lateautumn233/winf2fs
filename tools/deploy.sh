#!/bin/bash
# Install / update f2fs.sys in the DroidVM Windows guest over SSH (the guest's SSH shell is PowerShell).
#   tools/deploy.sh            copy build/arm64/{f2fs.sys,f2fsctl.exe}, point the service at the new file,
#                              reboot the guest if an older driver is loaded, start the service, print the log
#   VERIFIER=1 tools/deploy.sh   same, with Driver Verifier (/standard) on the new image (always reboots)
#   tools/deploy.sh stop       try to unload (f2fsctl unload + sc stop; currently stays STOP_PENDING, see progress.md)
#   tools/deploy.sh log        print the driver log
#   tools/deploy.sh reboot     reboot the guest and wait for SSH
#   tools/deploy.sh ssh CMD    run CMD in the guest
#
# A loaded driver image is locked, so every build is copied under its own name f2fs-<sha>.sys and the
# service's ImagePath is switched to it. The service stays demand-start: a driver that crashes while
# mounting cannot put the guest into a boot loop.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
GUEST="${GUEST:-USER@192.168.1.121}"
PASS="${GUEST_PASS:-DroidVM}"
DIR='C:\winf2fs'
SSH=(sshpass -p "$PASS" ssh -o StrictHostKeyChecking=no -o ConnectTimeout=10 "$GUEST")

guest() { "${SSH[@]}" "$@"; }

wait_ssh() {
    sleep 30
    for _ in $(seq 1 40); do
        if timeout 8 "${SSH[@]}" "echo up" 2>/dev/null | grep -q up; then
            return 0
        fi
        sleep 5
    done
    echo "guest did not come back" >&2
    return 1
}

reboot_guest() {
    guest "shutdown /r /t 0" >/dev/null 2>&1 || true
    wait_ssh
}

state() {
    guest "(Get-Service f2fs -ErrorAction SilentlyContinue).Status" 2>/dev/null | tr -d '\r'
}

install() {
    local sys="$ROOT/build/arm64/f2fs.sys" name
    name="f2fs-$(sha256sum "$sys" | cut -c1-12).sys"
    guest "New-Item -ItemType Directory -Force $DIR | Out-Null"
    cp "$sys" "/tmp/$name"
    sshpass -p "$PASS" scp -q -o StrictHostKeyChecking=no "/tmp/$name" "$GUEST:/C:/winf2fs/$name"
    rm -f "/tmp/$name"
    # f2fsctl.exe is in use only while a command runs; copy it under a temporary name, then move
    sshpass -p "$PASS" scp -q -o StrictHostKeyChecking=no "$ROOT/build/arm64/f2fsctl.exe" "$GUEST:/C:/winf2fs/f2fsctl.new.exe"
    guest "Move-Item -Force $DIR\\f2fsctl.new.exe $DIR\\f2fsctl.exe"
    if [[ -z "$(state)" ]]; then
        guest "sc.exe create f2fs type= filesys start= demand binPath= $DIR\\$name" >/dev/null
    else
        guest "sc.exe config f2fs binPath= $DIR\\$name" >/dev/null
    fi
    if [[ -n "${VERIFIER:-}" ]]; then
        # verifier settings name the image file, so they follow every new build and need a reboot
        guest "verifier.exe /standard /driver $name | Out-Null; exit 0" >/dev/null  # exits 2: reboot required
        echo "driver verifier set for $name: rebooting the guest"
        reboot_guest
    elif [[ "$(state)" != Stopped ]]; then
        echo "an older driver is loaded: rebooting the guest"
        reboot_guest
    fi
    # remove the images of earlier builds (a loaded one is locked and stays)
    guest "Get-ChildItem $DIR\\f2fs*.sys | Where-Object Name -ne '$name' | Remove-Item -ErrorAction SilentlyContinue"
    guest "sc.exe start f2fs | Select-String STATE; & $DIR\\f2fsctl.exe info; & $DIR\\f2fsctl.exe log"
}

case "${1:-install}" in
install) install ;;
stop) guest "& $DIR\\f2fsctl.exe unload; sc.exe stop f2fs" ;;
log) guest "& $DIR\\f2fsctl.exe log" ;;
reboot) reboot_guest ;;
ssh) shift; guest "$@" ;;
*) echo "usage: $0 [install|stop|log|reboot|ssh CMD]" >&2; exit 1 ;;
esac
