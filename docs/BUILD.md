# Build Hellboy on Windows x64

Players can use the portable Windows ZIP and follow the [installation guide](INSTALL.md). These instructions cover the source build.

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

Open **Hellboy Launcher.exe** and select **Play**. To add optional chapters, place your original DLC ZIPs or LIVE files in `assets` and install each from the **DLC** tab. For further setup details, see the [launcher guide](../launcher/README.md).

Keep `assets`, `generated`, `evidence` and `out` private. They can contain game data, generated code, profiles and machine-specific files. Before replacing a build, back up `out/build/release/hdd` and `out/build/release/settings.toml`.

## Local checks

```powershell
python -B -m unittest discover -s launcher -p "test*.py" -v
.\tools\test_runtime.cmd
.\tools\test_rexliveless_guide.ps1
.\tools\verify_achievements.ps1
```

The included cursor is ready to build. Only if you edit `launcher/RightHand.svg`, install Node.js and Sharp and run `node tools/build_cursor.cjs` before rebuilding the game and launcher.
