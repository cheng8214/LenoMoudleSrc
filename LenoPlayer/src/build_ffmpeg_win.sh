#!/usr/bin/env bash
# 构建 LenoPlayer 用的 FFmpeg 8.0 静态库（LGPL，仅启用播放器需要的解封装/解码/协议）
#
# 环境：Git Bash + MinGW-w64 gcc（gcc 15.2 实测通过）。耗时约 3-4 分钟。
# 产出：src/ffmpeg/include/ 与 src/ffmpeg/lib/lib{avformat,avcodec,swscale,swresample,avutil}.a
# 这些 .a 会被 build_dll.bat 静态链接进 player_core.dll（单文件原生库，无运行期第三方依赖）。
#
# 说明：
#   · FFmpeg 源码在 src/ffmpeg-src/（release/8.0，从 gitee 镜像浅克隆；体积大，.gitignore 已忽略）
#   · 编码器（mpeg4/aac/flac/mjpeg/pcm）只为 tools/mkfixtures.c 生成测试夹具保留
#   · 启用 schannel 让 https 在 Windows 上不依赖 OpenSSL
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/ffmpeg-src"
PREFIX="$HERE/../_ffmpeg_install"
OUT="$HERE/ffmpeg"

if [ ! -d "$SRC" ]; then
  git clone --depth 1 -b release/8.0 https://gitee.com/mirrors/FFmpeg.git "$SRC"
fi

# configure 在 Git Bash 里需要 POSIX TMPDIR；没有 make 时用 mingw32-make 垫一层
SHIM="$(mktemp -d)"
printf '#!/bin/sh\nexec mingw32-make "$@"\n' > "$SHIM/make"
chmod +x "$SHIM/make"
export PATH="$SHIM:$PATH"
export TMPDIR=/tmp

cd "$SRC"
./configure \
  --prefix="$PREFIX" --target-os=mingw32 --arch=x86_64 \
  --disable-everything --disable-programs --disable-doc --disable-autodetect \
  --disable-x86asm --disable-avdevice \
  --enable-schannel --enable-swscale --enable-swresample \
  --enable-avfilter --enable-filter=atempo,abuffer,abuffersink \
  --enable-decoder=mp3,mp3float,flac,aac,opus,vorbis,alac,wavpack,pcm_s16le,pcm_s16be,pcm_u8,pcm_s24le,pcm_s32le,pcm_f32le,pcm_f64le,pcm_alaw,pcm_mulaw,h264,hevc,vp8,vp9,mjpeg,png,ac3,eac3,mpeg4,msmpeg4v3,movtext,subrip,srt,ass,ssa,webvtt,text \
  --enable-parser=h264,hevc,aac,flac,mpegaudio,vp8,vp9,mjpeg,png,mpeg4video \
  --enable-demuxer=mp3,flac,aac,wav,ogg,mov,matroska,avi,mpegts,hls \
  --enable-muxer=mov,mp4,matroska,flac,wav \
  --enable-protocol=file,http,https,tcp,tls,udp \
  --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,aac_adtstoasc \
  --enable-encoder=mpeg4,aac,mjpeg,flac,pcm_s16le,pcm_f32le,movtext,ass,subrip
make -j8
make install

mkdir -p "$OUT/lib" "$OUT/include"
cp "$PREFIX"/lib/*.a "$OUT/lib/"
cp -r "$PREFIX"/include/* "$OUT/include/"
echo "FFmpeg 静态库构建完成 → $OUT"
