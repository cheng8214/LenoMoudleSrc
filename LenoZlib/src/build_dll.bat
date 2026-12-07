@echo off
setlocal
REM Build zlib_native.dll (Windows x64, MinGW). ASCII only.
REM Output: ..\lib\win\zlib_native.dll

echo Building zlib_native.dll...

gcc -shared -O2 -Wall -Wextra -static-libgcc -o zlib_native.dll zlib_dll.c adler32.c crc32.c deflate.c inflate.c inffast.c inftrees.c trees.c zutil.c compress.c uncompr.c
if %ERRORLEVEL% neq 0 (
    echo [fail] zlib sources
    exit /b 1
)

if not exist ..\lib\win mkdir ..\lib\win
copy /Y zlib_native.dll ..\lib\win\zlib_native.dll >nul
del /q zlib_native.dll
echo Done: ..\lib\win\zlib_native.dll
