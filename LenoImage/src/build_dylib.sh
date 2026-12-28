#!/usr/bin/env bash
# Build image_native.dylib: stb_image + gif_decode + libwebp (decode-only, static).
# Output: ../lib/mac/image_native.dylib
# Consumer: LenoImage/lib/image_native.leno loads it via ffi.load("mac/image_native.dylib")
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

ARCHS="${ARCHS:-arm64 x86_64}"
MACOS_MIN="${MACOS_DEPLOYMENT_TARGET:-11.0}"
OUT_DIR="${OUT_DIR:-../lib/mac}"
OUT="$OUT_DIR/image_native.dylib"

ARCH_FLAGS=()
for a in $ARCHS; do ARCH_FLAGS+=(-arch "$a"); done

WEBP_SRCS=()
while IFS= read -r f; do
    WEBP_SRCS+=("$f")
done < <(find libwebp/src/dec libwebp/src/dsp libwebp/src/utils -name '*.c' | sort)

mkdir -p "$OUT_DIR"
clang -dynamiclib -O2 -g0 \
    "${ARCH_FLAGS[@]}" \
    -mmacosx-version-min="$MACOS_MIN" \
    -ffile-prefix-map="$HERE=." \
    -Ilibwebp -Ilibwebp/src \
    -Wl,-install_name,@loader_path/image_native.dylib \
    -o "$OUT" \
    image_native.c gif_decode.c "${WEBP_SRCS[@]}" -lm

strip -x "$OUT"
codesign --force --sign - "$OUT" >/dev/null 2>&1 || true
echo "Done: $OUT ($(lipo -archs "$OUT"))"
