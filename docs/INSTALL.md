# Installing B.P.R.D. Edition

[Project home](../README.md) · [Downloads](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases) · [Controls](../CONTROLS.md)

**Already playing 0.1.1 or 0.1?** Go straight to [upgrading your installation](#updating-an-existing-installation).

## What you need

- **Windows x64** with .NET Framework 4.8 for the launcher, or **Linux x86-64** with [the dependencies below](#native-linux-setup). Both packages include a compiler. Windows also includes Python.
- Your **Hellboy: The Science of Evil** Xbox 360 ISO or a complete extracted disc folder containing `default.xex`. Use the USA/Europe disc, title ID `4B4E07D3`, media ID `67B56283`, revision 1. No title update or DLC is required.
- A writable folder with room for about 4.9 GB of disc files, plus the compiler, temporary build files, shaders and saves. Allow extra space for the source ISO and any optional chapters.

Download your platform's package from [Releases](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases). GitHub's **Source code** archives are for developers. Compare the SHA-256 from the command for your platform with the matching checksum on the release page.

```powershell
Get-FileHash -Algorithm SHA256 -LiteralPath .\Hellboy-BPRD-Windows-x86_64.zip
```

## Windows setup

1. Extract the ZIP and open `Hellboy-BPRD-Windows-x86_64`. Keep **Hellboy Launcher.exe**, **Play Hellboy.exe**, `recomplauncher.json`, `assets/`, `game/` and `support/` together.
2. Place your ISO in `assets/`. Open **Hellboy Launcher.exe** and select **Install** to verify the disc. For a disc stored elsewhere, open **Game files** and use **Choose ISO** or **Choose folder**.
3. When **Ready to install** appears, select **Install** again. The launcher copies the required files, compiles the game on your PC and prepares shaders for Direct3D 12, Direct3D 11 and Vulkan. On supported hardware it also prepares Direct3D 12 pipelines. Leave the launcher open until setup finishes.
4. Return to the launcher home screen and select **Play**. Press **Enter** at the title screen. Choose **Single Player → New Game** to begin the campaign. **New Game replaces existing progress.**
5. Open **Options** from the main menu or pause screen for graphics, audio and controls. On an ultrawide monitor, set **Graphics → Advanced → Aspect Ratio** to **Display**. Select **Apply** and confirm **Keep Changes** within 15 seconds when prompted.

After setup, double-click **Play Hellboy.exe** to skip the launcher. If your game needs preparation, the shortcut opens the launcher for you.

## Native Linux setup

Use an x86-64-v2 CPU, glibc 2.35 or newer, a Vulkan 1.3 driver and Python 3.10 or newer. The desktop launcher needs GTK 3 and PyGObject. On Ubuntu 22.04 the launcher packages are `python3`, `python3-gi` and `gir1.2-gtk-3.0`. The game runs natively without Wine or Proton.

Extract on a writable Linux filesystem where executables can run.

```sh
sha256sum Hellboy-BPRD-Linux-x64.tar.gz
tar -xzf Hellboy-BPRD-Linux-x64.tar.gz
cd Hellboy-BPRD-Linux-x64
./Hellboy.sh
```

Place the ISO in `assets/` or select the disc in **Game files**. Choose **Install** and confirm after verification. Keep the launcher open while it builds the game and Vulkan shader cache. Choose **Play** when ready. The [Linux guide](../linux/README.md) also covers terminal setup, verification and repair.

After setup, double-click **Play Hellboy.sh** and choose **Run** if asked. If your file manager opens a text editor, run `./"Play Hellboy.sh"` or `./Hellboy.sh --play` in a terminal.

## Updating an existing installation

**Version 0.1.2 needs a one-time rebuild on Windows and Linux.** The game executable and compiler configuration have changed. Close Hellboy and [back up your saves and preferences](#saves-and-settings). Keep that backup until you’ve checked your progress.

### From 0.1.1

In the standalone launcher, select **Settings → Check for updates**, confirm the 0.1.2 update and wait for the launcher to restart. If you use [RecompLauncher](#recomplauncher), update and prepare the game there instead.

| Platform | After the standalone launcher restarts |
| --- | --- |
| Windows | Open **Game files → Build shaders**. This checks the installed disc files, rebuilds the game code and prepares shaders. If the launcher has already verified your disc and shows **Ready to install**, **Install** also prepares the game. |
| Linux | Open **Game files**, select **Refresh** and then **Prepare game**. You can also run `./Hellboy.sh --prepare` from the installation folder. |

Allow several minutes for preparation. When **Play** becomes available, load your existing progress. An in-place update keeps your saves, preferences and installed DLC. If you need to switch folders, follow the manual instructions below.

### Manual upgrade from 0.1

The 0.1 launcher requires a manual download. You can go directly to [0.1.2](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases/tag/v0.1.2). Close the game and both launchers, then extract the entire new archive to a separate writable folder. Leave the original installation intact. The same process works for a manual upgrade from 0.1.1.

1. Copy your disc files and `dlc-packages/` from the old `assets/` into the new `assets/`. Keep the new `SETUP.txt`. Leave the old `.hellboy-ready.json` behind. You can also select your original ISO during setup.
2. Open the new launcher. Complete [Windows setup](#windows-setup) or [Linux setup](#native-linux-setup) through compilation and shader preparation. Close the launcher before playing.
3. Restore the files for your old layout below. Keep the new executable, compiler and game module. Leave the old `game/cache/` in place in the backup. Create `support/launcher/` in the new folder if needed.
4. Start the new installation and check your progress and optional chapters. **New Game replaces existing progress.**

### Windows with a game folder

Copy `game/hdd/`, `game/settings.toml` and `support/launcher/preferences.ini` to the same locations in the new installation, if present.

### Windows with an out folder

Copy `hdd/` and `settings.toml` from the old `out/build/release/` folder into the new `game/`. If present, copy `out/launcher/preferences.ini` to `support/launcher/preferences.ini`.

### Linux from 0.1

Copy `game/hdd/` and `game/settings.toml` to the same locations. Copy `out/launcher/linux.json` to `support/launcher/linux.json` if present. For a manual move from 0.1.1, the old preferences are already at `support/launcher/linux.json`.

## Optional chapters

Install **Disposable Army**, **Out of Gas** or both at any time after base setup. Each chapter needs its own prototype ZIP or raw LIVE package.

1. Open **DLC → Open assets folder** in the launcher. Place the package directly in `assets/`, or use **Choose file** to select it elsewhere. Leave ZIPs intact.
2. Select **Install** beside each chapter you want. Start Hellboy and choose **Single Player → Downloads**. Confirm the autosave notice.
3. **Disposable Army** starts at *Base Camp*. **Out of Gas** starts at *Blame and Responsibility*. If both are installed, use **Ctrl** for the next chapter or **Shift** for the previous one. Press **Space** for Ready.

To switch chapters, wait for autosaving to finish, pause, select **Exit Game** and return to **Downloads**. See the [prototype controls](../CONTROLS.md#prototype-controls) for character-specific moves.

## RecompLauncher

Close the standalone launcher. Import `recomplauncher.json` from the root of your platform's extracted package. If your manager still references the old launcher or Linux helper after upgrading, import the new manifest from the installation you are keeping. Select the base disc, run preparation and choose **Play**. Both launch methods use the same installation and profile. Manage optional chapters through the standalone launcher's **DLC** tab.

## Saves and settings

Close the game and launcher before backing up your files. The **Saves** button opens the active save folder. For a complete backup, keep the profile folder and both settings files below. Paths are relative to the extracted package.

| Data | Windows | Linux |
| --- | --- | --- |
| Saves, achievements, profile and Guide account data | `game/hdd/` | `game/hdd/` |
| Graphics, audio and input settings | `game/settings.toml` | `game/settings.toml` |
| Launcher preferences | `support/launcher/preferences.ini` | `support/launcher/linux.json` |
| Local shader and pipeline caches | `game/cache/` | `game/cache/` |

Linux 0.1.2 recognizes save folders whose metadata uses Windows line endings (CRLF). To bring your own Windows saves to Linux, prepare the game on Linux, close it and back up both profiles. Copy your Windows `game/hdd/` into the Linux installation at the same path. Keep the files as they are. No conversion is needed.

Keep your profile and account files private. When moving to another PC, prepare the game there first and restore your own profile and settings. Build new graphics caches on that PC.

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| **Play** is unavailable after updating | [Prepare the installed game again](#from-011). On Windows, **Build shaders** also rebuilds outdated game code. |
| **Install** appears twice | The first click verifies the source. The second starts installation. |
| Verification fails or the launcher finds several discs | Under **Game files**, choose the matching ISO or extracted folder containing `default.xex`. Select **Refresh**. |
| The game reports missing or damaged files | Use **Game files → Verify files**. For damaged disc files, select a good source, refresh and choose **Repair**. For missing setup tools, extract the full ZIP again. |
| A chapter is missing | Check its status in **DLC**. Select the correct package, install it and restart the game. Look under **Single Player → Downloads**. |
| A new effect causes a pause | New effects can compile during play. Keep caches between sessions. Use **Game files → Build shaders** to refresh them. |
| A display change makes the picture unreadable | Press **Esc** or let the 15-second preview expire to restore the previous settings. |

For setup errors, check `game/logs/`. For a gameplay issue, enable diagnostics in launcher settings. Remove personal paths and account details before sharing log excerpts.
