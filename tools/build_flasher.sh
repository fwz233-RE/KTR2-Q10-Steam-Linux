#!/usr/bin/env bash
# Build zero-dependency native Windows x64 one-click flasher (KTR2-Q10-OneClick-Flash.exe)
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OUT="${1:-$ROOT/KTR2-Q10-OneClick-Flash.exe}"

x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -municode -static \
    "$ROOT/src/flasher/ktr2_oneclick_flash.c" \
    -o "$OUT" \
    -lbcrypt -lshell32 -ladvapi32

ls -lh "$OUT"
