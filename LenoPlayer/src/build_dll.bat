@echo off
rem 编译 LenoPlayer 原生内核 player_core.dll（静态链接 FFmpeg 8.0 + miniaudio）
rem 编译 LenoPlayer 发布版 player_core.dll（静态链接 FFmpeg 8.0 + miniaudio，-O2 -s 去调试符号 ≈11MB）
rem 前置：ffmpeg\include 与 ffmpeg\lib\lib*.a 已由 build_ffmpeg_win.sh 构建好
cd /d "%~dp0"
gcc -shared -O2 -s -Wall -Wno-unused-function -o player_core.dll player_core.c ^
  -Iffmpeg/include -I..\..\LenoMusic\src ^
  -Lffmpeg/lib -Wl,--start-group -lavfilter -lavformat -lavcodec -lswscale -lswresample -lavutil -Wl,--end-group ^
  -lws2_32 -lsecur32 -lncrypt -lcrypt32 -lbcrypt -lwinmm -lole32 -lksuser -lm ^
  -static-libgcc -DWINVER=0x0601 -D_WIN32_WINNT=0x0601
if %ERRORLEVEL% neq 0 (
    echo Build failed
    exit /b 1
)
if not exist ..\lib\win mkdir ..\lib\win
copy /Y player_core.dll ..\lib\win\player_core.dll >nul
if exist ..\..\..\Leno\build\leno_module\LenoPlayer\lib\win (
    copy /Y player_core.dll ..\..\..\Leno\build\leno_module\LenoPlayer\lib\win\player_core.dll >nul
)
echo Done: player_core.dll
