#!/bin/bash
# Build the executables placed on the test image (exec/): hello.exe importing helper.dll.
#   tests/guest/exec/build.sh OUT_DIR
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="$1"
CC="${LLVM_MINGW:-/opt/llvm-mingw/bin}/aarch64-w64-mingw32-clang"
mkdir -p "$OUT"
"$CC" -O2 -Wall -shared -o "$OUT/helper.dll" "$HERE/helper.c" -Wl,--out-implib,"$OUT/libhelper.dll.a"
"$CC" -O2 -Wall -o "$OUT/hello.exe" "$HERE/hello.c" -L"$OUT" -lhelper
rm -f "$OUT/libhelper.dll.a"
