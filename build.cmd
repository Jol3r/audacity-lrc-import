@echo off
rem ============================================================
rem  编译 LRC 歌词导入扩展的原生辅助 DLL（纯 C，只依赖 Windows 系统库）
rem
rem  用法：在装有 MinGW-w64 gcc 的命令行里运行本脚本
rem    build.cmd                （使用 PATH 里的 gcc）
rem    build.cmd C:\mingw\bin\gcc.exe
rem  产物：platform\windows\x86_64\lrc_import.dll
rem ============================================================
setlocal
cd /d "%~dp0"

set "GCC=%~1"
if "%GCC%"=="" set "GCC=gcc"

"%GCC%" --version >nul 2>nul
if errorlevel 1 (
    echo [错误] 找不到 gcc："%GCC%"
    echo        请安装 MinGW-w64 ^(x86_64^) 后重试，或把 gcc.exe 的完整路径作为参数传入。
    exit /b 1
)

if not exist "platform\windows\x86_64" mkdir "platform\windows\x86_64"

"%GCC%" -std=c11 -O2 -Wall -Wextra -shared -static-libgcc ^
    -o "platform\windows\x86_64\lrc_import.dll" ^
    "native\lrc_import.c" ^
    -lole32 -loleaut32 -luuid -lshlwapi -luser32 -lshell32

if errorlevel 1 (
    echo [错误] 编译失败
    exit /b 1
)
echo [完成] platform\windows\x86_64\lrc_import.dll
endlocal
