# B.P.R.D. Edition 0.1

[Project home](../README.md) · [Download 0.1](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases/tag/v0.1) · [Installation](INSTALL.md) · [Controls](../CONTROLS.md) · [Credits](CREDITS.md)

The refreshed **0.1** release adds **native Linux x86-64** alongside **Windows x64** and brings launcher updates to both platforms. The launcher builds the game from your USA/Europe Xbox 360 disc, media ID `67B56283`. No title update or DLC is required.

## Updating from earlier Windows builds

If the launcher sits beside an `out/` folder, follow the [one-time Windows upgrade](INSTALL.md#updating-an-existing-installation). The new ZIP contains one folder with the launcher, `recomplauncher.json`, `assets/`, `game/` and `support/`. The version stays at 0.1. Future builds appear under **Settings → Check for updates**. After you confirm, the standalone launcher downloads the right package, checks its SHA-256 and file manifest, installs it and restarts.

## Highlights

- Aim directly with your mouse. The small cross controls your shot while the ring marks the nearest target. Mouse Auto Aim defaults to Off. Controllers keep the original assistance.
- Configure graphics, speaker layout, mouse sensitivity and key bindings from the game's own menus. Use the FPS graph to see frame rate and frame time during play.
- Expand gameplay to fit 21:9 or 32:9 displays while keeping menus, HUD and movies in their original proportions.
- Add **Disposable Army** and **Out of Gas** separately through the launcher's **DLC** tab. Keep the original prototype packages for future installations.
- Open the RexLiveless Guide with **F10**. Play offline or sign in before earning an achievement to request sync. Signed-out unlocks stay on the local profile.

## What we checked

**Windows.** A fresh installation compiled the game with bundled tools. A second setup reused the verified game module. We verified the new save and settings paths with a private test profile and both prototype chapters. Gameplay checks used an instrumented host with private profiles and locally built game modules. We loaded **Double Trouble**, **Final Cliffs** and **Lights and Action**.

**Linux.** We tested the native build on Ubuntu 22.04 under WSL with a virtual X11 display, software Vulkan (llvmpipe) and dummy audio. Testing covered ISO installation, the Vulkan shader cache, the GTK launcher, both DLC installers, the opening of Chapter 1, pause and the Guide. Physical GPU performance, audio output, controllers and Steam Deck remain unverified.

**Updates.** Both launchers checked the live GitHub feed. A private test feed offered a newer build for each platform. Both launchers rejected a corrupted download, installed a valid one, restarted and reported the new version as current. Test saves, settings and user files were preserved.

The shader preparation work covered the openings of all 30 base missions and 10 prototype missions. It did not cover every encounter. The tested PC prepared 1,002 shaders and loaded 220 cached Direct3D 12 pipelines.

## Known limits

- New effects, graphics changes and driver updates can cause brief pauses. Synchronous shaders are the default. Async mode may temporarily omit effects.
- Matchmaking tests used two clients on one PC. Public matchmaking, remote invites and online achievement sync still need verification. Voice chat is unavailable.
- The two prototype chapters are unfinished content. The release checks cover selected routes. They do not establish a complete playthrough.
- Native Linux requires Vulkan 1.3. See the [Linux requirements](INSTALL.md#native-linux-setup). Proton has not been tested.

## SHA-256 checksums

```text
7be75fe8eb4e2ee2ae19ea57d26068747e0448895f1ac70dd69818bd43430818  Hellboy-BPRD-Windows-x64.zip
fe2644b7b89fb45feb33a608576442097bef351cac6f95fcc5a22f27b3c67c28  Hellboy-BPRD-Linux-x86_64.tar.gz
```

[Report an issue](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/issues) with the mission, steps, operating system, GPU, graphics API and frame limit. Leave game files, saves, account folders and personal information out of reports.
