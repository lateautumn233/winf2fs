#!/bin/bash
# Verify the mounted f2fs test volumes in the Windows guest against the kernel's manifests.
#   tests/guest/run.sh [IMAGE_DIR]     default build/image (from tests/image/mkimage.sh)
# Builds verify.exe, turns manifest-<name>.json into TSV, copies both to the guest and runs verify.exe on
# the volume labelled f2fs-<name>. The driver must be loaded (tools/deploy.sh).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
IMAGE_DIR="${1:-$ROOT/build/image}"
OUT="$ROOT/build/guest"
GUEST="${GUEST:-USER@192.168.1.121}"
PASS="${GUEST_PASS:-DroidVM}"
LLVM_MINGW="${LLVM_MINGW:-/opt/llvm-mingw/bin}"
SSH=(sshpass -p "$PASS" ssh -o StrictHostKeyChecking=no -o ConnectTimeout=10 "$GUEST")
SCP=(sshpass -p "$PASS" scp -q -o StrictHostKeyChecking=no)

mkdir -p "$OUT"
"$LLVM_MINGW/aarch64-w64-mingw32-clang" -O2 -Wall -o "$OUT/verify.exe" "$ROOT/tests/guest/verify.c" -lbcrypt

python3 - "$IMAGE_DIR" "$OUT" <<'PY'
import json, sys
from pathlib import Path
image_dir, out = Path(sys.argv[1]), Path(sys.argv[2])
for manifest in sorted(image_dir.glob('manifest-*.json')):
    name = manifest.stem.removeprefix('manifest-')
    rows = []
    for e in json.loads(manifest.read_text())['entries']:
        rows.append('\t'.join([
            e['path'].encode().hex() or '-',
            e['type'],
            str(e.get('size', 0)),
            str(e['mtime_ns']),
            e.get('sha256', '-'),
            e['target'].encode().hex() if e.get('target') else '-',
            ','.join(e.get('flags', [])) or '-',
            str(e['children']) if e['type'] == 'dir' else '-',
        ]))
    (out / f'manifest-{name}.tsv').write_text('\n'.join(rows) + '\n')
PY

"${SSH[@]}" "New-Item -ItemType Directory -Force C:\\winf2fs\\test | Out-Null"
"${SCP[@]}" "$OUT/verify.exe" "$OUT"/manifest-*.tsv "$GUEST:/C:/winf2fs/test/"

status=0
for tsv in "$OUT"/manifest-*.tsv; do
    name=$(basename "$tsv" .tsv)
    name=${name#manifest-}
    drive=$("${SSH[@]}" "(Get-Volume -FileSystemLabel f2fs-$name -ErrorAction SilentlyContinue).DriveLetter" | tr -d '\r\n ')
    if [[ -z "$drive" ]]; then
        echo "[$name] no volume labelled f2fs-$name in the guest"
        status=1
        continue
    fi
    echo "[$name] ${drive}:"
    # image sections: run an exe (importing a DLL) straight from the volume; it exits with 42
    out=$("${SSH[@]}" "& ${drive}:\\exec\\hello.exe; \"exit \$LASTEXITCODE\"" | tr -d '\r')
    if grep -q '^exit 42$' <<<"$out"; then
        echo "exec: $(head -1 <<<"$out")"
    else
        echo "FAIL exec: $out"
        status=1
    fi
    "${SSH[@]}" "\$env:VERIFY_VERBOSE='${VERIFY_VERBOSE:-}'; C:\\winf2fs\\test\\verify.exe ${drive}: C:\\winf2fs\\test\\manifest-$name.tsv" | tail -${VERIFY_TAIL:-40} || status=1
done
exit $status
