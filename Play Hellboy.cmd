@echo off
setlocal
cd /d "%~dp0"
if not exist "out\build\release\Hellboy.exe" goto missing
if not exist "out\build\release\Hellboy.dll" goto missing
pushd "out\build\release" || exit /b 1
start "" Hellboy.exe
set "result=%errorlevel%"
popd
exit /b %result%

:missing
echo Run build.cmd first. See docs/BUILD.md for setup.
pause
exit /b 1
