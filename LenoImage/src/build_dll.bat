@echo off
setlocal
REM Build image_native.dll: stb_image + gif_decode + libwebp(decode-only, static). ASCII only.
set SRC=image_native.c gif_decode.c
for /R libwebp\src\dec %%f in (*.c) do call set SRC=%%SRC%% %%f
for /R libwebp\src\dsp %%f in (*.c) do call set SRC=%%SRC%% %%f
for /R libwebp\src\utils %%f in (*.c) do call set SRC=%%SRC%% %%f
gcc -shared -O2 -o image_native.dll %SRC% -Ilibwebp -Ilibwebp/src -lm
if %ERRORLEVEL% neq 0 ( echo [fail] & exit /b 1 )
if not exist ..\lib\win mkdir ..\lib\win
copy /Y image_native.dll ..\lib\win\image_native.dll >nul
del /q image_native.dll
echo Done: ..\lib\win\image_native.dll
