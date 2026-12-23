# Hellboy · B.P.R.D. Edition for Windows x64

Extract the entire ZIP to a new writable folder. Keep the folder structure intact. The setup tools and Python runtime are included. The launcher uses .NET Framework 4.8.

## Install

1. Put your Hellboy Xbox 360 ISO in `assets`, or select the complete extracted disc folder containing `default.xex` in the launcher. The supported disc has media ID `67B56283`.
2. Open **Hellboy Launcher.exe** and choose **Install**. Confirm **Install** after verification. The first installation compiles game code from the disc on this PC and prepares the shaders. This can take several minutes.
3. When setup finishes, go back and select **Play**. The original ISO, game code and local shader caches are excluded from this ZIP.
4. For **Disposable Army** or **Out of Gas**, place your original prototype ZIP or raw LIVE package in `assets`. Use the **DLC** tab to install each chapter separately. In Hellboy choose **Single Player → Downloads**.

## Playing

Use **Enter** to start, the arrow keys or **WASD** to navigate and **Esc** to go back or pause. **Options** in the game contains graphics, audio and keyboard settings. **F10** opens the RexLiveless Guide. Online functions require a network connection.

With Hellboy, **left-click** for a quick strike, press **F** for a heavy attack and press **E** or **Ctrl** to grab. **Middle-click** for a finisher when available.

Hold **right-click** to aim from the center of the screen. The reticle follows your mouse directly. **Left-click** to fire and release right-click to stop aiming. Change **Aim (Hold)** and **Attack / Fire** under **Options → Mouse & Keyboard** on page 3.

To change aiming speed, drag **Mouse Sensitivity** on page 1 of **Options → Mouse & Keyboard**, then select **Apply**. The default is 100%. You can also adjust it from the pause menu.

**Auto Aim** defaults to **Off** for mouse and keyboard. The ring highlights the nearest target. Use the small cross to aim. To enable mouse auto aim, switch it **On** below the sensitivity slider and select **Apply**. Controllers keep auto aim enabled.

On an ultrawide monitor, go to **Options → Graphics → Advanced** and set **Aspect Ratio** to **Display**.

## Updates

Close the game and open **Settings → Check for updates** in the standalone launcher. If a newer stable build is available, choose **Install** with the displayed version. The launcher downloads the Windows package, verifies it, installs it and restarts. Follow the preparation prompt if the new version requires a rebuild. RecompLauncher manages its own installations.

If Settings has no **Check for updates** button, download this refreshed Windows ZIP once. Both builds are labeled 0.1. Close the game and launcher, back up the files below, then extract the ZIP into your installation and replace matching files. Keep your own `assets` and profile folders. Open **Game files**, let the launcher detect the installed disc and select **Install** to rebuild the local game code. Then run **Verify files**.

## Repair or move

- Put the entire installation on a local writable drive. If you move the installation to another PC, refresh game files and shaders in the launcher. Keep generated caches local to each PC.
- Use **Game files → Verify files** to check the installed disc and caches. For damaged files, select a verified source and use **Repair**. If setup reports a missing tool, extract the full ZIP again. Detailed compiler output is in `out/build/release/logs/compile.log`.
- To back up progress, close Hellboy and preserve `out/build/release/hdd` and `out/build/release/settings.toml`. Keep account files private. The launcher stores its own preferences in `out/launcher/preferences.ini`.
- RecompLauncher can use the included `recomplauncher.json`. Optional DLC remains in the standalone launcher.
- See `licenses` and the license files beside the runtime, compiler and setup interpreter for third-party notices.
