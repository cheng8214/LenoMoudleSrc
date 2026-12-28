#!/usr/bin/env bash
# Build libhwcore.dylib (macOS universal arm64 + x86_64 by default).
# Output: ../lib/mac/libhwcore.dylib
# Consumer: LenoHw/lib/hw_native.leno loads it via ffi.load("mac/libhwcore.dylib")
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

ARCHS="${ARCHS:-arm64 x86_64}"
MACOS_MIN="${MACOS_DEPLOYMENT_TARGET:-11.0}"
OUT_DIR="${OUT_DIR:-../lib/mac}"
OUT="$OUT_DIR/libhwcore.dylib"

ARCH_FLAGS=()
for a in $ARCHS; do ARCH_FLAGS+=(-arch "$a"); done

mkdir -p "$OUT_DIR"
clang -dynamiclib -O2 -g0 -Wall -Wextra \
    "${ARCH_FLAGS[@]}" \
    -mmacosx-version-min="$MACOS_MIN" \
    -ffile-prefix-map="$HERE=." \
    -DHWCORE_EXPORTS \
    -I. \
    -Wl,-install_name,@loader_path/libhwcore.dylib \
    -o "$OUT" \
    hw_posix.c -lm

strip -x "$OUT"
codesign --force --sign - "$OUT" >/dev/null 2>&1 || true
echo "Done: $OUT ($(lipo -archs "$OUT"))"
