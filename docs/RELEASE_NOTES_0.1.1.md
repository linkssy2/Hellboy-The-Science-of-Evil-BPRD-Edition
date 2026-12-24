# B.P.R.D. Edition 0.1.1

**Play directly on Windows and native Linux.** Version 0.1.1 adds **Play Hellboy.sh** on Linux and moves Windows RecompLauncher setup and launch commands into **Play Hellboy.exe**. Both platforms now use the same folder layout.

**Coming from 0.1?** Download the new package manually once. [Check which files to copy](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.1/docs/INSTALL.md#updating-an-existing-installation) before you replace anything.

## Downloads

| Platform | Package | Setup and options | Direct play |
| --- | --- | --- | --- |
| Windows x64 | [Hellboy-BPRD-Windows-x86_64.zip](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases/download/v0.1.1/Hellboy-BPRD-Windows-x86_64.zip) | **Hellboy Launcher.exe** | **Play Hellboy.exe** |
| Native Linux x86-64 | [Hellboy-BPRD-Linux-x64.tar.gz](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases/download/v0.1.1/Hellboy-BPRD-Linux-x64.tar.gz) | **Hellboy.sh** | **Play Hellboy.sh** |

Windows requires .NET Framework 4.8. Linux requires Vulkan 1.3 and Python 3.10 or newer. See the [Linux requirements](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.1/docs/INSTALL.md#native-linux-setup) for the desktop launcher.

## Upgrade from 0.1

Close the game and launcher. Back up the old installation and extract the new archive to a separate folder. Keep the backup until you have checked your progress.

### Windows with `game/` and `support/`

Copy only **Hellboy Launcher.exe**, **Play Hellboy.exe**, `recomplauncher.json` and the `support/` folder into your existing installation. Merge `support/` and replace matching files. **Leave `game/` and `assets/` untouched.** This preserves your prepared game and avoids a rebuild. Start **Play Hellboy.exe** from your existing folder.

If you already replaced the game executable and see a compiler error, open **Hellboy Launcher.exe → Game files → Build shaders**.

### Windows with `out/build/release/`

1. Copy your disc files and `dlc-packages/` into the new `assets/`. Keep the new `SETUP.txt` and leave the old `.hellboy-ready.json` behind.
2. In the new launcher, install and verify the game, then close the launcher.
3. Copy `hdd/` and `settings.toml` from the old `out/build/release/` into the new `game/`. Copy `out/launcher/preferences.ini` to `support/launcher/preferences.ini` if present.

### Linux

1. Copy your disc files and `dlc-packages/` into the new `assets/`. Keep the new `SETUP.txt` and leave the old `.hellboy-ready.json` behind.
2. Copy `game/hdd/` and `game/settings.toml` to the same paths in the new folder. Copy `out/launcher/linux.json` to `support/launcher/linux.json` if present. Create the destination folder if necessary.
3. Run `./Hellboy.sh --prepare` from the new folder. When it finishes, double-click **Play Hellboy.sh** and choose **Run**, or use `./Hellboy.sh --play`.

For later standalone releases, use **Settings → Check for updates**. RecompLauncher manages its own installations. If it still references an old helper, import the new `recomplauncher.json` from the installation you are keeping.

## First installation

1. Extract the entire archive to a writable folder. Put your own Xbox 360 ISO in `assets/` or select a complete extracted disc in **Game files**. Use the USA/Europe disc with media ID `67B56283`. No title update or DLC is required.
2. Open the full launcher. Choose **Install**, confirm after verification and allow time for local compilation and shader preparation. Choose **Play**. After setup, the direct shortcut opens the game without the launcher.
3. For **Disposable Army** or **Out of Gas**, put your own prototype ZIP or LIVE file in `assets/`. Install each chapter separately from **DLC**. In the game, select **Single Player → Downloads**.

The archives contain no disc files, prebuilt game module, DLC or player data. The Windows launcher reads the cathedral background and hand cursor from `support/payload/`. Keep the three folders beside the launchers.

## What we checked

- **Windows** · Clean disc setup, reuse of compiled code, direct play, the RecompLauncher manifest commands and a 0.1 upgrade that preserved the prepared game and test profile.
- **Linux** · Native launcher, setup, direct play and migration checks under Ubuntu 22.04 on WSL with a virtual display, software Vulkan and dummy audio. Physical GPU performance, audio output, controllers and Steam Deck remain unverified.
- **Updates** · Both launchers checked the live GitHub feed. On a private test feed, both rejected a damaged download, installed a valid newer build, restarted and preserved test data.

RecompLauncher desktop import, public matchmaking, remote invitations and online achievement sync remain unverified. Voice chat is unavailable. The optional chapters are unfinished prototypes.

## SHA-256 checksums

```text
3eecf32b6fba9cdb33b35d7b46b256a03f0fc0c91a9929a30ca7d00181f8c632  Hellboy-BPRD-Windows-x86_64.zip
847c5f34b141168a744a0e9cc6c04f38cab5384f696348ab1d5598d39ee53517  Hellboy-BPRD-Linux-x64.tar.gz
```

[Installation](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.1/docs/INSTALL.md) · [Controls](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.1/CONTROLS.md) · [Screenshots](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.1/README.md#in-game-options) · [Credits](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/blob/v0.1.1/docs/CREDITS.md) · [Report an issue](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/issues)

Built on [TGP482’s Xbox360XEXRecomp](https://github.com/TGP482/Xbox360XEXRecomp), with thanks to the RexLiveless and RecompLauncher teams.
