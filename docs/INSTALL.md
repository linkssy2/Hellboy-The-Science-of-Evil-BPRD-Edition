# Installing B.P.R.D. Edition

[Project home](../README.md) · [Downloads](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases) · [Controls](../CONTROLS.md)

## What you need

- Windows x64 with .NET Framework 4.8 for the launcher. The ZIP includes the compiler and Python runtime.
- Your **Hellboy: The Science of Evil** Xbox 360 ISO or a complete extracted disc folder containing `default.xex`. Version 0.1 supports the USA/Europe disc, title ID `4B4E07D3`, media ID `67B56283`, revision 1. No title update or DLC is required.
- A writable folder with room for about 4.9 GB of disc files, plus the compiler, temporary build files, shaders and saves. Allow extra space for the source ISO and any optional chapters.

Download **Hellboy-BPRD-Windows-x64.zip** from [Releases](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases). GitHub's **Source code** archives are for developers. To verify the download, open PowerShell in the download folder and compare the hash below with the release checksum.

```powershell
Get-FileHash -Algorithm SHA256 -LiteralPath .\Hellboy-BPRD-Windows-x64.zip
```

## Windows setup

1. Extract the entire ZIP to a new folder. Keep the launcher and its subfolders together.
2. Place your ISO in `assets/`. Open **Hellboy Launcher.exe** and select **Install** to verify the disc. For a disc stored elsewhere, open **Game files** and use **Choose ISO** or **Choose folder**.
3. When **Ready to install** appears, select **Install** again. The launcher copies the required files, compiles the game on your PC and prepares shaders for Direct3D 12, Direct3D 11 and Vulkan. On supported hardware it also prepares Direct3D 12 pipelines. Leave the launcher open until setup finishes.
4. Return to the launcher home screen and select **Play**. Press **Enter** at the title screen. Choose **Single Player → New Game** to begin the campaign. **New Game replaces existing progress.**
5. Open **Options** from the main menu or pause screen for graphics, audio and controls. On an ultrawide monitor, set **Graphics → Advanced → Aspect Ratio** to **Display**. Select **Apply** and confirm **Keep Changes** within 15 seconds when prompted.

Version 0.1 uses manual downloads. Check [Releases](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases) for newer builds.

## Optional chapters

Install **Disposable Army**, **Out of Gas** or both at any time after base setup. Each chapter needs its own prototype ZIP or raw LIVE package.

1. Open **DLC → Open assets folder** in the launcher. Place the package directly in `assets/`, or use **Choose file** to select it elsewhere. Leave ZIPs intact.
2. Select **Install** beside each chapter you want. Start Hellboy and choose **Single Player → Downloads**. Confirm the autosave notice.
3. **Disposable Army** starts at *Base Camp*. **Out of Gas** starts at *Blame and Responsibility*. If both are installed, use **Ctrl** for the next chapter or **Shift** for the previous one. Press **Space** for Ready.

To switch chapters, wait for autosaving to finish, pause, select **Exit Game** and return to **Downloads**. See the [prototype controls](../CONTROLS.md#prototype-controls) for character-specific moves.

## RecompLauncher

Close the standalone launcher. Import `recomplauncher.json` from the root of the extracted Windows package. Select the base disc, run preparation and choose **Play**. Both launch methods use the same installation and profile. Manage optional chapters through the standalone launcher's **DLC** tab.

## Saves and settings

Close the game and launcher before backing up your files. The **Saves** button opens the active save folder. For a complete backup, keep the profile folder and both settings files below. Paths are relative to the extracted package.

| Data | Location |
| --- | --- |
| Saves, achievements, profile and Guide account data | `out/build/release/hdd/` |
| Graphics, audio and input settings | `out/build/release/settings.toml` |
| Launcher preferences | `out/launcher/preferences.ini` |
| Local shader and pipeline caches | `out/build/release/cache/` |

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

For setup errors, check `out/build/release/logs/compile.log` if present. For a gameplay issue, enable **Diagnostics for the next game** in launcher settings. Remove personal paths and account details before sharing log excerpts.
