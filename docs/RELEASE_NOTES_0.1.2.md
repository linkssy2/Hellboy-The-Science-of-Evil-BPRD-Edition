# B.P.R.D. Edition 0.1.2

**Jumping, movement and Windows saves on Linux**

- Fixed a high frame rate bug that could play Hellboy’s jump animation without lifting him off the ground. You can keep your current frame cap.
- Fixed a movement lock on steep scenery, including the spot beside the gate in Chapter 1, Act 3, *Double Trouble*. Both movement fixes apply to keyboard and controller input.
- Linux now recognizes Windows save folders whose metadata uses CRLF line endings. Existing saves need no conversion.

**Upgrading?** Both platforms need to rebuild the game once. [Check the instructions for your current installation](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.2/docs/INSTALL.md#updating-an-existing-installation) before copying files.

## Downloads

| Platform | Package | Setup and options | Direct play |
| --- | --- | --- | --- |
| Windows x64 | [Hellboy-BPRD-Windows-x86_64.zip](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases/download/v0.1.2/Hellboy-BPRD-Windows-x86_64.zip) | **Hellboy Launcher.exe** | **Play Hellboy.exe** |
| Native Linux x86-64 | [Hellboy-BPRD-Linux-x64.tar.gz](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases/download/v0.1.2/Hellboy-BPRD-Linux-x64.tar.gz) | **Hellboy.sh** | **Play Hellboy.sh** |

Windows requires .NET Framework 4.8. Linux requires Vulkan 1.3 and Python 3.10 or newer. See the [Linux requirements](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.2/docs/INSTALL.md#native-linux-setup) for the desktop launcher.

## Updating from 0.1.1

Close the game and [back up your profile and settings](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.2/docs/INSTALL.md#saves-and-settings). In the standalone launcher, choose **Settings → Check for updates**, install 0.1.2 and wait for the launcher to restart.

- **Windows** — Open **Game files → Build shaders** to rebuild the game code and shaders from the installed disc files. If you see **Ready to install**, you can also select **Install**.
- **Linux** — Open **Game files**, select **Refresh**, then **Prepare game**. Alternatively, run `./Hellboy.sh --prepare` from the installation folder.
- **RecompLauncher** — Update through RecompLauncher and run preparation there.

Wait for preparation to finish before using the direct-play shortcut.

## Manual upgrade from 0.1

The original launcher requires one manual download. Extract 0.1.2 to a new folder and keep the previous installation as a backup. Follow the [manual upgrade guide](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.2/docs/INSTALL.md#manual-upgrade-from-01) to transfer your disc files, optional chapters, saves and preferences. Keep the new executable and compiler together. Copying just the launcher leaves the old movement code in place.

## First installation

1. Extract the whole package to a writable folder. Place your own Xbox 360 ISO in `assets/` or select a complete extracted disc in **Game files**. Use the USA/Europe disc with media ID `67B56283`. No title update or DLC is required.
2. Open the full launcher and choose **Install**. Confirm after verification and allow time for compilation and shader preparation. Choose **Play** when ready.
3. To add **Disposable Army** or **Out of Gas**, put your own prototype ZIP or LIVE file in `assets/`. Install each chapter from **DLC** and open **Single Player → Downloads** in the game.

## What we checked

- Windows keyboard tests covered standing and moving jumps at 30, 60, 90, 120, 144 and 240 FPS. Virtual controller tests covered jumping, landing and walking away from the gate, including a 144 FPS run with game code compiled from the release ZIP.
- Native Linux tests used Ubuntu under WSL, software Vulkan, a virtual controller and dummy audio. A Windows campaign save loaded without conversion. A separate test used a simulated 1/144-second step. Physical controllers, Linux hardware GPU performance and real 144 Hz presentation on Linux remain unverified.
- Both platforms passed clean setup, direct play and the RecompLauncher manifest commands. On a private feed, each launcher rejected a damaged download, installed the correct update, restarted and preserved test data. Desktop store import remains unverified.

## VirusTotal reports

On December 26, 2026, VirusTotal reported zero detections for the [Windows ZIP (0/62)](https://www.virustotal.com/gui/file/fa3b2503f3c0c6477478889c7b65f8b692e441c809abe602491e7fde3060df66) and [Linux tar.gz (0/56)](https://www.virustotal.com/gui/file/54869ab83dd192d4e14500e6a8ee9aab37b8e251373493c403497cb70496fc07). These results cover the submitted archives. Some engines timed out, failed or could not process the format. Individual files inside the archives may have limited coverage.

## SHA-256 checksums

```text
fa3b2503f3c0c6477478889c7b65f8b692e441c809abe602491e7fde3060df66  Hellboy-BPRD-Windows-x86_64.zip
54869ab83dd192d4e14500e6a8ee9aab37b8e251373493c403497cb70496fc07  Hellboy-BPRD-Linux-x64.tar.gz
```

[Installation](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.2/docs/INSTALL.md) · [Controls](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.2/CONTROLS.md) · [Screenshots](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.2/README.md#in-game-options) · [Credits](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.2/docs/CREDITS.md) · [Report an issue](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/issues)

Built on [TGP482’s Xbox360XEXRecomp](https://github.com/TGP482/Xbox360XEXRecomp), with thanks to the RexLiveless and RecompLauncher teams.
