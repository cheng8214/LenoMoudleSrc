@echo off
setlocal
REM Build sqlite3.dll (Windows x64, MinGW). ASCII only.
REM Output: ..\lib\win\sqlite3.dll
REM Source: SQLite 3.55.0 amalgamation (sqlite3.c), so no extra wrapper .c is needed.
REM Shell (shell.c) is the sqlite3 CLI and is NOT part of the shared library.

echo Building sqlite3.dll...

gcc -shared -O2 -Wall -Wextra -static-libgcc -DSQLITE_THREADSAFE=1 -o sqlite3.dll sqlite3.c -lm
if %ERRORLEVEL% neq 0 (
    echo [fail] sqlite3.c
    exit /b 1
)

if not exist ..\lib\win mkdir ..\lib\win
copy /Y sqlite3.dll ..\lib\win\sqlite3.dll >nul
del /q sqlite3.dll
echo Done: ..\lib\win\sqlite3.dll