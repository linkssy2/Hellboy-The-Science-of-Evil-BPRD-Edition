@echo off
setlocal
cd /d "%~dp0.."
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR exit /b 1
call "%VSDIR%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul
if errorlevel 1 exit /b 1
if not exist out mkdir out
"%VSDIR%\VC\Tools\Llvm\x64\bin\clang++.exe" -std=c++20 -march=x86-64-v2 -D_CRT_SECURE_NO_WARNINGS -Isdk/runtime -Isrc -O2 tools/test_content.cpp src/common/game_info.cpp sdk/runtime/kernel/crypto.cpp sdk/runtime/xex/package.cpp -o out/test_content.exe
if errorlevel 1 exit /b 1
out\test_content.exe
exit /b %errorlevel%
