@echo off
setlocal
REM Build crypto_native.dll (Windows x64, MinGW). ASCII only.
REM Output: ..\lib\win\crypto_native.dll
REM Consumer: lib\crypto_fast.leno loads it via ffi.load("win/crypto_native.dll")

echo Building crypto_native.dll...

gcc -shared -O2 -Wall -Wextra -static-libgcc -o crypto_native.dll crypto_native.c -lbcrypt
if %ERRORLEVEL% neq 0 (
    echo [fail] crypto_native.c
    exit /b 1
)

if not exist ..\lib\win mkdir ..\lib\win
copy /Y crypto_native.dll ..\lib\win\crypto_native.dll >nul
del /q crypto_native.dll
echo Done: ..\lib\win\crypto_native.dll
