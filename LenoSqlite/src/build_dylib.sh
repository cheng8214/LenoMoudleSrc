#!/usr/bin/env bash
# Build sqlite3.dylib (macOS universal arm64 + x86_64 by default).
# Output: ../lib/mac/sqlite3.dylib
# Source: SQLite 3.55.0 amalgamation (sqlite3.c), so no extra wrapper .c is needed.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

ARCHS="${ARCHS:-arm64 x86_64}"
MACOS_MIN="${MACOS_DEPLOYMENT_TARGET:-11.0}"
OUT_DIR="${OUT_DIR:-../lib/mac}"
OUT="$OUT_DIR/sqlite3.dylib"

ARCH_FLAGS=()
for a in $ARCHS; do ARCH_FLAGS+=(-arch "$a"); done

mkdir -p "$OUT_DIR"
clang -dynamiclib -O2 -g0 -Wall -Wextra \
    "${ARCH_FLAGS[@]}" \
    -mmacosx-version-min="$MACOS_MIN" \
    -DSQLITE_THREADSAFE=1 \
    -ffile-prefix-map="$HERE=." \
    -Wl,-install_name,@loader_path/sqlite3.dylib \
    -o "$OUT" \
    sqlite3.c -lpthread -lm

strip -x "$OUT"
codesign --force --sign - "$OUT" >/dev/null 2>&1 || true
echo "Done: $OUT ($(lipo -archs "$OUT"))"