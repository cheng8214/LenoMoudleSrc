#!/usr/bin/env bash
# Build quirc.dylib (macOS universal arm64 + x86_64 by default).
# Output: ../lib/mac/quirc.dylib
# Consumer: LenoQR/lib/qr_native.leno loads it via ffi.load("mac/quirc.dylib")
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

ARCHS="${ARCHS:-arm64 x86_64}"
MACOS_MIN="${MACOS_DEPLOYMENT_TARGET:-11.0}"
OUT_DIR="${OUT_DIR:-../lib/mac}"
OUT="$OUT_DIR/quirc.dylib"

ARCH_FLAGS=()
for a in $ARCHS; do ARCH_FLAGS+=(-arch "$a"); done

TMP_OBJ="$(mktemp -d "${TMPDIR:-/tmp}/leno-quirc-mac.XXXXXX")"
trap 'rm -rf "$TMP_OBJ"' EXIT

for src in quirc.c decode.c identify.c version_db.c; do
    clang -c -O2 -g0 "${ARCH_FLAGS[@]}" -mmacosx-version-min="$MACOS_MIN" \
        -ffile-prefix-map="$HERE=." -o "$TMP_OBJ/${src%.c}.o" "$src"
done
clang -c -O2 -g0 -Wall -Wextra -fvisibility=hidden "${ARCH_FLAGS[@]}" \
    -mmacosx-version-min="$MACOS_MIN" -ffile-prefix-map="$HERE=." \
    -o "$TMP_OBJ/leno_qr.o" leno_qr.c

mkdir -p "$OUT_DIR"
clang -dynamiclib "${ARCH_FLAGS[@]}" -mmacosx-version-min="$MACOS_MIN" \
    -Wl,-install_name,@loader_path/quirc.dylib \
    -o "$OUT" \
    "$TMP_OBJ/quirc.o" "$TMP_OBJ/decode.o" "$TMP_OBJ/identify.o" "$TMP_OBJ/version_db.o" "$TMP_OBJ/leno_qr.o"

strip -x "$OUT"
codesign --force --sign - "$OUT" >/dev/null 2>&1 || true
echo "Done: $OUT ($(lipo -archs "$OUT"))"
