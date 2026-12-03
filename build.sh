#!/bin/bash
# winf2fs build entry point.
#   ./build.sh            kernel driver f2fs.sys (signed with the win3d test certificate) + f2fsctl.exe
#   ./build.sh nosign     same, unsigned (the guest refuses to load it: error 577)
#   ./build.sh host       host tests (Linux, ASan/UBSan): core library, boot/bootdisk.c (vdcat)
#   ./build.sh efi        build/boot/f2fsboot.efi (UEFI, AArch64; edk2 headers from $EDK2)
#   ./build.sh vd         build/arm64/f2fsvd.sys (boot-start VHDX-on-f2fs virtual disk, signed)
# Outputs in build/: build/arm64/{f2fs.sys,f2fs.pdb,f2fsctl.exe}, build/host/f2fs_host_test.
# Reuses the WDK/SDK NuGet cache of win3d (unpacked by ~/crosvm/win3d/scripts/build/kmd.sh on its first run).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SDK="${SDK:-$HOME/crosvm/win3d/.cache/kmd/sdk-10.0.28000.2526-arm64}"
SDKVER=10.0.28000.0
VINC=/winsys/sdk/Include/$SDKVER          # virtual path of vfs-overlay.json (case-insensitive)
LLVM_MINGW="${LLVM_MINGW:-/opt/llvm-mingw/bin}"
CERT_DIR="${CERT_DIR:-$HOME/crosvm/win3d/signing}"
OUT="$ROOT/build"

# kernel driver NAME from the given sources (extra include dirs in INCS)
build_kernel() {
    local name=$1; shift
    local out="$OUT/arm64" obj="$OUT/arm64/obj-$name"
    mkdir -p "$obj"
    [[ -f "$SDK/vfs-overlay.json" ]] || { echo "WDK cache missing: run ~/crosvm/win3d/scripts/build/kmd.sh first" >&2; exit 1; }
    local cflags=(
        --target=aarch64-pc-windows-msvc /nologo /c /kernel /GS- /guard:cf /Gy /Gw /O2 /Z7 /W4 /Zl /Zc:wchar_t
        -Wno-unused-parameter -Wno-microsoft-anon-tag -Wno-pragma-pack -Wno-ignored-pragma-intrinsic
        -Wno-unknown-pragmas -Wno-nonportable-include-path -Wno-microsoft-enum-forward-reference
        /D_ARM64_ /DARM64 /D_WIN64 /D_KERNEL_MODE /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00
        /DPOOL_NX_OPTIN=1 /DPOOL_ZERO_DOWN_LEVEL_SUPPORT=1 /DWINF2FS_KERNEL=1
        -Xclang -ivfsoverlay -Xclang "$SDK/vfs-overlay.json"
        /imsvc "$VINC/km" /imsvc "$VINC/km/crt" /imsvc "$VINC/shared"
        /I "$ROOT/core" /I "$ROOT/driver/common"
    )
    for inc in $INCS; do cflags+=(/I "$ROOT/$inc"); done
    local objs=()
    for src in "$@"; do
        local o="$obj/$(basename "${src%.c}").obj"
        clang-cl "${cflags[@]}" "$src" /Fo"$o"
        objs+=("$o")
    done
    local libdir="$SDK/Lib/$SDKVER/km/arm64"
    lld-link-21 /nologo /machine:arm64 /driver /kernel /subsystem:native,10.0 /entry:DriverEntry \
        /nodefaultlib /dynamicbase /nxcompat /tsaware:no /guard:cf /opt:ref,icf /merge:.edata=.rdata /debug /release \
        /section:.text,PRE /section:.rdata,PR /section:.data,PRW /section:.pdata,PR \
        /pdb:"$out/$name.pdb" /out:"$out/$name.sys" "${objs[@]}" \
        "$libdir/ntoskrnl.lib" "$libdir/hal.lib" "$libdir/libcntpr.lib"
    echo "driver: $out/$name.sys"
}

build_sys() { INCS="driver/sys" build_kernel f2fs "$ROOT"/core/*.c "$ROOT"/driver/common/*.c "$ROOT"/driver/sys/*.c; }

# f2fsvd.sys: boot-start virtual disk for a VHDX on f2fs (docs/vhdx-boot-plan.md, V3)
build_vd() { INCS="boot boot/vd" build_kernel f2fsvd "$ROOT"/core/*.c "$ROOT"/driver/common/*.c "$ROOT"/boot/bootdisk.c "$ROOT"/boot/vd/*.c; }

build_ctl() {
    local out="$OUT/arm64"
    mkdir -p "$out"
    "$LLVM_MINGW/aarch64-w64-mingw32-clang" -O2 -Wall -municode -I "$ROOT/driver/sys" \
        -o "$out/f2fsctl.exe" "$ROOT/driver/ctl/f2fsctl.c"
    echo "tool: $out/f2fsctl.exe"
}

build_host() {
    local out="$OUT/host"
    mkdir -p "$out"
    cc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$ROOT/core" -o "$out/f2fs_host_test" "$ROOT"/core/*.c "$ROOT"/tests/host/*.c
    echo "host test: $out/f2fs_host_test"
    cc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -fno-omit-frame-pointer \
        -I "$ROOT/core" -I "$ROOT/boot" -o "$out/vdcat" "$ROOT"/core/*.c "$ROOT"/boot/bootdisk.c "$ROOT"/boot/host/vdcat.c
    echo "vdcat: $out/vdcat"
}

# f2fsboot.efi: freestanding AArch64 UEFI application, edk2 MdePkg headers only (no edk2 build system)
build_efi() {
    local out="$OUT/boot" obj="$OUT/boot/obj"
    local edk2="${EDK2:-$HOME/edk2-gunyah/edk2}"
    mkdir -p "$obj"
    local cflags=(
        --target=aarch64-pc-windows-msvc /nologo /c /GS- /Gs1000000 /O2 /Zl /W4 -Wno-unused-parameter
        -Wno-microsoft-anon-tag -Wno-pragma-pack -Wno-nonportable-include-path
        /DWINF2FS_EFI=1 /I "$edk2/MdePkg/Include" /I "$edk2/MdePkg/Include/AArch64" /I "$ROOT/core" /I "$ROOT/boot"
    )
    local objs=()
    for src in "$ROOT"/core/*.c "$ROOT"/boot/bootdisk.c "$ROOT"/boot/efi/*.c; do
        local o="$obj/$(basename "${src%.c}").obj"
        clang-cl "${cflags[@]}" "$src" /Fo"$o"
        objs+=("$o")
    done
    lld-link-21 /nologo /machine:arm64 /subsystem:efi_application /entry:efi_main /nodefaultlib /opt:ref \
        /out:"$out/f2fsboot.efi" "${objs[@]}"
    echo "efi: $out/f2fsboot.efi"
}

sign_sys() {
    command -v osslsigncode >/dev/null || { echo "osslsigncode missing: sudo apt install osslsigncode" >&2; exit 1; }
    local sys="$OUT/arm64/${1:-f2fs}.sys"
    osslsigncode sign -pkcs12 "$CERT_DIR/host-debug.pfx" -pass "" -h sha256 -n "winf2fs" \
        -in "$sys" -out "$sys.signed" >/dev/null
    mv -f "$sys.signed" "$sys"
    osslsigncode verify -in "$sys" -CAfile "$CERT_DIR/host-debug.cert.pem" >/dev/null && echo "signed: $sys"
}

case "${1:-all}" in
    all|sign) build_sys; build_ctl; sign_sys ;;
    nosign) build_sys; build_ctl ;;
    host) build_host ;;
    efi) build_efi ;;
    vd) build_vd; sign_sys f2fsvd ;;
    *) echo "usage: $0 [all|nosign|host|efi|vd]" >&2; exit 1 ;;
esac
