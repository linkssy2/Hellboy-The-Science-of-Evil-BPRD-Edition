# Hellboy · B.P.R.D. Edition for Windows x64

Extract the entire ZIP and open `Hellboy-BPRD-Windows-x86_64`. Keep **Hellboy Launcher.exe**, **Play Hellboy.exe**, `recomplauncher.json` and the three folders together. Use `assets` for your disc and optional chapters. The `game` folder holds the runtime and your local profile. The `support` folder contains the setup tools, bundled Python, launcher artwork, documentation and notices. The launcher uses .NET Framework 4.8.

## Install

1. Put your Hellboy Xbox 360 ISO in `assets`, or select the complete extracted disc folder containing `default.xex` in the launcher. The supported disc has media ID `67B56283`.
2. Open **Hellboy Launcher.exe** and choose **Install**. Confirm **Install** after verification. The first installation compiles game code from the disc on this PC and prepares the shaders. This can take several minutes.
3. When setup finishes, go back and select **Play**. The original ISO, game code and local shader caches are excluded from this ZIP.
4. For **Disposable Army** or **Out of Gas**, place your original prototype ZIP or raw LIVE package in `assets`. Use the **DLC** tab to install each chapter separately. In Hellboy choose **Single Player → Downloads**.

## Playing

Double-click **Play Hellboy.exe** to start a prepared game directly. It opens **Hellboy Launcher.exe** if setup is incomplete. Use the full launcher for settings, DLC and updates.

Use **Enter** to start, the arrow keys or **WASD** to navigate and **Esc** to go back or pause. **Options** in the game contains graphics, audio and keyboard settings. **F10** opens the RexLiveless Guide. Online functions require a network connection.

With Hellboy, **left-click** for a quick strike, press **F** for a heavy attack and press **E** or **Ctrl** to grab. **Middle-click** for a finisher when available.

Hold **right-click** to aim from the center of the screen. The reticle follows your mouse directly. **Left-click** to fire and release right-click to stop aiming. Change **Aim (Hold)** and **Attack / Fire** under **Options → Mouse & Keyboard** on page 3.

To change aiming speed, drag **Mouse Sensitivity** on page 1 of **Options → Mouse & Keyboard**, then select **Apply**. The default is 100%. You can also adjust it from the pause menu.

**Auto Aim** defaults to **Off** for mouse and keyboard. The ring highlights the nearest target. Use the small cross to aim. To enable mouse auto aim, switch it **On** below the sensitivity slider and select **Apply**. Controllers keep auto aim enabled.

On an ultrawide monitor, go to **Options → Graphics → Advanced** and set **Aspect Ratio** to **Display**.

## Updates

Close the game and open **Settings → Check for updates** in the standalone launcher. The launcher checks GitHub and GitLab. If a download stops, it can retry an identical verified copy from the other service. If a newer stable build is available, choose **Install** with the displayed version. The launcher downloads the Windows package, verifies it, installs it and restarts. Follow the preparation prompt if the new version requires a rebuild. RecompLauncher manages its own installations.

### Updating to 0.1.4

Close Hellboy and back up your installation. If RecompLauncher manages your copy, make a save backup and update through RecompLauncher.

- **From 0.1.3** use **Settings → Check for updates** when GitLab has the release. If that service is unavailable, use the manual steps below.
- **From 0.1.2 or 0.1.1** use a one-time manual upgrade. These launchers expect the older GitHub repository identity and may reject the new package. Close the launcher and download one Windows ZIP from [GitHub](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases) or [GitLab](https://gitlab.com/linkssy4/hellboy-the-science-of-evil-bprd-edition/-/releases). Verify its SHA-256 against the release checksums. Merge the extracted folder into your installation, replacing matching files. Keep `assets`, `game/hdd`, `game/settings.toml` and `support/launcher/preferences.ini`.
- **From 0.1.1** also select **Game files → Build shaders** after updating.
- **From 0.1** use a separate installation as described below.

### Moving manually or updating from Windows 0.1

The Windows 0.1 updater requires a one-time manual download. Close the game and both launchers. Back up the old installation and extract the entire new ZIP separately. Keep the new `game` folder and compiler intact.

**If your previous installation has a `game` folder**, copy your disc files and `dlc-packages` into the new `assets` folder. Leave the old `.hellboy-ready.json` behind. Copy `game/hdd`, `game/settings.toml` and `support/launcher/preferences.ini` to the same locations if present. Run **Install** to prepare the new game code, then verify your progress.

**If your previous installation has `out/build/release`**, follow these steps.

1. Close Hellboy and both launchers. Extract the new ZIP to a separate writable folder. Keep the previous installation as a backup.
2. Copy your disc files and `dlc-packages` from the old `assets` into the new `assets`. Leave the old `.hellboy-ready.json` behind. You can also select your original ISO during setup.
3. Run **Install** and **Verify files** in the new launcher. Close it before restoring your profile.
4. Copy `hdd` and `settings.toml` from the old `out/build/release` into `game`. Copy `out/launcher/preferences.ini` to `support/launcher/preferences.ini` if present. Keep your profile and account files private.

## Repair or move

- Put the entire installation on a local writable drive. If you move the installation to another PC, refresh game files and shaders in the launcher. Keep generated caches local to each PC.
- Use **Game files → Verify files** to check the installed disc and caches. For damaged files, select a verified source and use **Repair**. If setup reports a missing tool, extract the full ZIP again. Detailed compiler output is in `game/logs/compile.log`.
- To back up progress, close Hellboy and preserve `game/hdd` and `game/settings.toml`. The launcher stores its own preferences in `support/launcher/preferences.ini`.
- RecompLauncher uses the included `recomplauncher.json` and **Play Hellboy.exe** for setup and play. Optional DLC remains in the standalone launcher.
- See `support/licenses` and the license files beside the runtime, compiler and setup interpreter for third-party notices.
