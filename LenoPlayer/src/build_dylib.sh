#!/usr/bin/env bash
# ============================================================================
# LenoPlayer —— 在 macOS 上构建 player_core.dylib（FFmpeg 8.0 LGPL + miniaudio）
#
# 默认模式（FFMPEG_SOURCE=static）：
#   从 ./ffmpeg-src（release/8.0）按架构静态编译与 Win/Linux 相同组件集的 FFmpeg 8.0
#   （TLS 使用 macOS 系统 Security.framework Secure Transport，零 Homebrew / OpenSSL 依赖），
#   产出 macOS 11.0+ Universal Binary (arm64 + x86_64) 到 ../lib/mac/player_core.dylib。
#
# 本地快编模式（FFMPEG_SOURCE=pkg-config，仅用于本机单架构开发调试，不可跨机分发）：
#   FFMPEG_SOURCE=pkg-config ARCHS="$(uname -m)" ./build_dylib.sh
#
# 用法：
#   ./build_dylib.sh                       # 默认 universal (arm64 + x86_64) 静态发布版
#   ARCHS="arm64" ./build_dylib.sh         # 仅 Apple Silicon 静态发布版
#   CLEAN_FFMPEG=1 ./build_dylib.sh        # 强制重编 FFmpeg 静态库
# ============================================================================
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$HERE/../.." && pwd)"
ARCHS="${ARCHS:-arm64 x86_64}"
MACOS_MIN="${MACOS_DEPLOYMENT_TARGET:-11.0}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
OUT_DIR="${OUT_DIR:-$HERE/../lib/mac}"
FFMPEG_SOURCE="${FFMPEG_SOURCE:-static}"
FFMPEG_BRANCH="${FFMPEG_BRANCH:-release/8.0}"
FFMPEG_REPO="${FFMPEG_REPO:-https://github.com/FFmpeg/FFmpeg.git}"
FFMPEG_MIRROR="${FFMPEG_MIRROR:-https://gitee.com/mirrors/FFmpeg.git}"
CLEAN_FFMPEG="${CLEAN_FFMPEG:-0}"

SRC="$HERE/ffmpeg-src"
BUILDS="$HERE/build/mac"
MINIAUDIO_INC="$HERE/../../LenoMusic/src"
OUT="$OUT_DIR/player_core.dylib"

[ -f "$MINIAUDIO_INC/miniaudio.h" ] || {
    echo "[x] 找不到 $MINIAUDIO_INC/miniaudio.h" >&2
    exit 1
}

mkdir -p "$OUT_DIR"

if [ "$FFMPEG_SOURCE" = "pkg-config" ]; then
    command -v pkg-config >/dev/null 2>&1 || { echo "[x] FFMPEG_SOURCE=pkg-config 需要 pkg-config" >&2; exit 1; }
    HOST_ARCH="$(uname -m)"
    case "$ARCHS" in
        *" "*)
            echo "[!] pkg-config 模式仅支持本机单架构，自动收敛为 ARCHS=$HOST_ARCH" >&2
            ARCHS="$HOST_ARCH"
            ;;
    esac
    FF_CFLAGS="$(pkg-config --cflags libavfilter libavformat libavcodec libswscale libswresample libavutil)"
    FF_LIBS="$(pkg-config --libs libavfilter libavformat libavcodec libswscale libswresample libavutil)"
    # shellcheck disable=SC2086
    clang -dynamiclib -O2 -g0 -Wall -Wno-unused-function \
        -arch "$ARCHS" \
        -mmacosx-version-min="$MACOS_MIN" \
        -ffile-prefix-map="$REPO_ROOT=." \
        -fmacro-prefix-map="$REPO_ROOT=." \
        -fvisibility=hidden \
        $FF_CFLAGS -I"$MINIAUDIO_INC" \
        -Wl,-install_name,@loader_path/player_core.dylib \
        -Wl,-exported_symbol,_lp_* \
        -Wl,-dead_strip \
        -o "$OUT" \
        "$HERE/player_core.c" \
        $FF_LIBS \
        -framework CoreAudio -framework AudioToolbox -framework CoreFoundation \
        -lm -lpthread
    strip -x "$OUT"
    codesign --force --sign - "$OUT" >/dev/null 2>&1 || true
    echo "Done (pkg-config dev build): $OUT ($(lipo -archs "$OUT"))"
    exit 0
fi

if [ "$FFMPEG_SOURCE" != "static" ]; then
    echo "[x] 未知 FFMPEG_SOURCE=$FFMPEG_SOURCE（可选 static / pkg-config）" >&2
    exit 1
fi

if [ ! -f "$SRC/configure" ]; then
    echo "未找到 $SRC/configure，浅克隆 FFmpeg $FFMPEG_BRANCH ..."
    if ! git clone --depth 1 -b "$FFMPEG_BRANCH" "$FFMPEG_REPO" "$SRC"; then
        echo "主源克隆失败，尝试镜像 $FFMPEG_MIRROR ..." >&2
        rm -rf "$SRC"
        git clone --depth 1 -b "$FFMPEG_BRANCH" "$FFMPEG_MIRROR" "$SRC"
    fi
fi

# 兼容 Windows 检出 CRLF
if head -1 "$SRC/configure" | grep -q $'\r'; then
    (cd "$SRC" && grep -rlI $'\r' . | xargs sed -i '' 's/\r$//')
fi

HOST_ARCH="$(uname -m)"
mkdir -p "$BUILDS"

echo "=== LenoPlayer macOS build (static FFmpeg + Secure Transport) ==="
echo "  archs  : $ARCHS"
echo "  min OS : $MACOS_MIN"
echo "  jobs   : $JOBS"
echo

SLICES=()
for ABI in $ARCHS; do
    SLICE_DIR="$BUILDS/$ABI"
    FF_BUILD="$SLICE_DIR/ffmpeg-build"
    FF_STAGE="$SLICE_DIR/stage"
    FF_INC="$FF_STAGE/usr/local/include"
    FF_LIB="$FF_STAGE/usr/local/lib"
    SLICE_OUT="$SLICE_DIR/player_core.dylib"

    if [ "$CLEAN_FFMPEG" = "1" ]; then
        rm -rf "$FF_BUILD" "$FF_STAGE"
    fi

    if [ ! -f "$FF_LIB/libavformat.a" ] || [ ! -f "$FF_LIB/libavcodec.a" ] \
        || [ ! -f "$FF_LIB/libavfilter.a" ] || [ ! -f "$FF_LIB/libswscale.a" ] \
        || [ ! -f "$FF_LIB/libswresample.a" ] || [ ! -f "$FF_LIB/libavutil.a" ]; then
        echo "[$ABI 1/2] Building FFmpeg static libraries ..."
        mkdir -p "$FF_BUILD" "$FF_STAGE"

        CROSS_FLAGS=()
        if [ "$ABI" != "$HOST_ARCH" ]; then
            CROSS_FLAGS+=(--enable-cross-compile)
        fi

        # 使用相对路径调用 configure + 固定 --prefix=/usr/local 配合 DESTDIR 安装，
        # 并经本地 wrapper 注入 -ffile-prefix-map，避免构建机绝对路径写入 avutil_configuration() 或 __FILE__。
        CC_WRAP="$FF_BUILD/cc-wrapper.sh"
        CXX_WRAP="$FF_BUILD/cxx-wrapper.sh"
        cat > "$CC_WRAP" <<EOF
#!/bin/sh
exec clang -arch "$ABI" -ffile-prefix-map="$REPO_ROOT=." -fmacro-prefix-map="$REPO_ROOT=." "\$@"
EOF
        cat > "$CXX_WRAP" <<EOF
#!/bin/sh
exec clang++ -arch "$ABI" -ffile-prefix-map="$REPO_ROOT=." -fmacro-prefix-map="$REPO_ROOT=." "\$@"
EOF
        chmod +x "$CC_WRAP" "$CXX_WRAP"

        (
            cd "$FF_BUILD"
            ../../../../ffmpeg-src/configure \
                --prefix=/usr/local \
                --target-os=darwin \
                --arch="$ABI" \
                "${CROSS_FLAGS[@]}" \
                --cc=./cc-wrapper.sh \
                --cxx=./cxx-wrapper.sh \
                --ld=./cc-wrapper.sh \
                --ar=ar \
                --ranlib=ranlib \
                --strip=strip \
                --extra-cflags="-arch $ABI -mmacosx-version-min=$MACOS_MIN -O2 -g0" \
                --extra-ldflags="-arch $ABI -mmacosx-version-min=$MACOS_MIN" \
                --disable-everything --disable-programs --disable-doc --disable-autodetect \
                --disable-x86asm --disable-avdevice --disable-debug \
                --disable-shared --enable-static --enable-pic \
                --enable-zlib --enable-securetransport \
                --enable-swscale --enable-swresample \
                --enable-avfilter --enable-filter=atempo,abuffer,abuffersink \
                --enable-decoder=mp3,mp3float,flac,aac,opus,vorbis,alac,wavpack,pcm_s16le,pcm_s16be,pcm_u8,pcm_s24le,pcm_s32le,pcm_f32le,pcm_f64le,pcm_alaw,pcm_mulaw,h264,hevc,vp8,vp9,mjpeg,png,ac3,eac3,mpeg4,msmpeg4v3,movtext,subrip,srt,ass,ssa,webvtt,text \
                --enable-parser=h264,hevc,aac,flac,mpegaudio,vp8,vp9,mjpeg,png,mpeg4video \
                --enable-demuxer=mp3,flac,aac,wav,ogg,mov,matroska,avi,mpegts,hls \
                --enable-muxer=mov,mp4,matroska,flac,wav \
                --enable-protocol=file,http,https,tcp,tls,udp \
                --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,aac_adtstoasc \
                --enable-encoder=mpeg4,aac,mjpeg,flac,pcm_s16le,pcm_f32le,movtext,ass,subrip \
                > "$SLICE_DIR/ffmpeg_configure.log" 2>&1 \
                || { echo "[x] FFmpeg ($ABI) configure 失败" >&2; tail -30 "$SLICE_DIR/ffmpeg_configure.log" >&2; exit 1; }

            make -j"$JOBS" > "$SLICE_DIR/ffmpeg_build.log" 2>&1 \
                || { echo "[x] FFmpeg ($ABI) make 失败" >&2; tail -30 "$SLICE_DIR/ffmpeg_build.log" >&2; exit 1; }
            make install DESTDIR="$FF_STAGE" > "$SLICE_DIR/ffmpeg_install.log" 2>&1 \
                || { echo "[x] FFmpeg ($ABI) install 失败" >&2; tail -30 "$SLICE_DIR/ffmpeg_install.log" >&2; exit 1; }
        )
    else
        echo "[$ABI 1/2] Reusing cached FFmpeg static libraries in $FF_LIB"
    fi

    echo "[$ABI 2/2] Linking player_core.dylib ..."
    clang -dynamiclib -O2 -g0 -Wall -Wno-unused-function \
        -arch "$ABI" \
        -mmacosx-version-min="$MACOS_MIN" \
        -ffile-prefix-map="$REPO_ROOT=." \
        -fmacro-prefix-map="$REPO_ROOT=." \
        -fvisibility=hidden \
        -I"$FF_INC" -I"$MINIAUDIO_INC" \
        -Wl,-install_name,@loader_path/player_core.dylib \
        -Wl,-exported_symbol,_lp_* \
        -Wl,-dead_strip \
        -o "$SLICE_OUT" \
        "$HERE/player_core.c" \
        "$FF_LIB/libavfilter.a" \
        "$FF_LIB/libavformat.a" \
        "$FF_LIB/libavcodec.a" \
        "$FF_LIB/libswscale.a" \
        "$FF_LIB/libswresample.a" \
        "$FF_LIB/libavutil.a" \
        -framework CoreAudio -framework AudioToolbox \
        -framework CoreFoundation -framework Security \
        -lz -lm -lpthread

    SLICES+=("$SLICE_OUT")
done

if [ "${#SLICES[@]}" -eq 1 ]; then
    cp -f "${SLICES[0]}" "$OUT"
else
    lipo -create "${SLICES[@]}" -output "$OUT"
fi

chmod 755 "$OUT"
install_name_tool -id "@loader_path/player_core.dylib" "$OUT"
strip -x "$OUT"
codesign --force --sign - "$OUT" >/dev/null 2>&1 || true

printf "  + %-18s %9s bytes  [%s]\n" "player_core.dylib" "$(wc -c < "$OUT" | tr -d ' ')" "$(lipo -archs "$OUT")"
