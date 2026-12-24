# Hellboy: The Science of Evil — B.P.R.D. Edition

Play **Hellboy: The Science of Evil** natively on Windows or Linux with a mouse and keyboard or a controller. This unofficial PC port uses [TGP482’s Xbox360XEXRecomp](https://github.com/TGP482/Xbox360XEXRecomp). Both launchers support the optional prototype chapters **Disposable Army** and **Out of Gas**.

**[Download 0.1.1](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases/tag/v0.1.1)** · **[Upgrade from 0.1](docs/INSTALL.md#updating-an-existing-installation)** · **[Installation](docs/INSTALL.md)** · **[Controls](CONTROLS.md)** · **[Release notes](docs/RELEASE_NOTES_0.1.1.md)** · **[Credits](docs/CREDITS.md)**

**New in 0.1.1** · Linux now includes **Play Hellboy.sh** for direct play. Windows has a smaller launcher and runs RecompLauncher commands through **Play Hellboy.exe**. Both packages keep setup tools and artwork under `support/`.

[![Hellboy swings the Right Hand of Doom on the forest path in Singing Gates](docs/images/gameplay.png)](docs/images/gameplay.png)

*Singing Gates, Chapter 2, Act 2. Captured at 1280 × 720 on Windows.*

> [!IMPORTANT]
> **Bring your own Xbox 360 disc image or extracted disc.** The supported USA/Europe disc has media ID `67B56283`. No title update or DLC is required. The launcher builds the game on your PC. The download contains no playable game data.

## Start playing

| Download 0.1.1 | Setup, DLC and updates | Direct play after setup |
| --- | --- | --- |
| [Windows x64 · ZIP](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases/download/v0.1.1/Hellboy-BPRD-Windows-x86_64.zip) | **Hellboy Launcher.exe** | **Play Hellboy.exe** |
| [Native Linux x86-64 · tar.gz](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases/download/v0.1.1/Hellboy-BPRD-Linux-x64.tar.gz) | **Hellboy.sh** | **Play Hellboy.sh** |

Windows supports Direct3D 12, Direct3D 11 and Vulkan. Native Linux requires Vulkan 1.3. See [system requirements](docs/INSTALL.md#what-you-need), [SHA-256 checksums](docs/RELEASE_NOTES_0.1.1.md#sha-256-checksums) and [all releases](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases).

> [!IMPORTANT]
> **Already on 0.1?** Download 0.1.1 manually once. [Choose the upgrade steps for your installation](docs/INSTALL.md#updating-an-existing-installation) before copying any files.

1. Extract the entire archive into a writable folder. Keep the launcher and its subfolders together.
2. Put your ISO in `assets/`. For an extracted disc, use **Game files** to select the folder containing `default.xex`.
3. Select **Install** to check your files. Select **Install** again after verification. The launcher compiles the game and prepares shaders. First setup takes several minutes.
4. Choose **Play** and press **Enter** at the title screen. Back up existing saves before starting a new campaign.

| Windows launcher | Linux launcher |
| --- | --- |
| [![Windows launcher](docs/images/launcher.png)](docs/images/launcher.png) | [![Linux launcher](docs/images/launcher-linux.png)](docs/images/launcher-linux.png) |

## Upgrading from 0.1

Close Hellboy and the launcher. Back up your installation and extract 0.1.1 separately. Keep your backup until you have checked your progress.

| Current installation | How to upgrade |
| --- | --- |
| [Windows with `game/`](docs/INSTALL.md#windows-with-a-game-folder) | Copy only **Hellboy Launcher.exe**, **Play Hellboy.exe**, `recomplauncher.json` and `support/` into your current folder. Merge `support/`. Leave `game/` and `assets/` untouched to avoid a rebuild. |
| [Windows with `out/build/release/`](docs/INSTALL.md#windows-with-an-out-folder) | Prepare your disc in the new folder, then copy your profile and settings into `game/`. |
| [Linux](docs/INSTALL.md#linux-from-01) | Copy your disc files, DLC, profile and settings into the new folder. Run `./Hellboy.sh --prepare` there. |

For future versions, close the game and choose **Settings → Check for updates**. Confirm the offered update and the launcher downloads the matching package, verifies it, installs it and restarts. RecompLauncher handles updates for installations it manages.

See the [installation guide](docs/INSTALL.md) for supported media, saves and troubleshooting.

## Optional chapters

[![The launcher's DLC tab with separate entries for Disposable Army and Out of Gas](docs/images/dlc.png)](docs/images/dlc.png)

Have either prototype? Place the original ZIP or raw LIVE file in `assets/`. Open the launcher's **DLC** tab and choose **Install** next to the chapter. In the game, select **Single Player → Downloads**. Install either chapter independently or keep both.

- **Disposable Army** starts in *Base Camp*. Left-click to shoot. Hold **Shift** while firing to use both hands.
- **Out of Gas** starts in *Blame and Responsibility*. Press **E** to grab and **F** to slam an enemy for health.

## In-game options

Open **Options** from the main menu or pause screen. Select a screenshot for the full view.

<table>
<tr>
<td width="50%"><a href="docs/images/graphics.png"><img src="docs/images/graphics.png" alt="Graphics options with Direct3D 12 and a 60 FPS cap"></a><br><strong>Graphics</strong><br>Set resolution, render scale, frame limit, VSync and filtering. Turn on the FPS graph to track frame time.</td>
<td width="50%"><a href="docs/images/advanced.png"><img src="docs/images/advanced.png" alt="Advanced graphics controls for aspect ratio, field of view, MSAA and shadows"></a><br><strong>Advanced graphics</strong><br>Choose a wider view, adjust anti-aliasing and shadow resolution, or switch shader compilation modes.</td>
</tr>
<tr>
<td width="50%"><a href="docs/images/keyboard-mouse.png"><img src="docs/images/keyboard-mouse.png" alt="Mouse and keyboard settings with sensitivity and Auto Aim"></a><br><strong>Mouse &amp; Keyboard</strong><br>Change aiming speed, toggle mouse auto aim and rebind actions across three pages.</td>
<td width="50%"><a href="docs/images/audio.png"><img src="docs/images/audio.png" alt="Audio settings and speaker layout"></a><br><strong>Audio</strong><br>Adjust the mix and choose Auto, Mono, Stereo, 5.1 or 7.1 output.</td>
</tr>
</table>

### Aim and fight

Hold **right-click** to aim. The small cross follows the mouse. The red ring marks the nearest target. **Left-click** to shoot at the cross and release right-click to stop aiming. Cover can block a shot. **Auto Aim** defaults to **Off** for mouse and keyboard. Controllers keep the original aim assist.

In melee, **left-click** for a quick strike, press **F** for a heavy attack, **E** to grab and **middle-click** for a finisher. Use a controller to switch prompts and hide the pointer. Move the mouse in a menu to bring it back. See [all controls](CONTROLS.md).

### Set up an ultrawide display

Choose a resolution that matches your monitor. Under **Graphics → Advanced**, set **Aspect Ratio** to **Display** and apply the change. Gameplay expands up to 32:9. The book menus, HUD and movies keep their original proportions. Adjust **Field of View** from 75% to 125% to fine-tune the camera.

### Co-op and achievements

Press **F10** or the controller **Guide** button to open RexLiveless. The Guide tracks 31 achievements worth 1,000G. You can play offline. To request achievement sync, sign in before unlocking an achievement.

For co-op, sign in on separate PCs and choose **Multiplayer → Xbox Live**. One player selects **Create Match → Public** and the other uses **Quick Match** or **Custom Match**. Both players confirm **Ready** in the lobby.

Tests covered two local clients. Public matchmaking, remote invitations and online achievement sync remain unverified. Voice chat is unavailable.

## Testing and feedback

Shader preparation draws on captures from all 30 campaign mission starts and 10 prototype mission starts. Supported Direct3D 12 devices also prepare known pipelines. New effects and driver changes can still cause brief pauses. See [what we tested for 0.1.1](docs/RELEASE_NOTES_0.1.1.md#what-we-checked).

[Report an issue](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/issues) with the build version, operating system, GPU, graphics API, frame cap, mission and steps to reproduce. Include a screenshot or short clip if possible. Keep disc files, saves and account data private.

## Credits

- **Krome Studios** developed the original game and **Konami** published it. **Mike Mignola** created Hellboy.
- **[TGP482](https://github.com/TGP482)** created [Xbox360XEXRecomp](https://github.com/TGP482/Xbox360XEXRecomp), the foundation of this port.
- **[SolarCookies](https://github.com/SolarCookies/RexLiveless), [masterspike52](https://github.com/masterspike52/RexLiveless) and the RexLiveless contributors** developed the Guide and community service client.
- **[elripalda](https://github.com/elripalda/RecompLauncher)** created RecompLauncher. See [credits and third-party notices](docs/CREDITS.md) for the other projects used here.

Developers can follow the [source build guide](docs/BUILD.md) and [external dependency list](third_party/SOURCE_REQUIRED.md). B.P.R.D. Edition is an independent fan project.
