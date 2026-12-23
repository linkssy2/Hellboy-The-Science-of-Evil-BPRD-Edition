# Hellboy: The Science of Evil — B.P.R.D. Edition

## Native Linux x86-64

Extract the entire archive into a writable folder on a Linux filesystem that allows program execution. Use a desktop Linux distribution with glibc 2.35 or newer, an x86-64-v2 capable CPU, a Vulkan driver, Python 3.10 or newer and GTK 3 with PyGObject. On Ubuntu 22.04 the launcher packages are `python3`, `python3-gi` and `gir1.2-gtk-3.0`. The native compiler is included. Keep the folder together when moving the installation.

1. Place your own Hellboy Xbox 360 ISO or complete extracted disc folder in `assets/`. The supported disc has title ID `4B4E07D3` and media ID `67B56283`.
2. Run `./Hellboy.sh` and choose **Install**. You can also select your ISO or extracted folder under **Game files**.
3. Once verified, choose **Install** again. Allow several minutes for first-time compilation and Vulkan shader preparation. Keep enough free space for the extracted disc (about 5 GB) and temporary compiler files.
4. Choose **Play**. Use the game's Options menu for input, graphics and audio. Use the arrow keys and Enter, a controller or the mouse in the launcher. Escape or B goes back.

## Optional DLC

Place your own Disposable Army or Out of Gas prototype ZIP or raw LIVE package in `assets/`. Open **DLC**, choose **Refresh** if needed and select **Install** for the chapter you want. The base game works without either chapter.

## Updates and recovery

Choose **Settings → Check for updates**. If a newer stable Linux release is available, **Install update** downloads it from GitHub, verifies it and restarts the launcher. RecompLauncher manages its own updates. If prompted to prepare again, open **Game files**, select **Refresh** and choose **Prepare game** to rebuild from your installed files.

Use **Verify files** to check installed files. Select your original source to repair damaged files. Repair saves replaced files under `assets/.hellboy-backup-*`. **Build shaders** regenerates the local shader cache. Back up `game/hdd/` for saves and profile data, `game/settings.toml` for game settings and `out/launcher/linux.json` for launcher preferences. Logs are in `game/logs/`.

## Terminal setup

GTK is optional for these commands. Run them from the extracted folder.

```sh
./Hellboy.sh --prepare --game "/path/to/disc.iso"
./Hellboy.sh --check
./Hellboy.sh --play
./Hellboy.sh --check-updates
```

Omit `--game` to use installed files or find your disc in `assets/`. For optional chapters use `./Hellboy.sh --install-dlc --army "/path/to/army.zip" --gas "/path/to/gas.zip"` with one or both paths. Use `./Hellboy.sh --help` for the full list.

This unofficial project ships without the game disc, translated game module, DLC or shader caches. See `licenses/` for included third-party notices.
