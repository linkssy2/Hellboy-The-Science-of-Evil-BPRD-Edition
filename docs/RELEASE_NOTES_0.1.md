# B.P.R.D. Edition 0.1

[Project home](../README.md) · [Download 0.1](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/releases/tag/v0.1) · [Installation](INSTALL.md) · [Controls](../CONTROLS.md) · [Credits](CREDITS.md)

This first release supports **Windows x64**. Install it in its own writable folder. The launcher builds the game from the USA/Europe Xbox 360 disc, media ID `67B56283`. The base campaign works without a title update or DLC.

## Highlights

- Aim directly with your mouse. The small cross controls your shot while the ring marks the nearest target. Mouse Auto Aim defaults to Off. Controllers keep the original assistance.
- Configure graphics, speaker layout, mouse sensitivity and key bindings from the game's own menus. Use the FPS graph to see frame rate and frame time during play.
- Expand gameplay to fit 21:9 or 32:9 displays while keeping menus, HUD and movies in their original proportions.
- Add **Disposable Army** and **Out of Gas** separately through the launcher's **DLC** tab. Keep the original prototype packages for future installations.
- Open the RexLiveless Guide with **F10**. Play offline or sign in before earning an achievement to request sync. Signed-out unlocks stay on the local profile.

## What we checked

The Windows package installed from a clean folder using the bundled tools. A second setup reused the verified game module. We checked the campaign in **Double Trouble** with fresh and warm caches, installed both optional packs individually and entered **Final Cliffs** and **Lights and Action**. Gameplay checks used an instrumented Windows host with private profiles and the game module built by the packaged launcher.

The shader preparation work covered the openings of all 30 base missions and 10 prototype missions. It did not cover every encounter. The tested PC prepared 1,002 shaders and loaded 220 cached Direct3D 12 pipelines.

## Known limits

- New effects, graphics changes and driver updates can cause brief pauses. Synchronous shaders are the default. Async mode may temporarily omit effects.
- Matchmaking tests used two clients on one PC. Public matchmaking, remote invites and online achievement sync still need verification. Voice chat is unavailable.
- The two prototype chapters are unfinished content. The release checks cover selected routes. They do not establish a complete playthrough.
- Updates are manual. Back up your [saves and settings](INSTALL.md#saves-and-settings) before updating. This release has no native Linux package or verified Proton configuration.

## SHA-256 checksum

```text
ccec97e8e5c93a420730fc12fea26d9b272eecee3c0a860ec85e4bf3b4a25c8a  Hellboy-BPRD-Windows-x64.zip
```

[Report an issue](https://github.com/linkssy2/Hellboy-The-Science-of-Evil-BPRD-Edition/issues) with the mission, steps, operating system, GPU, graphics API and frame limit. Leave game files, saves, account folders and personal information out of reports.
