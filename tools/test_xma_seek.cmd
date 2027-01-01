@echo off
setlocal
cd /d "%~dp0.."
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR exit /b 1
call "%VSDIR%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul
if errorlevel 1 exit /b 1
set "FFMPEG=out/build/release/_deps/ffmpeg-src"
for /f "tokens=1,* delims==" %%i in (out\build\release\CMakeCache.txt) do if "%%i"=="FETCHCONTENT_SOURCE_DIR_FFMPEG:PATH" if not "%%j"=="" set "FFMPEG=%%j"
"%VSDIR%\VC\Tools\Llvm\x64\bin\clang++.exe" -std=c++20 -march=x86-64-v2 -Isdk/runtime -I"%FFMPEG%/include" tools/test_xma_seek.cpp -o out/test_xma_seek.exe
if errorlevel 1 exit /b 1
out\test_xma_seek.exe
exit /b %errorlevel%
