# Run after build.cmd. Exercise the same Guide, ImGui and input objects as the Windows host.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'out/build/release'
$objects = Join-Path $build 'CMakeFiles/Hellboy.dir'
$cache = Get-Content -LiteralPath "$build/CMakeCache.txt"
function Get-GuideBuildPath([string]$name) {
    $line = $cache | Where-Object { $_ -match ("^" + $name + ":[^=]+=") } | Select-Object -First 1
    if ($line) { return ($line -split '=', 2)[1] }
}
$cc = Join-Path (Split-Path -Parent (Get-GuideBuildPath 'CMAKE_LINKER')) 'clang++.exe'
$imgui = Get-GuideBuildPath 'FETCHCONTENT_SOURCE_DIR_IMGUI'
if (!$imgui) { $imgui = "$build/_deps/imgui-src" }
$sdl = Get-GuideBuildPath 'SDL3_SOURCE_DIR'
$guide = Get-ChildItem -LiteralPath "$objects/third_party/rexliveless/src" -File |
    Where-Object Name -Match '^(assets|guide\w*|image|input|key_icons|keyboard|mock_backend|photo|theme_background|themes|ui)\.cpp\.obj$'
$gui = Get-ChildItem -LiteralPath $objects -Recurse -Filter 'imgui*.cpp.obj' -File |
    Where-Object Name -NotLike 'imgui_impl*'
if (!$gui -or !$guide) { throw 'Build the Hellboy host before running the Guide fixture.' }
$exe = Join-Path $root 'out/test_rexliveless_guide.exe'
Push-Location -LiteralPath $root
try {
    & $cc -O2 -std=c++20 -march=x86-64-v2 -D_CRT_SECURE_NO_WARNINGS -D_DLL -D_MT -Xclang --dependent-lib=msvcrt `
        -DImTextureID_Invalid=0 -DUNICODE -D_UNICODE -Isrc -Isdk/runtime -Ithird_party/rexliveless/include `
        -Ithird_party/rexliveless/third_party -I $imgui -I "$sdl/include" tools/test_rexliveless_guide.cpp `
        $guide.FullName $gui.FullName "$objects/sdk/runtime/core/keystrokes.cpp.obj" `
        "$objects/sdk/runtime/core/pad_keystrokes.cpp.obj" "$objects/src/common/input.cpp.obj" `
        "$objects/src/common/bindings.cpp.obj" -luser32 -limm32 -lgdi32 -ldwmapi -fuse-ld=lld -o $exe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} finally { Pop-Location }
Push-Location -LiteralPath (Join-Path $root 'out')
try {
    & $exe
    exit $LASTEXITCODE
} finally { Pop-Location }
