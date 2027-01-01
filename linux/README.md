# Hellboy for Linux x86-64

Use a writable drive that permits execution, glibc 2.35 or newer, an x86-64-v2 CPU, a Vulkan driver, Python 3.10 or newer and GTK 3 with PyGObject. On Ubuntu 22.04 install `python3`, `python3-gi` and `gir1.2-gtk-3.0`. The compiler is included. Allow 8 GiB for the disc and build files.

## First launch

1. Verify the download against the published SHA-256. In a terminal in the download folder, run `chmod +x Hellboy-BPRD-0.1.4-Linux-x86_64.AppImage`. Double-click the AppImage or start it from that terminal. Without FUSE, append `--appimage-extract-and-run` before any other arguments.
2. Choose **Install**. Under **Game files**, choose **Install folder** to select a writable drive, including a mounted Steam Deck SD card. Review the target folder and available space. You can change this later in **Settings**. Changing folders leaves your existing installation in place. To reconnect a missing drive, mount it again and choose **Retry**. **Reset to default** returns to internal storage.
3. Choose your own Xbox 360 ISO or a complete extracted disc folder. You can also place it in the install folder's `assets/` and choose **Refresh**. Supported disc IDs are title `4B4E07D3` and media `67B56283`.
4. After verification, select **Install**. Allow several minutes for compilation and Vulkan shader preparation. Then choose **Play**. Use **Options** in the game for input, graphics and audio. In the launcher, use the mouse, a controller or the arrow keys and Enter. Escape or B goes back.

Standalone data defaults to `$XDG_DATA_HOME/Hellboy-BPRD` or `~/.local/share/Hellboy-BPRD`. Folder choices are saved in `$XDG_CONFIG_HOME/Hellboy-BPRD/install.json` or `~/.config/Hellboy-BPRD/install.json`. Set `HELLBOY_DATA` to an absolute path for a one-off override. RecompLauncher's `RECOMPLAUNCHER_DATA` takes priority. Keep data outside the image and preserve the hidden install marker when backing up your drive.

## Updating and recovery

- **RecompLauncher** manages updates. Before moving from 0.1.3 or earlier, back up your saves with the manager. The four slots for progress, profile, achievements and settings now use the manager's data folder in the same order. Complete setup, restore the backup and check your campaign. Keep the old installation until everything is confirmed.
- **Standalone archive users** need a one-time manual download of the AppImage. Back up your old folder and close the game and launcher. Use a separate install folder. Copy the contents of your old `assets/` including DLC, excluding `.hellboy-ready.json`, into the new `assets/`. Copy `game/hdd/`, `game/settings.toml` and `support/launcher/linux.json` to matching locations if present. For 0.1 launcher preferences use `out/launcher/linux.json` as the source. Leave old host binaries and generated files behind. Choose **Game files**, **Refresh** and **Prepare game**, then check saves and DLC.
- **Later standalone updates** use **Settings → Check for updates** to check GitHub and GitLab. If a newer stable release is available, open the verified release page, download the matching Linux AppImage and verify its SHA-256. Close the game, back up your data, mark the new AppImage executable and start it with the same data folder. Prepare again if prompted. Retain the previous AppImage and backup until your campaign is confirmed.

**Verify files** checks installed data. Select the original source for **Repair**, which saves replaced files under `assets/.hellboy-backup-*`. **Build shaders** recreates the local shader cache. Logs are in `game/logs/`.

## Optional DLC

Place your own Disposable Army or Out of Gas prototype ZIP or raw LIVE package in `assets/`. Open **DLC**, choose **Refresh** if needed and select **Install** for the chapter you want. The base game works without either chapter.

## Terminal commands

GTK is optional for terminal use. Direct play starts an already prepared game.

```sh
game=./Hellboy-BPRD-0.1.4-Linux-x86_64.AppImage
"$game" --prepare --game "/path/to/disc.iso"
"$game" --check
"$game" --play
"$game" --check-updates
```

Omit `--game` to use installed files or find your disc in `assets/`. For optional chapters use `"$game" --install-dlc --army "/path/to/army.zip" --gas "/path/to/gas.zip"` with one or both paths.

This unofficial release contains no game disc, translated game module, DLC or shader caches. See `support/licenses/` in the extracted AppImage for third-party notices.
