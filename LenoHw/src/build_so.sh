#!/bin/sh
# build_so.sh -- build libhwcore.so for Linux -> ../lib/linux/libhwcore.so
#
# Linux 侧只需 hw_posix.c（/sys、/proc、sysctl 后端），不需要任何内核驱动；
# 但读 MSR / /dev/port 这类通道需要 root，且部分能力尚未实现（见 README）。
#
# 用法（在 src/ 目录下）：
#     ./build_so.sh
set -e

cd "$(dirname "$0")"
mkdir -p ../lib/linux

echo "Building libhwcore.so ..."
gcc -O2 -fPIC -shared -Wall -Wextra -static-libgcc \
    -DHWCORE_EXPORTS \
    -o ../lib/linux/libhwcore.so \
    hw_posix.c \
    -I. -lm

echo "[ok] ../lib/linux/libhwcore.so"
ls -l ../lib/linux/libhwcore.so