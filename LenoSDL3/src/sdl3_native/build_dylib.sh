#!/usr/bin/env bash
# Build sdl3_native.dylib: CPU-side render helpers for LenoSDL3 (pure math, no SDL link).
# Output: ../../lib/mac/sdl3_native.dylib
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

ARCHS="${ARCHS:-arm64 x86_64}"
MACOS_MIN="${MACOS_DEPLOYMENT_TARGET:-11.0}"
OUT_DIR="${OUT_DIR:-../../lib/mac}"
OUT="$OUT_DIR/sdl3_native.dylib"

ARCH_FLAGS=()
for a in $ARCHS; do ARCH_FLAGS+=(-arch "$a"); done

mkdir -p "$OUT_DIR"
clang -dynamiclib -O2 -g0 \
    "${ARCH_FLAGS[@]}" \
    -mmacosx-version-min="$MACOS_MIN" \
    -ffile-prefix-map="$HERE=." \
    -Wl,-install_name,@loader_path/sdl3_native.dylib \
    -o "$OUT" \
    sdl3_native.c -lm

strip -x "$OUT"
codesign --force --sign - "$OUT" >/dev/null 2>&1 || true
echo "Done: $OUT ($(lipo -archs "$OUT"))"
