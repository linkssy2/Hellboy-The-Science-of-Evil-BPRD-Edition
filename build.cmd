@echo off
setlocal
cd /d "%~dp0"
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR exit /b 1
call "%VSDIR%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul
if errorlevel 1 exit /b 1
set "PATH=%VSDIR%\VC\Tools\Llvm\x64\bin;%PATH%"
cmake --preset release
if errorlevel 1 exit /b 1
cmake --build out/build/release --parallel 12 %*
if errorlevel 1 exit /b 1
if not exist out\build\release\settings.toml copy /-y config\windows-defaults.txt out\build\release\settings.toml >nul
exit /b %errorlevel%
