#!/bin/sh
# Build sqlite3.so (Linux x64). Mirrors build_dll.bat.
# Output: ../lib/linux/sqlite3.so
# Source: SQLite 3.55.0 amalgamation (sqlite3.c), so no extra wrapper .c is needed.
set -e
cd "$(dirname "$0")"
mkdir -p ../lib/linux
gcc -shared -O2 -Wall -Wextra -fPIC -static-libgcc -DSQLITE_THREADSAFE=1 \
  -o ../lib/linux/sqlite3.so sqlite3.c -lpthread -ldl -lm
echo "Done: ../lib/linux/sqlite3.so"