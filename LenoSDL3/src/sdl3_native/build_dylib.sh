#!/usr/bin/env bash
# Build sdl3_native.dylib: CPU-side render helpers for LenoSDL3 (pure math, no SDL link).
# Output: ../../lib/mac/sdl3_native.dylib
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

ARCHS="${ARCHS:-arm64 x86_64}"
MACOS_MIN="${MACOS_DEPLOYMENT_TARGET:-11.0}"
OUT_DIR="${OUT_DIR:-../../lib/mac}"
OUT="$OUT_DIR/sdl3_native.dylib"

ARCH_FLAGS=()
for a in $ARCHS; do ARCH_FLAGS+=(-arch "$a"); done

mkdir -p "$OUT_DIR"
# macOS 专用源文件（其它平台不编、也不进 build_dll.bat / build_so.sh）：
#   hidpi_titlebar.c        —— HiDPI backingScaleFactor / 原生标题栏 / 缩放（含 arm64 objc_msgSend 结构体返回）
#   callback_wx_workarounds.c —— ARM64 回调跳板规避：NSOpenPanel 取目录 + curl 收包（避 W^X 限制）
#   curl_variadic_wrappers.c  —— ARM64 变参 libcurl 固定签名包装（与 LenoWeb 共用同一 libcurl 实例）
# 这三份原来放在 LenoLang 仓 build/leno_module/*/native/macos/（2027-01-03 挪回模块源仓库）✓
clang -dynamiclib -O2 -g0 \
    "${ARCH_FLAGS[@]}" \
    -mmacosx-version-min="$MACOS_MIN" \
    -ffile-prefix-map="$HERE=." \
    -Wl,-install_name,@loader_path/sdl3_native.dylib \
    -o "$OUT" \
    sdl3_native.c hidpi_titlebar.c callback_wx_workarounds.c curl_variadic_wrappers.c -lm

strip -x "$OUT"
codesign --force --sign - "$OUT" >/dev/null 2>&1 || true
echo "Done: $OUT ($(lipo -archs "$OUT"))"
