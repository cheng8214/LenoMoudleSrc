#!/bin/sh
# Build crypto_native.so (Linux). Output: ../lib/linux/crypto_native.so
# Consumer: LenoCrypto/lib/crypto_fast.leno loads it via ffi.load("linux/crypto_native.so")
set -e
cd "$(dirname "$0")"
mkdir -p ../lib/linux
gcc -shared -O2 -Wall -Wextra -fPIC -static-libgcc -o ../lib/linux/crypto_native.so crypto_native.c
echo "Done: ../lib/linux/crypto_native.so"
