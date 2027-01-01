@echo off
setlocal
cd /d "%~dp0.."
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR exit /b 1
call "%VSDIR%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul
if errorlevel 1 exit /b 1
if not exist out mkdir out
set "CXX=%VSDIR%\VC\Tools\Llvm\x64\bin\clang++.exe"
set "TOML=out\build\release\_deps\tomlplusplus-src"
set "IMGUI=out\build\release\_deps\imgui-src"
if exist out\build\release\CMakeCache.txt for /f "tokens=1,* delims==" %%i in ('findstr /b /c:"FETCHCONTENT_SOURCE_DIR_IMGUI:PATH=" out\build\release\CMakeCache.txt') do if not "%%j"=="" set "IMGUI=%%j"
if exist out\build\release\CMakeCache.txt for /f "tokens=1,* delims==" %%i in ('findstr /b /c:"tomlplusplus_SOURCE_DIR:STATIC=" out\build\release\CMakeCache.txt') do set "TOML=%%j"
if not exist "%TOML%/include/toml++/toml.hpp" (
    echo Cannot find toml++ headers. Configure the release build first.
    exit /b 1
)
call :test bindings src/common/bindings.cpp src/common/input.cpp -I "%TOML%/include" -I "%IMGUI%" -luser32 || exit /b 1
call :test prompts -Isrc src/common/prompts.cpp || exit /b 1
call :test guide -luser32 || exit /b 1
call :test graphics_options -I"%TOML%/include" -luser32 || exit /b 1
call :test shadow_resolution || exit /b 1
call :test jump || exit /b 1
call :test aspect || exit /b 1
call :test fps -I"%TOML%/include" -I"%IMGUI%" "%IMGUI%/imgui.cpp" "%IMGUI%/imgui_draw.cpp" "%IMGUI%/imgui_tables.cpp" "%IMGUI%/imgui_widgets.cpp" -luser32 -limm32 || exit /b 1
call :test xam_banner src/common/banner.cpp sdk/runtime/gpu/xenos_format.cpp -lgdi32 -luser32 || exit /b 1
call :test xam_tiles src/common/tiles.cpp sdk/runtime/xam/achievements.cpp sdk/runtime/xex/xex.cpp sdk/runtime/xex/lzx.cpp -lole32 -lwindowscodecs || exit /b 1
call :test xam_net -lws2_32 || exit /b 1
call :test xam_music || exit /b 1
call :test audio_driver sdk/runtime/audio/render_driver.cpp || exit /b 1
call tools\test_kernel.cmd || exit /b 1
call tools\test_content.cmd || exit /b 1
call tools\test_xma_seek.cmd || exit /b 1
exit /b 0

:test
"%CXX%" -O2 -std=c++20 -march=x86-64-v2 -D_CRT_SECURE_NO_WARNINGS -Isdk/runtime tools/test_%1.cpp %2 %3 %4 %5 %6 %7 %8 %9 -o out/test_%1.exe
if errorlevel 1 exit /b 1
out\test_%1.exe
exit /b %errorlevel%
