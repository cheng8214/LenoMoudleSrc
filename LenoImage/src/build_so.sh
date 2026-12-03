#!/bin/sh
# Build image_native.so: stb_image + gif_decode + libwebp(decode-only, static).
# Linux counterpart of build_dll.bat. Output: ../lib/linux/image_native.so
set -e
cd "$(dirname "$0")"
SRC="image_native.c gif_decode.c $(find libwebp/src/dec libwebp/src/dsp libwebp/src/utils -name '*.c')"
mkdir -p ../lib/linux
gcc -shared -O2 -fPIC -o ../lib/linux/image_native.so $SRC -Ilibwebp -Ilibwebp/src -lm
echo "Done: ../lib/linux/image_native.so"
