# Installing B.P.R.D. Edition

[Project home](../README.md) · [Downloads](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases) · [Controls](../CONTROLS.md)

## What you need

- **Windows x64** with .NET Framework 4.8 for the launcher, or **Linux x86-64** with [the dependencies below](#native-linux-setup). Both packages include a compiler. Windows also includes Python.
- Your **Hellboy: The Science of Evil** Xbox 360 ISO or a complete extracted disc folder containing `default.xex`. Version 0.1 supports the USA/Europe disc, title ID `4B4E07D3`, media ID `67B56283`, revision 1. No title update or DLC is required.
- A writable folder with room for about 4.9 GB of disc files, plus the compiler, temporary build files, shaders and saves. Allow extra space for the source ISO and any optional chapters.

Download your platform's package from [Releases](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases). GitHub's **Source code** archives are for developers. Compare the SHA-256 from the command for your platform with the matching checksum on the release page.

```powershell
Get-FileHash -Algorithm SHA256 -LiteralPath .\Hellboy-BPRD-Windows-x64.zip
```

## Windows setup

1. Extract the entire ZIP to a new folder. Keep the launcher and its subfolders together.
2. Place your ISO in `assets/`. Open **Hellboy Launcher.exe** and select **Install** to verify the disc. For a disc stored elsewhere, open **Game files** and use **Choose ISO** or **Choose folder**.
3. When **Ready to install** appears, select **Install** again. The launcher copies the required files, compiles the game on your PC and prepares shaders for Direct3D 12, Direct3D 11 and Vulkan. On supported hardware it also prepares Direct3D 12 pipelines. Leave the launcher open until setup finishes.
4. Return to the launcher home screen and select **Play**. Press **Enter** at the title screen. Choose **Single Player → New Game** to begin the campaign. **New Game replaces existing progress.**
5. Open **Options** from the main menu or pause screen for graphics, audio and controls. On an ultrawide monitor, set **Graphics → Advanced → Aspect Ratio** to **Display**. Select **Apply** and confirm **Keep Changes** within 15 seconds when prompted.

## Native Linux setup

Use an x86-64-v2 CPU, glibc 2.35 or newer, a Vulkan 1.3 driver and Python 3.10 or newer. The desktop launcher needs GTK 3 and PyGObject. On Ubuntu 22.04 the launcher packages are `python3`, `python3-gi` and `gir1.2-gtk-3.0`. The game runs natively without Wine or Proton.

Extract on a writable Linux filesystem where executables can run.

```sh
sha256sum Hellboy-BPRD-Linux-x86_64.tar.gz
tar -xzf Hellboy-BPRD-Linux-x86_64.tar.gz
cd Hellboy-BPRD-Linux-x86_64
./Hellboy.sh
```

Place the ISO in `assets/` or select the disc in **Game files**. Choose **Install** and confirm after verification. Keep the launcher open while it builds the game and Vulkan shader cache. Choose **Play** when ready. The [Linux guide](../linux/README.md) also covers terminal setup, verification and repair.

## Updating an existing installation

**Original Windows 0.1** needs one manual download. The refreshed launcher uses the same version number. To tell them apart, look for **Check for updates** in Settings.

1. Close Hellboy and the launcher. Back up your [saves and settings](#saves-and-settings).
2. Extract the refreshed Windows ZIP into your existing installation, replacing matching files. Keep your `assets/` folder, installed chapters and profile. Make sure you have a single **Hellboy Launcher.exe** at the top level.
3. Open **Game files**. Let it find the installed disc and select **Install** to rebuild the local game code. Choose **Verify files** when setup completes.

**Future versions on both platforms** use **Settings → Check for updates** in the standalone launcher. Confirm the offered version to download, verify, install and restart automatically. The launcher stays offline until you request a check. If a new runtime needs preparation, use **Game files** to prepare the installed disc again. RecompLauncher manages its own updates.

## Optional chapters

Install **Disposable Army**, **Out of Gas** or both at any time after base setup. Each chapter needs its own prototype ZIP or raw LIVE package.

1. Open **DLC → Open assets folder** in the launcher. Place the package directly in `assets/`, or use **Choose file** to select it elsewhere. Leave ZIPs intact.
2. Select **Install** beside each chapter you want. Start Hellboy and choose **Single Player → Downloads**. Confirm the autosave notice.
3. **Disposable Army** starts at *Base Camp*. **Out of Gas** starts at *Blame and Responsibility*. If both are installed, use **Ctrl** for the next chapter or **Shift** for the previous one. Press **Space** for Ready.

To switch chapters, wait for autosaving to finish, pause, select **Exit Game** and return to **Downloads**. See the [prototype controls](../CONTROLS.md#prototype-controls) for character-specific moves.

## RecompLauncher

Close the standalone launcher. Import `recomplauncher.json` from the root of your platform's extracted package. Select the base disc, run preparation and choose **Play**. Both launch methods use the same installation and profile. Manage optional chapters through the standalone launcher's **DLC** tab.

## Saves and settings

Close the game and launcher before backing up your files. The **Saves** button opens the active save folder. For a complete backup, keep the profile folder and both settings files below. Paths are relative to the extracted package.

| Data | Windows | Linux |
| --- | --- | --- |
| Saves, achievements, profile and Guide account data | `out/build/release/hdd/` | `game/hdd/` |
| Graphics, audio and input settings | `out/build/release/settings.toml` | `game/settings.toml` |
| Launcher preferences | `out/launcher/preferences.ini` | `out/launcher/linux.json` |
| Local shader and pipeline caches | `out/build/release/cache/` | `game/cache/` |

Keep your profile and account files private. When moving to another PC, prepare the game there first and restore your own profile and settings. Build new graphics caches on that PC.

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| **Install** appears twice | The first click verifies the source. The second starts installation. |
| Verification fails or the launcher finds several discs | Under **Game files**, choose the matching ISO or extracted folder containing `default.xex`. Select **Refresh**. |
| The game reports missing or damaged files | Use **Game files → Verify files**. For damaged disc files, select a good source, refresh and choose **Repair**. For missing setup tools, extract the full ZIP again. |
| A chapter is missing | Check its status in **DLC**. Select the correct package, install it and restart the game. Look under **Single Player → Downloads**. |
| A new effect causes a pause | New effects can compile during play. Keep caches between sessions. Use **Game files → Build shaders** to refresh them. |
| A display change makes the picture unreadable | Press **Esc** or let the 15-second preview expire to restore the previous settings. |

For setup errors, check `out/build/release/logs/` on Windows or `game/logs/` on Linux. For a gameplay issue, enable diagnostics in launcher settings. Remove personal paths and account details before sharing log excerpts.
