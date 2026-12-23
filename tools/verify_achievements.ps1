# Windows offline integration test. Requires the generated game and release build.
param([string]$Build = 'out/build/release', [string]$Output = 'out/tests/achievements')
$ErrorActionPreference = 'Stop'
Push-Location (Join-Path $PSScriptRoot '..')
try {
    if ((Get-FileHash assets/default.xex).Hash -ne '70ED12CFE98B27AA6F65234B4E7F14C17723EECC5C25541F2129B419EACFFC67') {
        throw 'Expected the verified original Hellboy executable'
    }
    [void](New-Item -ItemType Directory -Force -Path $Output)
    function Read-AchievementWrapper([string]$source, [string]$address) {
        $entry = $source.IndexOf("PPC_FUNC(__imp__sub_$address) {")
        $begin = $source.LastIndexOf('#define PPC_SPILL', $entry)
        $end = $source.IndexOf("PPC_WEAK_FUNC(sub_$address,", $entry)
        $source.Substring($begin, $end - $begin)
    }
    $title = Get-Content -Raw generated/game/ppc_recomp.22.cpp
    # These generated bodies stay in ignored local evidence.
    $wrappers = @(
        foreach ($address in '8254B2B0','82549B18') {
            Read-AchievementWrapper $title $address
        }
    )
    Set-Content "$Output/wrappers.inc" $wrappers
    $sdk = Get-Content -Raw sdk/runtime/xam/xam.cpp
    foreach ($pair in @{start='XAM_EXPORT(0x1F7, XMsgStartIORequest) {'; complete='uint32_t Complete(uint32_t overlapped, uint32_t result, uint32_t length) {'}.GetEnumerator()) {
        $entry = $sdk.IndexOf($pair.Value)
        $end = $sdk.IndexOf("`n}", $entry)
        Set-Content "$Output/$($pair.Key).inc" $sdk.Substring($entry, $end + 2 - $entry)
    }
    $cache = Get-Content "$Build/CMakeCache.txt"
    function Get-AchievementBuildPath([string]$key) {
        ($cache | Where-Object { $_ -match "^${key}:[A-Z]+=" }) -replace '^[^=]+=',''
    }
    $clang = Join-Path (Split-Path (Get-AchievementBuildPath 'CMAKE_LINKER')) 'clang++.exe'
    $imgui = Get-AchievementBuildPath 'FETCHCONTENT_SOURCE_DIR_IMGUI'
    $sdl = Get-AchievementBuildPath 'FETCHCONTENT_SOURCE_DIR_SDL3'
    if (!$imgui) { $imgui = "$Build/_deps/imgui-src" }
    if (!$sdl) { $sdl = "$Build/_deps/sdl3-src" }
    $obj = "$Build/CMakeFiles/Hellboy.dir"
    $objects = @("$obj/sdk/runtime/xam/achievements.cpp.obj")
    $objects += (Get-ChildItem "$obj/sdk/runtime/xex/*.cpp.obj").FullName
    $objects += (Get-ChildItem $obj -Recurse -Filter 'imgui*.cpp.obj' | Where-Object { $_.Directory.Name -eq 'imgui-src' }).FullName
    # Whitelist UI + serialization. Never link a socket, HTTP client or real account provider.
    $objects += (Get-ChildItem "$obj/third_party/rexliveless/src/*.cpp.obj" | Where-Object {
        $_.Name -match '^(assets|guide.*|image|input|key_icons|keyboard|mock_backend|photo|server_backend|theme_background|themes|ui)\.cpp\.obj$'
    }).FullName
    & $clang -std=c++20 -fms-runtime-lib=dll -O1 -march=x86-64-v2 -fuse-ld=lld -DUNICODE -D_UNICODE `
        -D_CRT_SECURE_NO_WARNINGS -DIMGUI_IMPL_VULKAN_NO_PROTOTYPES -DImTextureID_Invalid=0 `
        -Isdk/runtime -Isrc -Ithird_party/rexliveless/include -Ithird_party/rexliveless/src `
        -Ithird_party/rexliveless/third_party "-I$imgui" "-I$sdl/include" `
        "-I$Output" tools/test_hellboy_achievements.cpp @objects -o "$Output/test.exe" *> "$Output/build.log"
    $LASTEXITCODE | Set-Content "$Output/build.exit"
    if ($LASTEXITCODE) { Get-Content "$Output/build.log"; exit $LASTEXITCODE }
    & "$Output/test.exe" $Output *> "$Output/run.log"
    $LASTEXITCODE | Set-Content "$Output/run.exit"
    Get-Content "$Output/run.log"
    exit $LASTEXITCODE
} finally { Pop-Location }
