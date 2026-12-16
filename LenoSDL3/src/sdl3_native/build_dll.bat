@echo off
setlocal
REM Build sdl3_native.dll: CPU-side render helpers for LenoSDL3 (pure math, no SDL link). ASCII only.
REM Output: ..\..\lib\win\sdl3_native.dll  (LenoMoudleSrc\LenoSDL3\lib\win)
REM   -static-libgcc is REQUIRED (same as image_native): otherwise the DLL imports
REM   libgcc_s_seh-1.dll, which only exists on machines with MinGW installed.
gcc -shared -O2 -static-libgcc -o sdl3_native.dll sdl3_native.c -lm
if %ERRORLEVEL% neq 0 ( echo [fail] & exit /b 1 )
if not exist ..\..\lib\win mkdir ..\..\lib\win
copy /Y sdl3_native.dll ..\..\lib\win\sdl3_native.dll >nul
del /q sdl3_native.dll
echo Done: ..\..\lib\win\sdl3_native.dll
