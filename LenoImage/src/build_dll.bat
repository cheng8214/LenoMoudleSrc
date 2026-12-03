@echo off
setlocal
REM Build image_native.dll (Windows x64, MinGW). ASCII only.
gcc -shared -O2 -Wall -o image_native.dll image_native.c -lm
if %ERRORLEVEL% neq 0 ( echo [fail] & exit /b 1 )
if not exist ..\lib\win mkdir ..\lib\win
copy /Y image_native.dll ..\lib\win\image_native.dll >nul
del /q image_native.dll
echo Done: ..\lib\win\image_native.dll
