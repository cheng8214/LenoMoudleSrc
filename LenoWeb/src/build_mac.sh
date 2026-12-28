#!/usr/bin/env bash
# ============================================================================
# LenoWeb —— 在 macOS 上从随仓源码构建 libcurl.dylib（静态链入 mbedTLS 3.6）
#
# 产物（默认 universal arm64 + x86_64）：
#   ../lib/mac/libcurl.dylib
#
# 说明：
#   - 静态链入 mbedTLS 3.6，保持与 Windows / Linux / Android 一致的 TLS 后端；
#   - 默认 CA 证书指向 macOS 系统自带的 /etc/ssl/cert.pem，开箱支持 HTTPS；
#   - 忽略 Homebrew / /usr/local，零第三方动态库依赖。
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
command -v perl >/dev/null 2>&1 || { echo "[x] 找不到 perl（mbedTLS GEN_FILES 必需）" >&2; exit 1; }

GEN_ARGS=()
if command -v ninja >/dev/null 2>&1; then
    GEN_ARGS=(-G Ninja)
    BUILD_CMD=(ninja -j "$JOBS")
else
    GEN_ARGS=(-G "Unix Makefiles")
    BUILD_CMD=(make -j "$JOBS")
fi

# 寻找带 jsonschema + jinja2 的 Python 解释器（供 mbedTLS 生成 PSA 包装层）
PY_EXE="${PYTHON3:-}"
if [ -n "$PY_EXE" ]; then
    "$PY_EXE" -c "import jsonschema, jinja2" >/dev/null 2>&1 \
        || { echo "[x] PYTHON3=$PY_EXE 缺少 jsonschema / jinja2" >&2; exit 1; }
else
    for cand in python3 python; do
        if command -v "$cand" >/dev/null 2>&1 && "$cand" -c "import jsonschema, jinja2" >/dev/null 2>&1; then
            PY_EXE="$("$cand" -c 'import sys; print(sys.executable)')"
            break
        fi
    done
fi
TMP_VENV=""
if [ -z "$PY_EXE" ]; then
    if command -v uv >/dev/null 2>&1; then
        TMP_VENV="$(mktemp -d "${TMPDIR:-/tmp}/lenoweb-py.XXXXXX")"
        trap 'rm -rf "$TMP_VENV"' EXIT
        uv venv -q "$TMP_VENV" >/dev/null 2>&1
        uv pip install -q --python "$TMP_VENV/bin/python" jsonschema jinja2 >/dev/null 2>&1
        PY_EXE="$TMP_VENV/bin/python"
    else
        echo "[x] 缺少带 jsonschema 和 jinja2 的 python3（请 pip install jsonschema jinja2 或安装 uv）" >&2
        exit 1
    fi
fi

CMAKE_ARCHS="$(printf '%s' "$ARCHS" | tr ' ' ';')"
BUILDS="$HERE/build/mac"
mkdir -p "$BUILDS" "$OUT_DIR"

COMMON_CFLAGS="-O2 -DNDEBUG -g0 -ffile-prefix-map=$HERE=. -fmacro-prefix-map=$HERE=."
IGNORE_PREFIXES="/opt/homebrew;/usr/local"

echo "=== LenoWeb macOS build ==="
echo "  archs  : $ARCHS"
echo "  min OS : $MACOS_MIN"
echo "  cmake  : $CMAKE_BIN"
echo "  python : $PY_EXE"
echo

# 注意：universal 构建 curl 时 sizeof(long)/size_t 等探测在单次 cmake 里若遇跨架构差异，
# 按单架构分别编再 lipo 合并最稳妥（且每个架构的 curl/mbedtls 头文件配置 100% 精确）。
SLICES=()
for ABI in $ARCHS; do
    SLICE_DIR="$BUILDS/$ABI"
    mkdir -p "$SLICE_DIR/mbedtls" "$SLICE_DIR/curl"

    echo "[$ABI 1/2] mbedTLS (static) ..."
    "$CMAKE_BIN" -S "$HERE/mbedtls" -B "$SLICE_DIR/mbedtls" "${GEN_ARGS[@]}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES="$ABI" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOS_MIN" \
        -DCMAKE_IGNORE_PREFIX_PATH="$IGNORE_PREFIXES" \
        -DCMAKE_C_FLAGS="$COMMON_CFLAGS" \
        -DCMAKE_C_FLAGS_RELEASE="$COMMON_CFLAGS" \
        -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DMBEDTLS_FATAL_WARNINGS=OFF \
        -DUSE_SHARED_MBEDTLS_LIBRARY=OFF -DUSE_STATIC_MBEDTLS_LIBRARY=ON \
        -DGEN_FILES=ON \
        -DPython3_EXECUTABLE="$PY_EXE" \
        > "$SLICE_DIR/mbedtls_configure.log" 2>&1 \
        || { echo "[x] mbedtls ($ABI) configure 失败" >&2; tail -25 "$SLICE_DIR/mbedtls_configure.log" >&2; exit 1; }

    "${BUILD_CMD[@]}" -C "$SLICE_DIR/mbedtls" > "$SLICE_DIR/mbedtls_build.log" 2>&1 \
        || { echo "[x] mbedtls ($ABI) build 失败" >&2; tail -25 "$SLICE_DIR/mbedtls_build.log" >&2; exit 1; }

    MBEDLIB="$SLICE_DIR/mbedtls/library"

    echo "[$ABI 2/2] curl (shared + static mbedTLS) ..."
    "$CMAKE_BIN" -S "$HERE/curl" -B "$SLICE_DIR/curl" "${GEN_ARGS[@]}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES="$ABI" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOS_MIN" \
        -DCMAKE_IGNORE_PREFIX_PATH="$IGNORE_PREFIXES" \
        -DCMAKE_C_FLAGS="$COMMON_CFLAGS" \
        -DCMAKE_C_FLAGS_RELEASE="$COMMON_CFLAGS" \
        -DBUILD_SHARED_LIBS=ON -DBUILD_CURL_EXE=OFF -DBUILD_EXAMPLES=OFF \
        -DBUILD_TESTING=OFF -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF \
        -DENABLE_CURL_MANUAL=OFF -DUSE_MANUAL=OFF \
        -DCURL_USE_MBEDTLS=ON -DCURL_USE_OPENSSL=OFF -DCURL_USE_SECTRANSP=OFF \
        -DMBEDTLS_INCLUDE_DIR="$HERE/mbedtls/include" \
        -DMBEDTLS_LIBRARY="$MBEDLIB/libmbedtls.a" \
        -DMBEDX509_LIBRARY="$MBEDLIB/libmbedx509.a" \
        -DMBEDCRYPTO_LIBRARY="$MBEDLIB/libmbedcrypto.a" \
        -DCURL_CA_BUNDLE=/etc/ssl/cert.pem -DCURL_CA_PATH=none \
        -DCURL_USE_LIBPSL=OFF -DUSE_NGHTTP2=OFF -DCURL_USE_LIBSSH2=OFF \
        -DCURL_USE_LIBIDN2=OFF -DUSE_LIBIDN2=OFF -DUSE_APPLE_IDN=OFF \
        -DCURL_ZLIB=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF \
        -DCURL_DISABLE_LDAP=ON -DCURL_DISABLE_LDAPS=ON \
        -DCURL_DISABLE_SMB=ON -DCURL_DISABLE_TELNET=ON -DCURL_DISABLE_GOPHER=ON \
        -DENABLE_THREADED_RESOLVER=ON \
        > "$SLICE_DIR/curl_configure.log" 2>&1 \
        || { echo "[x] curl ($ABI) configure 失败" >&2; tail -25 "$SLICE_DIR/curl_configure.log" >&2; exit 1; }

    "${BUILD_CMD[@]}" -C "$SLICE_DIR/curl" > "$SLICE_DIR/curl_build.log" 2>&1 \
        || { echo "[x] curl ($ABI) build 失败" >&2; tail -25 "$SLICE_DIR/curl_build.log" >&2; exit 1; }

    SLICE_DYLIB="$(find "$SLICE_DIR/curl/lib" -maxdepth 1 -type f -name 'libcurl*.dylib' | head -1)"
    [ -f "$SLICE_DYLIB" ] || { echo "[x] 未找到 $ABI libcurl.dylib" >&2; exit 1; }
    SLICES+=("$SLICE_DYLIB")
done

OUT="$OUT_DIR/libcurl.dylib"
if [ "${#SLICES[@]}" -eq 1 ]; then
    cp -f "${SLICES[0]}" "$OUT"
else
    lipo -create "${SLICES[@]}" -output "$OUT"
fi
chmod 755 "$OUT"
install_name_tool -id "@loader_path/libcurl.dylib" "$OUT"
strip -x "$OUT"
codesign --force --sign - "$OUT" >/dev/null 2>&1 || true

printf "  + %-18s %9s bytes  [%s]\n" "libcurl.dylib" "$(wc -c < "$OUT" | tr -d ' ')" "$(lipo -archs "$OUT")"
