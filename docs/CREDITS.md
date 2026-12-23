# Credits and third-party notices

[Project home](../README.md) · [Installation](INSTALL.md) · [Controls](../CONTROLS.md)

## The game and the port

Krome Studios developed *Hellboy: The Science of Evil* for Xbox 360. Konami published the game. Mike Mignola created Hellboy. The original game, characters, artwork, music and other content belong to their respective rights holders.

**B.P.R.D. Edition** is an unofficial PC project maintained by [linkssy2](https://github.com/linkssy2). The Windows and Linux ports add native launchers, local setup, in-game graphics and input settings, direct mouse aiming and support for the optional prototype chapters. They draw on work from the earlier Crackdown, Condemned 2 and Bodycount ports.

[TGP482](https://github.com/TGP482) created [Xbox360XEXRecomp](https://github.com/TGP482/Xbox360XEXRecomp). Its PowerPC recompiler and runtime form the foundation of this port. The SDK credits [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) for its approach to function layout and instruction hooks.

## Runtime and integration

| Project | Contribution |
| --- | --- |
| [SolarCookies/RexLiveless](https://github.com/SolarCookies/RexLiveless) and [masterspike52's fork](https://github.com/masterspike52/RexLiveless/tree/444ef71ba3ee906526e7b96a5f442ceb1a7836fc) | Guide, profiles, achievements and community service integration |
| [RecompLauncher](https://github.com/elripalda/RecompLauncher) by elripalda | Installation manifests on both platforms |
| [FAudio](https://github.com/FNA-XNA/FAudio), [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) and [bcdec](https://github.com/iOrange/bcdec) | Linux audio, graphics headers and texture decoding |
| [SDL](https://github.com/libsdl-org/SDL) | Controller input |
| [FFmpeg](https://ffmpeg.org/) and [BtbN's builds](https://github.com/BtbN/FFmpeg-Builds) | Shared audio decoding and resampling libraries |
| [DirectX Shader Compiler](https://github.com/microsoft/DirectXShaderCompiler) and [Vulkan Headers](https://github.com/KhronosGroup/Vulkan-Headers) | Shader compilation and graphics API definitions |
| [Dear ImGui](https://github.com/ocornut/imgui) and [toml++](https://github.com/marzer/tomlplusplus) | Guide interface and configuration files |

The Guide uses Microsoft's Selawik font, Kenney's Input Prompts, gamer pictures credited to u/EKAJ13, [nlohmann/json](https://github.com/nlohmann/json) and [stb](https://github.com/nothings/stb).

## Build and interface tools

The builds use [LLVM, Clang and LLD](https://llvm.org/), [CMake](https://cmake.org/), [Ninja](https://ninja-build.org/) and [Python](https://www.python.org/). Windows uses Visual Studio, the Windows SDK and a WPF launcher on .NET Framework. The Linux desktop launcher uses [GTK](https://www.gtk.org/) and [PyGObject](https://pygobject.gnome.org/). OpenAI Codex assisted with development, testing and documentation.

## Distribution

The maintainer confirmed permission to distribute the RexLiveless integration and bundled Guide artwork with B.P.R.D. Edition. Developers should review the [external files required for source builds](../third_party/SOURCE_REQUIRED.md).

Project and dependency notices are in `support/licenses/` on Windows and `licenses/` on Linux. See `XEXRecomp/LICENSE` and `XEXRecomp/THIRD_PARTY.txt` inside that folder for the SDK. On Windows the FFmpeg, LLVM and Python license files sit beside their respective components. Linux includes additional notices in `licenses/native/`. Each dependency retains its own terms.

The launcher builds the game locally from the player's Xbox 360 disc files. Players supply any optional prototype packages separately.
