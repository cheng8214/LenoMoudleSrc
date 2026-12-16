#!/bin/sh
# Build sdl3_native.so: CPU-side render helpers for LenoSDL3 (pure math, no SDL link).
# Output: ../../lib/linux/sdl3_native.so  (LenoMoudleSrc/LenoSDL3/lib/linux)
set -e
cd "$(dirname "$0")"
mkdir -p ../../lib/linux
# -static-libgcc keeps the .so free of libgcc_s.so.1 (same reason as image_native).
gcc -shared -O2 -fPIC -static-libgcc -o ../../lib/linux/sdl3_native.so sdl3_native.c -lm
echo "Done: ../../lib/linux/sdl3_native.so"
