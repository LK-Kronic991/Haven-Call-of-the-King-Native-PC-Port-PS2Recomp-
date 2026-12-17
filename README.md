# Haven: Call of the King - native PC port

A fan-made Windows version of **Haven: Call of the King** (PlayStation 2, US), made with static recompilation using [PS2Recomp](https://github.com/ran-j/PS2Recomp).

**You need your own copy of the game.** No game files are here or in the downloads. The launcher builds the game on your PC from your own disc image.

![The launcher](docs/launcher.png)

## Install

1. Get `HavenPC-v….zip` from [Releases](https://github.com/LK-Kronic991/Haven-Call-of-the-King-Native-PC-Port-PS2Recomp-/releases/latest) and unpack it somewhere simple, like `C:\Games\Haven` (not Program Files, plain English letters).
2. Start `HavenLauncher.exe`.
3. Drop your disc image (`.iso`) on the window and press **Install**. This took about 8 minutes on a fast 20-thread laptop; slower PCs take longer.
4. Press **PLAY**.

Windows may warn about an unknown program, because the launcher is not signed. New versions show up in the launcher by themselves. It asks GitHub when it starts; you can turn that off under Tools.

### What you need

- The US version, `SLUS-20517`, as a disc image. Other versions are not supported.
- 64-bit Windows 10 (1803 or newer) or Windows 11
- A graphics card with OpenGL 4.3
- About 7 GB of free space while installing

## What it adds

- Up to 4K, widescreen and ultrawide with the HUD kept in shape
- 60 FPS, with optional frame generation for faster screens
- Anti-aliasing, render scale, extra lighting effects, longer view distance
- HDR (new, not tested on many screens yet)
- Keyboard and mouse, PlayStation and Xbox controllers, rumble
- Steam Controller: press **Add to Steam** under Tools, then start Haven from your Steam library
- Saves as normal files, and saves that remember your exact spot

The game has been played through to the end. Known problem: a pause of just under a second when a save loads.

https://github.com/user-attachments/assets/494d8e04-0a74-47e3-b365-c9516e48f217

https://github.com/user-attachments/assets/2bb6312c-d74c-462e-ae77-cd808c22e5e3

## Problems

Open an [issue](https://github.com/LK-Kronic991/Haven-Call-of-the-King-Native-PC-Port-PS2Recomp-/issues) and attach `logs\game.log` (Tools, Open game log), or `workspace\setup.log` if installing failed. Look through the file first: it can show folder names from your PC. Please don't post or ask for game files.

## Source code and licence

The source of every release is next to its download. The port is under the [GPL v3](LICENSE), like PS2Recomp, which it is built on. How to build it: [BUILDING.md](BUILDING.md). Included tools and libraries keep their own licences, listed in `kit\licenses`.

Not linked to or approved by the makers or owners of the game. Haven: Call of the King belongs to its owners.
