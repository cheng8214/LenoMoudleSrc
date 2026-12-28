#!/usr/bin/env bash
# ============================================================================
# LenoSDL3 —— 在 macOS 上从随仓源码构建 SDL3.dylib + SDL3_ttf.dylib + sdl3_native.dylib
#
# 产物（默认 universal arm64 + x86_64）：
#   ../lib/mac/SDL3.dylib
#   ../lib/mac/SDL3_ttf.dylib      (vendored freetype + harfbuzz，零外部依赖，仅链 @loader_path/SDL3.dylib)
#   ../lib/mac/sdl3_native.dylib
#
# 用法：
#   ./build_mac.sh                  # 默认 universal (arm64 + x86_64)
#   ARCHS="arm64" ./build_mac.sh    # 仅 Apple Silicon
# ============================================================================
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ARCHS="${ARCHS:-arm64 x86_64}"
MACOS_MIN="${MACOS_DEPLOYMENT_TARGET:-11.0}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
OUT_DIR="${OUT_DIR:-$HERE/../lib/mac}"

CMAKE_BIN="${CMAKE:-$(command -v cmake || true)}"
[ -x "$CMAKE_BIN" ] || { echo "[x] 找不到 cmake（可 brew install cmake）" >&2; exit 1; }

GEN_ARGS=()
if command -v ninja >/dev/null 2>&1; then
    GEN_ARGS=(-G Ninja)
    BUILD_CMD=(ninja -j "$JOBS")
else
    GEN_ARGS=(-G "Unix Makefiles")
    BUILD_CMD=(make -j "$JOBS")
fi

# CMake 架构分号列表，如 "arm64;x86_64"
CMAKE_ARCHS="$(printf '%s' "$ARCHS" | tr ' ' ';')"
BUILDS="$HERE/build/mac"
mkdir -p "$BUILDS" "$OUT_DIR"

COMMON_CFLAGS="-O2 -DNDEBUG -g0 -ffile-prefix-map=$HERE=."
# 忽略 Homebrew / /usr/local，确保产物只依赖 Apple 系统框架与内置 vendored 源码
IGNORE_PREFIXES="/opt/homebrew;/usr/local"

echo "=== LenoSDL3 macOS build ==="
echo "  archs  : $ARCHS"
echo "  min OS : $MACOS_MIN"
echo "  cmake  : $CMAKE_BIN"
echo

# --- 1) SDL3 ----------------------------------------------------------------
echo "[1/3] Building SDL3.dylib ..."
"$CMAKE_BIN" -S "$HERE/sdl3" -B "$BUILDS/sdl3" "${GEN_ARGS[@]}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES="$CMAKE_ARCHS" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOS_MIN" \
    -DCMAKE_IGNORE_PREFIX_PATH="$IGNORE_PREFIXES" \
    -DCMAKE_C_FLAGS_RELEASE="$COMMON_CFLAGS" \
    -DCMAKE_OBJC_FLAGS_RELEASE="$COMMON_CFLAGS" \
    -DSDL_SHARED=ON -DSDL_STATIC=OFF \
    -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_INSTALL=OFF \
    -DSDL_INSTALL_CMAKEDIR_ROOT="$BUILDS/sdl3" \
    > "$BUILDS/sdl3_configure.log" 2>&1 \
    || { echo "[x] SDL3 configure 失败" >&2; tail -30 "$BUILDS/sdl3_configure.log" >&2; exit 1; }

"${BUILD_CMD[@]}" -C "$BUILDS/sdl3" > "$BUILDS/sdl3_build.log" 2>&1 \
    || { echo "[x] SDL3 build 失败" >&2; tail -30 "$BUILDS/sdl3_build.log" >&2; exit 1; }

SDL3_REAL="$(find "$BUILDS/sdl3" -maxdepth 2 -type f -name 'libSDL3*.dylib' ! -name '*.dSYM' | head -1)"
[ -f "$SDL3_REAL" ] || { echo "[x] 未找到 libSDL3*.dylib" >&2; exit 1; }

# --- 2) SDL3_ttf (vendored freetype + harfbuzz) -----------------------------
echo "[2/3] Building SDL3_ttf.dylib (vendored freetype + harfbuzz) ..."
"$CMAKE_BIN" -S "$HERE/sdl3_ttf" -B "$BUILDS/sdl3_ttf" "${GEN_ARGS[@]}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES="$CMAKE_ARCHS" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOS_MIN" \
    -DCMAKE_IGNORE_PREFIX_PATH="$IGNORE_PREFIXES" \
    -DCMAKE_C_FLAGS_RELEASE="$COMMON_CFLAGS" \
    -DCMAKE_CXX_FLAGS_RELEASE="$COMMON_CFLAGS" \
    -DBUILD_SHARED_LIBS=ON \
    -DSDLTTF_VENDORED=ON -DSDLTTF_PLUTOSVG=OFF -DSDLTTF_SAMPLES=OFF \
    -DSDLTTF_HARFBUZZ=ON \
    -DSDL3_DIR="$BUILDS/sdl3" -DCMAKE_PREFIX_PATH="$BUILDS/sdl3" \
    > "$BUILDS/sdl3_ttf_configure.log" 2>&1 \
    || { echo "[x] SDL3_ttf configure 失败" >&2; tail -30 "$BUILDS/sdl3_ttf_configure.log" >&2; exit 1; }

"${BUILD_CMD[@]}" -C "$BUILDS/sdl3_ttf" > "$BUILDS/sdl3_ttf_build.log" 2>&1 \
    || { echo "[x] SDL3_ttf build 失败" >&2; tail -30 "$BUILDS/sdl3_ttf_build.log" >&2; exit 1; }

TTF_REAL="$(find "$BUILDS/sdl3_ttf" -maxdepth 2 -type f -name 'libSDL3_ttf*.dylib' ! -name '*.dSYM' | head -1)"
[ -f "$TTF_REAL" ] || { echo "[x] 未找到 libSDL3_ttf*.dylib" >&2; exit 1; }

# 安装到 OUT_DIR 并修整 install_name + 指向 @loader_path/SDL3.dylib
cp -f "$SDL3_REAL" "$OUT_DIR/SDL3.dylib"
chmod 755 "$OUT_DIR/SDL3.dylib"
install_name_tool -id "@loader_path/SDL3.dylib" "$OUT_DIR/SDL3.dylib"
strip -x "$OUT_DIR/SDL3.dylib"
codesign --force --sign - "$OUT_DIR/SDL3.dylib" >/dev/null 2>&1 || true

cp -f "$TTF_REAL" "$OUT_DIR/SDL3_ttf.dylib"
chmod 755 "$OUT_DIR/SDL3_ttf.dylib"
install_name_tool -id "@loader_path/SDL3_ttf.dylib" "$OUT_DIR/SDL3_ttf.dylib"
while IFS= read -r dep; do
    case "$dep" in
        *libSDL3*)
            install_name_tool -change "$dep" "@loader_path/SDL3.dylib" "$OUT_DIR/SDL3_ttf.dylib"
            ;;
    esac
done < <(otool -L "$OUT_DIR/SDL3_ttf.dylib" | tail -n +2 | awk '{print $1}')
strip -x "$OUT_DIR/SDL3_ttf.dylib"
codesign --force --sign - "$OUT_DIR/SDL3_ttf.dylib" >/dev/null 2>&1 || true

# --- 3) sdl3_native.dylib ---------------------------------------------------
echo "[3/3] Building sdl3_native.dylib ..."
ARCHS="$ARCHS" MACOS_DEPLOYMENT_TARGET="$MACOS_MIN" OUT_DIR="$OUT_DIR" \
    "$HERE/sdl3_native/build_dylib.sh"

for f in SDL3.dylib SDL3_ttf.dylib sdl3_native.dylib; do
    printf "  + %-18s %9s bytes  [%s]\n" "$f" "$(wc -c < "$OUT_DIR/$f" | tr -d ' ')" "$(lipo -archs "$OUT_DIR/$f")"
done
