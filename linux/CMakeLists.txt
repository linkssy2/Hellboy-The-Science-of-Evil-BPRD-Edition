cmake_minimum_required(VERSION 3.22)
project(HellboyLinux LANGUAGES C CXX)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$"
   OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "Use Clang on Linux x86-64")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
get_filename_component(root "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(deps "${root}/out/build/release/_deps" CACHE PATH "SDL3, ImGui, Vulkan and toml++ sources")
set(native "${root}/.deps/native-linux" CACHE PATH "FFmpeg, DXC and vkd3d-proton headers")
set(sdl_archive "" CACHE FILEPATH "Optional prebuilt SDL3 static library")
set(imgui "${deps}/imgui-src")
set(vkd3d "${native}/vkd3d-proton-3.0.1")
set(dxc "${native}/dxc-1.8.2505.1")
set(runtime "${root}/sdk/runtime")
set(HELLBOY_HOST_SOURCE "${root}/generated/game" CACHE PATH "XEXRecomp output for the disc host")
set(HELLBOY_HOST_OUTPUT "${root}/out/build/linux-native" CACHE PATH "Native Linux runtime staging directory")
set(gen "${HELLBOY_HOST_SOURCE}")
set(output "${HELLBOY_HOST_OUTPUT}")
# Standalone translator for first-run setup, built against this checkout's SDK.
file(GLOB translator CONFIGURE_DEPENDS "${root}/sdk/tools/recomp/*.cpp" "${runtime}/xex/*.cpp")
add_executable(xex_recomp ${translator} "${runtime}/kernel/crypto.cpp")
target_include_directories(xex_recomp PRIVATE "${runtime}" "${root}/sdk/tools/recomp" "${deps}/tomlplusplus-src/include")
set_target_properties(xex_recomp PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${output}/compiler")
target_link_options(xex_recomp PRIVATE -s)
find_package(OpenSSL REQUIRED)
find_package(PNG REQUIRED)
find_library(faudio_runtime NAMES libFAudio.so.0 REQUIRED)
find_library(faudio_stb NAMES libstb.so.0 REQUIRED)
find_library(faudio_sdl NAMES libSDL2-2.0.so.0 REQUIRED)
if(sdl_archive)
    add_library(SDL3::SDL3-static STATIC IMPORTED)
    set_target_properties(SDL3::SDL3-static PROPERTIES IMPORTED_LOCATION "${sdl_archive}"
        INTERFACE_INCLUDE_DIRECTORIES "${deps}/sdl3-src/include")
else()
    set(SDL_SHARED OFF)
    set(SDL_STATIC ON)
    set(SDL_VULKAN ON)
    set(SDL_TEST_LIBRARY OFF)
    set(SDL_RENDER OFF)
    set(SDL_GPU OFF)
    set(SDL_CAMERA OFF)
    add_subdirectory("${deps}/sdl3-src" sdl3 EXCLUDE_FROM_ALL)
endif()
file(GLOB sdk CONFIGURE_DEPENDS "${runtime}/*/*.cpp")
list(FILTER sdk EXCLUDE REGEX "/(app/(main|game_code|game_files|focus_pause|system_info|splash|handover)|audio/xaudio2|gpu/(d3d11|d3d12|renderer|compiler|texturedumper)|xam/net)\\.cpp$")
file(GLOB host CONFIGURE_DEPENDS "platform/*/*.cpp" "${root}/src/common/*.cpp")

add_executable(Hellboy ${sdk} ${host} "${gen}/host_bodies.cpp" "${gen}/image_sha1.cpp"
    "${imgui}/imgui.cpp" "${imgui}/imgui_tables.cpp" "${imgui}/imgui_widgets.cpp" "${imgui}/imgui_draw.cpp"
    "${imgui}/backends/imgui_impl_sdl3.cpp" "${imgui}/backends/imgui_impl_vulkan.cpp")
target_include_directories(Hellboy PRIVATE platform "${runtime}" "${root}/sdk" "${root}/src" "${gen}"
    "${imgui}" "${imgui}/backends"
    "${deps}/tomlplusplus-src/include" "${deps}/vulkan_headers-src/include" "${native}/ffmpeg/include"
    "${vkd3d}/include" "${vkd3d}/build-native/include")
set_source_files_properties(platform/gpu/compiler.cpp PROPERTIES INCLUDE_DIRECTORIES "${dxc}/include/dxc")
set_source_files_properties("${imgui}/backends/imgui_impl_sdl3.cpp" PROPERTIES COMPILE_DEFINITIONS SDL_ENABLE_OLD_NAMES)
target_compile_definitions(Hellboy PRIVATE PPC_DYNAMIC_CODE IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
target_compile_options(Hellboy PRIVATE -march=x86-64-v2 -ffp-contract=off -fno-strict-aliasing -Wno-ignored-pragmas
    -ffunction-sections -fdata-sections)
# The locally compiled module imports title hooks, PPC helpers and host overrides.
# Keep static SDL3 symbols private. FAudio uses SDL2 functions with the same names.
target_link_options(Hellboy PRIVATE -s -fuse-ld=lld-22 -Wl,--gc-sections -Wl,--disable-new-dtags
    -Wl,--exclude-libs,ALL
    "-Wl,--export-dynamic-symbol=_Z*Hellboy*" "-Wl,--export-dynamic-symbol=_Z*ppc_*"
    "-Wl,--export-dynamic-symbol=sub_*")
target_link_libraries(Hellboy PRIVATE SDL3::SDL3-static OpenSSL::Crypto PNG::PNG ${faudio_runtime} dl pthread atomic)
set_target_properties(Hellboy PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${output}" BUILD_RPATH "$ORIGIN/lib")
include("${root}/third_party/rexliveless/CMakeLists.txt")
rexglue_guide_attach(Hellboy)

# Explicit SONAMEs keep private staging independent of the build machine.
file(MAKE_DIRECTORY "${output}/lib")
foreach(file "${native}/ffmpeg/lib/libavcodec.so.62" "${native}/ffmpeg/lib/libavutil.so.60"
             "${dxc}/lib/libdxcompiler.so" "${faudio_runtime}" "${faudio_stb}" "${faudio_sdl}")
    get_filename_component(name "${file}" NAME)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${file}")
    file(COPY_FILE "${file}" "${output}/lib/${name}" ONLY_IF_DIFFERENT)
endforeach()
