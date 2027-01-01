# Hellboy B.P.R.D. Edition 0.1.4

## Changes

- The Windows and Linux launchers check GitHub and GitLab together and offer the newest compatible stable version once. If one service is unavailable, the other can supply the update. Conflicting package sizes or SHA-256 values block installation.
- Windows can retry an interrupted download from a verified mirror. Setup and graphics settings now support installation folders with accented characters.
- Linux ships as a single AppImage. Pick a writable data folder independently of the image. A missing drive prompts you to reconnect it or choose another location.
- RecompLauncher can start a prepared game directly and edit frame limit, V-Sync and MSAA. The manager handles updates. Linux keeps its four save backup slots in the original order under the manager’s data folder.

## Install or update

Choose **Hellboy-BPRD-Windows-x86_64.zip** or **Hellboy-BPRD-0.1.4-Linux-x86_64.AppImage**. Verify the file against `SHA256SUMS.txt`. The source ZIP is for developers. First setup requires your own supported Xbox 360 disc image or extracted disc, media ID `67B56283`. Both prototype chapters remain optional.

Back up saves first. Keep the previous copy until you can resume your campaign.

- **Windows 0.1.3** can install the update from GitLab. After restart, select **Game files → Build shaders** to prepare the game again. Earlier Windows versions require a manual upgrade.
- **Linux** archive users need a one-time manual switch to the AppImage. Mark it executable and select a writable data folder. Restore the old disc files, saves and settings there and prepare the game.
- **RecompLauncher** users should back up in the manager, update there and complete setup. On Linux restore the backup to the new data folder through the manager.

See the [installation and migration guide](INSTALL.md#updating-an-existing-installation) for detailed steps.
