# Build Hellboy on Windows or Linux

Players can use the portable packages and follow the [installation guide](INSTALL.md). For the Linux toolchain and host, see [Native Linux build](#native-linux-build).

## Requirements

- A writable checkout on a local drive and a copy of the USA/Europe Xbox 360 game, title ID `4B4E07D3`, media ID `67B56283`. Both prototype chapters are optional. No title update is required.
- Visual Studio 2022 or Build Tools with Desktop development with C++, the Windows SDK and the LLVM Clang tools for Windows. The build looks for Clang and LLD under the selected Visual Studio installation.
- Git, CMake 3.25 or newer, Ninja, Python 3.11 or newer and .NET Framework 4.8. Ensure `git`, `cmake`, `ninja` and `python` are on PATH. CMake downloads dependencies on first configuration.

## Prepare the checkout

Restore the 30 [local dependencies](../third_party/SOURCE_REQUIRED.md) from your authorized SDK and Guide copies before configuring CMake. Keep the rest of the included SDK and Guide sources. From the project root, verify those files in PowerShell.

```powershell
$ErrorActionPreference = 'Stop'
foreach ($line in Get-Content -LiteralPath 'third_party/SOURCE_REQUIRED.sha256') {
    $expected, $file = $line -split '  ', 2
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $file).Hash -ne $expected) {
        throw "Dependency mismatch in $file"
    }
}
```

To extract your ISO, replace the example path below with your file. If you already have a complete disc extraction, put its contents directly under `assets` and skip extraction.

```powershell
python -B tools/extract_xdvdfs.py "path to your disc.iso" --self-test --all
```

Check that `assets/default.xex` exists. Its SHA-256 should be `70ed12cfe98b27aa6f65234b4e7f14c17723eecc5c25541f2129b419eacffc67`. The other disc files are listed in [the disc manifest](../launcher/files.sha256).

## Build and play

Run each command from the project root. Stop on any error. The first build generates the title code from your disc, compiles the host and game module and creates the Windows launcher.

```powershell
.\build.cmd
.\tools\build_launcher.ps1
python -I -B launcher/setup_backend.py shaders
python -I -B launcher/setup_backend.py verify
```

Open **Hellboy Launcher.exe** and select **Play**, or run **Play Hellboy.exe** directly once setup is complete. The launcher build creates both executables. RecompLauncher uses **Play Hellboy.exe** for preparation and launch. To add optional chapters, place your original DLC ZIPs or LIVE files in `assets` and install each from the **DLC** tab. For further setup details, see the [launcher guide](../launcher/README.md).

Keep `assets`, `generated`, `evidence` and `out` private. They can contain game data, generated code, profiles and machine-specific files. Before replacing a build, back up `out/build/release/hdd` and `out/build/release/settings.toml`.

## Local checks

```powershell
python -B -m unittest discover -s launcher -p "test*.py" -v
.\tools\test_runtime.cmd
.\tools\test_rexliveless_guide.ps1
.\tools\verify_achievements.ps1
```

The included cursor is ready to build. Only if you edit `launcher/RightHand.svg`, install Node.js and Sharp and run `node tools/build_cursor.cjs` before rebuilding the game and launcher.

## Native Linux build

Restore the same [external files](../third_party/SOURCE_REQUIRED.md) first. Verify them with `sha256sum --check third_party/SOURCE_REQUIRED.sha256`. The Linux host uses the generated host sources from the disc build above. Keep `generated/game/` private. For a separate build directory pass `-DHELLBOY_HOST_SOURCE=/path/to/generated/game` to the build script.

The release environment uses Ubuntu 22.04 x86-64, Clang and LLD 22, CMake 3.22+, Ninja, OpenSSL and libpng development files, FAudio, libstb and SDL2. The native runtime uses Vulkan 1.3. Prepare these dependency directories before configuring.

- `out/build/release/_deps/` contains `sdl3-src`, `imgui-src`, `tomlplusplus-src` and `vulkan_headers-src`. Override with `-Ddeps=/path/to/_deps`.
- `.deps/native-linux/` contains `ffmpeg/` with headers, `libavcodec.so.62` and `libavutil.so.60`, `dxc-1.8.2505.1/` with headers and `libdxcompiler.so`, and `vkd3d-proton-3.0.1/` with its generated `build-native/include/` headers. Override with `-Dnative=/path/to/native-linux`.

```sh
bash tools/build_linux.sh
python3 -B linux/test_setup.py
python3 -B launcher/test_updates.py
```

The build stages `Hellboy` and `compiler/xex_recomp` in `out/build/linux-native/`. Packaging requires the default dependency directories, the icon from `tools/build_launcher.ps1`, PyGObject with SVG support, `patchelf`, `mksquashfs` with Zstandard support and the Ubuntu libraries and license files listed in `tools/package_linux.py`.

Put `runtime-x86_64` and `appimage-license.txt` from the pinned AppImage type2-runtime revision `fedfad51acc2860b2916a1eef32ba4a500ff31ef` in `out/appimage-deps/`. The packager checks both SHA-256 values. Run `python3 -B tools/package_linux.py` with a fresh destination. Follow the [Linux guide](../linux/README.md) to prepare the game from your own disc.
