#!/usr/bin/env bash
# Build crypto_native.dylib (macOS universal arm64 + x86_64 by default).
# Output: ../lib/mac/crypto_native.dylib
# Consumer: LenoCrypto/lib/crypto_fast.leno loads it via ffi.load("mac/crypto_native.dylib")
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

ARCHS="${ARCHS:-arm64 x86_64}"
MACOS_MIN="${MACOS_DEPLOYMENT_TARGET:-11.0}"
OUT_DIR="${OUT_DIR:-../lib/mac}"
OUT="$OUT_DIR/crypto_native.dylib"

ARCH_FLAGS=()
for a in $ARCHS; do ARCH_FLAGS+=(-arch "$a"); done

mkdir -p "$OUT_DIR"
clang -dynamiclib -O2 -g0 -Wall -Wextra \
    "${ARCH_FLAGS[@]}" \
    -mmacosx-version-min="$MACOS_MIN" \
    -ffile-prefix-map="$HERE=." \
    -Wl,-install_name,@loader_path/crypto_native.dylib \
    -o "$OUT" \
    crypto_native.c

strip -x "$OUT"
codesign --force --sign - "$OUT" >/dev/null 2>&1 || true
echo "Done: $OUT ($(lipo -archs "$OUT"))"
