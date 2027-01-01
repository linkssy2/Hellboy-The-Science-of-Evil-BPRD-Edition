# Hellboy launcher for Windows

The [portable Windows package](PORTABLE.md) includes its own compiler and Python runtime. Follow the steps below when working from the project folder.

For a Windows distribution, run `./tools/build_launcher.ps1 -Portable` before packaging. Both executables under `out/launcher/portable/` read `game/` and `support/payload/` and use preferences under `support/launcher/`. The package includes `Cathedral.png` and `RightHand.cur` under `support/payload/`. The project launcher reads them from `launcher/`.

Start **Hellboy Launcher.exe** from the project root. Keep the launcher, `launcher/`, `tools/extract_xdvdfs.py`, `assets/` and the Windows build in `out/build/release/` together. Run `./tools/build_launcher.ps1` in PowerShell to rebuild the launcher with the .NET Framework 4.8 compiler. Setup and verification use Python 3.11 or later. Launching a prepared game does not need Python.

## Game files

On a fresh installation the first **Install** checks the ISO or extracted disc without installing anything. Use **Choose ISO** or **Choose folder** for a different location or to resolve duplicate matches. The launcher checks all 22 runtime files for title `4B4E07D3`, media `67B56283`, revision 1. There is no required title update.

When **Ready to install** appears, select **Install** to start. Setup checks its inputs again, installs the base game and prepares local D3D11, D3D12 and Vulkan shaders. Supported D3D12 systems also prepare known pipelines. New variants compile during play. Keep driver caches local to each PC.

- **Refresh** scans the current sources. **Reset sources** clears manual selections. **Cancel** stops preparation at the next safe step.
- **Verify files** checks the installed base game and the prepared cache. Use **Build shaders** to refresh it after a game or compiler change.
- For a damaged disc file, supply a good copy and choose **Refresh**, then **Repair**. Confirm to back up different files under `assets/.hellboy-backup-*` before replacing them.
- The launcher checks the release files, disc sizes, XEX hash, build identity and prepared cache before Play. The game keeps using its own profile, settings and save paths.

## Optional DLC

Open **DLC** from the main menu or the tab in **Game files**. Put either prototype ZIP or raw LIVE file directly in `assets/`. **Open assets folder** opens that location. Existing project-root archives also work. Detection checks content and SHA-256, so the archive names can change.

Select **Install** beside **Disposable Army** or **Out of Gas**. Each has its own source, verification and repair action. The base installer ignores DLC archives. Adding a chapter does not reinstall the disc or rebuild shaders. On the next launch Hellboy checks the staged container, creates its local content cache and makes the chapter available in **Single Player → Downloads**.

## Launcher settings

The launcher stores its own preferences in `out/launcher/preferences.ini`. It pauses the embers in the background and respects Windows animation and high contrast settings. **Reduce motion** uses the still background. **Minimize on play** restores the launcher on exit. **Skip intro** is off by default. It requests Start on the three logos and Press Start. Legal notices and save prompts remain, and manual input cancels skipping.

**Diagnostics for the next game** writes `out/build/release/logs/hellboy.log` for one launch. Use **Logs** for the log folder. Keep profile and Guide data private.

The standalone launcher stays offline at startup. Close the game and use **Settings → Check for updates** to check GitHub and GitLab for the newest stable package. Either host can supply updates independently. In the portable package, select the offered version to download, verify and install it. The launcher restarts automatically. RecompLauncher manages updates for installations it owns. Versions through 0.1.2 need a one-time [manual update](PORTABLE.md#updates).

**Saves** opens the game's save folder in File Explorer. Close Hellboy before manually copying or replacing a save.

## RecompLauncher

The root `recomplauncher.json` takes one input, the base disc. Close the standalone launcher first. **Play Hellboy.exe** accepts `prepare --game=PATH` and `launch` without opening another menu. The first command writes progress and checks the setup receipt. The second loads the saved Skip intro preference, waits for the game and returns its exit code. Without arguments, the shortcut plays directly or opens setup if needed. Add optional chapters separately using the standalone DLC tab. Linux routes the same commands through the AppImage and its unpacked `AppRun` entry point. RecompLauncher can edit the frame limit, V-Sync and MSAA in the game's `settings.toml`. Backups cover the default campaign folder, profile, achievements and settings. The Guide account directory is excluded.

## Local checks

Run `python -B launcher/test_setup.py` for synthetic media tests and `python -B launcher/test_shader_setup.py` for shader checks against a private copy of the local build. Build the UI tests with `./tools/build_launcher.ps1 -Testing`. Run `out/launcher/LauncherTests.exe preview OUTPUT_DIRECTORY` from the project root for screenshots in an existing directory. Other modes require an isolated installation with a `.launcher-test-only` marker. Keep private test copies, archives, profiles, shader caches and logs out of distribution packages.
