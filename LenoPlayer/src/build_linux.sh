#!/usr/bin/env bash
# 构建 LenoPlayer Linux 发布版 player_core.so（FFmpeg 8.0 LGPL 静态库 + openssl + miniaudio）
#
# 前置：
#   · FFmpeg release/8.0 源码放到 ./ffmpeg-src（git clone --depth 1 -b release/8.0 https://gitee.com/mirrors/FFmpeg.git）
#   · openssl 开发头：sudo apt install libssl-dev
#     （无 root 时可 apt-get download libssl-dev && dpkg-deb -x libssl-dev_*.deb ~/deps/libssl，本脚本会自动识别）
#   · miniaudio.h 取自 ../../LenoMusic/src/miniaudio.h
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"
SRC="$HERE/ffmpeg-src"
OUT="$HERE/ffmpeg"
PREFIX="$HERE/../_ffmpeg_install"

if [ ! -f "$SRC/configure" ]; then
  echo "缺 FFmpeg 源码：先把 release/8.0 放到 $SRC" >&2
  exit 1
fi
# Windows 检出是 CRLF，configure 会报 /bin/bash^M 坏的解释器
if head -1 "$SRC/configure" | grep -q $'\r'; then
  (cd "$SRC" && grep -rlI $'\r' . | xargs -r sed -i 's/\r$//')
fi

SSL_INC=""
SSL_LIB=""
if [ -f /usr/include/openssl/ssl.h ]; then
  : # 系统已装 libssl-dev
elif [ -f "$HOME/deps/libssl/usr/include/openssl/ssl.h" ]; then
  SSL_INC="-I$HOME/deps/libssl/usr/include -I$HOME/deps/libssl/usr/include/x86_64-linux-gnu"
  SSL_LIB="-L$HOME/deps/libssl/usr/lib/x86_64-linux-gnu"
  export PKG_CONFIG_PATH="$HOME/deps/libssl/usr/lib/x86_64-linux-gnu/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
else
  echo "需要 openssl 开发头（libssl-dev）才能启用 HTTPS 流" >&2
  exit 1
fi
export CFLAGS="$SSL_INC $CFLAGS"
export LDFLAGS="$SSL_LIB $LDFLAGS"

cd "$SRC"
bash configure --prefix="$PREFIX" --enable-pic \
  --disable-everything --disable-programs --disable-doc --disable-autodetect \
  --disable-x86asm --disable-avdevice --enable-openssl \
  --enable-swscale --enable-swresample \
  --enable-avfilter --enable-filter=atempo,abuffer,abuffersink \
  --enable-decoder=mp3,mp3float,flac,aac,opus,vorbis,alac,wavpack,pcm_s16le,pcm_s16be,pcm_u8,pcm_s24le,pcm_s32le,pcm_f32le,pcm_f64le,pcm_alaw,pcm_mulaw,h264,hevc,vp8,vp9,mjpeg,png,ac3,eac3,mpeg4,msmpeg4v3,movtext,subrip,srt,ass,ssa,webvtt,text \
  --enable-parser=h264,hevc,aac,flac,mpegaudio,vp8,vp9,mjpeg,png,mpeg4video \
  --enable-demuxer=mp3,flac,aac,wav,ogg,mov,matroska,avi,mpegts,hls \
  --enable-muxer=mov,mp4,matroska,flac,wav \
  --enable-protocol=file,http,https,tcp,tls,udp \
  --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,aac_adtstoasc \
  --enable-encoder=mpeg4,aac,mjpeg,flac,pcm_s16le,pcm_f32le,movtext,ass,subrip
make -j"$(nproc)"
make install
mkdir -p "$OUT/lib" "$OUT/include"
cp "$PREFIX"/lib/*.a "$OUT/lib/"
cp -r "$PREFIX"/include/* "$OUT/include/"

cd "$HERE"
# ★ -Wl,-Bsymbolic 实测必需：FFmpeg 静态库里的 ff_h264_cabac_tables 引用是 R_X86_64_PC32，
#   做成 .so 时若允许符号被抢占会报「relocation ... can not be used when making a shared object」；
#   -Bsymbolic 让 DSO 内部引用绑定本地定义即可链接 ✓
gcc -shared -fPIC -O2 -s -Wl,-Bsymbolic -Wall -Wno-unused-function -o player_core.so player_core.c \
  -I"$OUT/include" -I../../LenoMusic/src \
  -L"$OUT/lib" $SSL_LIB \
  -Wl,--start-group -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil -Wl,--end-group \
  -lssl -lcrypto -lm -lpthread -ldl

mkdir -p ../lib/linux
cp player_core.so ../lib/linux/player_core.so
if [ -d ../../../Leno/build/leno_module/LenoPlayer/lib/linux ]; then
  cp player_core.so ../../../Leno/build/leno_module/LenoPlayer/lib/linux/player_core.so
fi
echo "Done: player_core.so (release)"
