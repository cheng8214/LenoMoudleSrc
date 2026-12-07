#!/bin/sh
# Build zlib_native.so (Linux x64). Mirrors build_dll.bat.
# Output: ../lib/linux/zlib_native.so
set -e
cd "$(dirname "$0")"
mkdir -p ../lib/linux
gcc -shared -O2 -fPIC -Wall -Wextra -static-libgcc -o ../lib/linux/zlib_native.so \
  zlib_dll.c adler32.c crc32.c deflate.c inflate.c inffast.c inftrees.c trees.c zutil.c compress.c uncompr.c
echo "Done: ../lib/linux/zlib_native.so"
