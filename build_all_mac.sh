#!/usr/bin/env bash
# ============================================================================
# build_all_mac.sh —— 一键构建 LenoMoudleSrc 全部 macOS 原生动态库
#
# 默认产出 macOS 11.0+ Universal Binary (arm64 + x86_64)，Ad-hoc 签名，
# 零 Homebrew/本机路径依赖，并生成 SHA256SUMS.mac.txt 校验清单。
#
# 用法：
#   ./build_all_mac.sh                                  # 构建内置源码的 9 模块（若存在 LenoPlayer/src/ffmpeg-src 则自动一并构建）
#   ./build_all_mac.sh --with-player                    # 含 LenoPlayer（缺失 ffmpeg-src 时自动浅克隆 FFmpeg 8.0）
#   ./build_all_mac.sh --skip-player                    # 跳过 LenoPlayer
#   ARCHS="arm64" ./build_all_mac.sh                    # 仅构建 arm64
#   ./build_all_mac.sh --install-to ../LenoLang/build/leno_module
# ============================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
ARCHS="${ARCHS:-arm64 x86_64}"
MACOS_MIN="${MACOS_DEPLOYMENT_TARGET:-11.0}"
INSTALL_TO=""
WITH_PLAYER="auto"

while [ $# -gt 0 ]; do
    case "$1" in
        --install-to)
            INSTALL_TO="${2:?missing path for --install-to}"
            shift 2
            ;;
        --with-player)
            WITH_PLAYER="yes"
            shift
            ;;
        --skip-player)
            WITH_PLAYER="no"
            shift
            ;;
        -h|--help)
            sed -n '2,15p' "$0"
            exit 0
            ;;
        *)
            echo "Unknown argument: $1" >&2
            exit 1
            ;;
    esac
done

export ARCHS
export MACOS_DEPLOYMENT_TARGET="$MACOS_MIN"

echo "=== Building all Leno macOS native modules (ARCHS=$ARCHS, minOS=$MACOS_MIN) ==="
"$ROOT/LenoCrypto/src/build_dylib.sh"
"$ROOT/LenoHw/src/build_dylib.sh"
"$ROOT/LenoImage/src/build_dylib.sh"
"$ROOT/LenoMusic/src/build_dylib.sh"
"$ROOT/LenoQR/src/build_dylib.sh"
"$ROOT/LenoSqlite/src/build_dylib.sh"
"$ROOT/LenoZlib/src/build_dylib.sh"
"$ROOT/LenoSDL3/src/build_mac.sh"
"$ROOT/LenoWeb/src/build_mac.sh"

BUILD_PLAYER=0
if [ "$WITH_PLAYER" = "yes" ]; then
    BUILD_PLAYER=1
elif [ "$WITH_PLAYER" = "auto" ] && [ -f "$ROOT/LenoPlayer/src/ffmpeg-src/configure" ]; then
    BUILD_PLAYER=1
fi

ARTIFACTS=(
    "LenoCrypto/lib/mac/crypto_native.dylib"
    "LenoHw/lib/mac/libhwcore.dylib"
    "LenoImage/lib/mac/image_native.dylib"
    "LenoMusic/lib/mac/miniaudio.dylib"
    "LenoQR/lib/mac/quirc.dylib"
    "LenoSqlite/lib/mac/sqlite3.dylib"
    "LenoSDL3/lib/mac/SDL3.dylib"
    "LenoSDL3/lib/mac/SDL3_ttf.dylib"
    "LenoSDL3/lib/mac/sdl3_native.dylib"
    "LenoWeb/lib/mac/libcurl.dylib"
    "LenoZlib/lib/mac/zlib_native.dylib"
)

if [ "$BUILD_PLAYER" -eq 1 ]; then
    "$ROOT/LenoPlayer/src/build_dylib.sh"
    ARTIFACTS+=("LenoPlayer/lib/mac/player_core.dylib")
else
    echo "Skipping LenoPlayer (missing LenoPlayer/src/ffmpeg-src; pass --with-player to build)"
fi

echo
echo "=== Verification Summary ==="
SUM_FILE="$ROOT/SHA256SUMS.mac.txt"
: > "$SUM_FILE"
for rel in "${ARTIFACTS[@]}"; do
    f="$ROOT/$rel"
    [ -f "$f" ] || { echo "[x] Missing artifact: $rel" >&2; exit 1; }
    # 检查动态库依赖不得泄露 Homebrew / /usr/local
    bad_deps="$(otool -L "$f" | tail -n +2 | awk '{print $1}' | grep -E '^(/opt/homebrew|/usr/local|/Users/)' || true)"
    if [ -n "$bad_deps" ]; then
        echo "[x] Non-portable dependency in $rel: $bad_deps" >&2
        exit 1
    fi
    # 检查二进制中未残留构建机绝对源码路径
    if strings "$f" | grep -Fq "$ROOT"; then
        echo "[x] Build host path leaked into $rel" >&2
        exit 1
    fi
    (cd "$ROOT" && shasum -a 256 "$rel") >> "$SUM_FILE"
    printf "  OK  %-42s %9s B  [%s]\n" "$rel" "$(wc -c < "$f" | tr -d ' ')" "$(lipo -archs "$f")"
done

if [ -n "$INSTALL_TO" ]; then
    echo
    echo "=== Installing to $INSTALL_TO ==="
    for rel in "${ARTIFACTS[@]}"; do
        dst="$INSTALL_TO/$rel"
        mkdir -p "$(dirname "$dst")"
        cp -f "$ROOT/$rel" "$dst"
    done
    echo "Installed ${#ARTIFACTS[@]} dylibs into $INSTALL_TO"
fi

echo
echo "Checksums written to: $SUM_FILE"
