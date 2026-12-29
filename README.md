# Gears of War: Judgment for PC

![Gears of War: Judgment running on Windows with path tracing](docs/screenshot.jpg)

**Gears of War: Judgment for Xbox 360, running natively on Windows, with experimental versions for Linux and macOS.**

The game's own program is translated to C++ ahead of time and compiled into a normal program, so it is not an emulator running the
game code. On top of that come path tracing, DLSS, FSR and XeSS, frame generation, HDR, ultrawide, up to 4K, real keyboard and
mouse input, an unlocked frame rate and many fixes. See [docs/FEATURES.md](docs/FEATURES.md).

> **This repository and its releases contain no game data.** You need your own copy of
> Gears of War: Judgment for the Xbox 360.

**Status: early release.** The single-player campaign boots and plays, but testing so far has
mostly covered the early part of it. Multiplayer and online features are not supported. Please read
[Known issues](#known-issues) before reporting a problem.

## Download and play

1. Open the **[Releases](../../releases)** page of this repository and download the latest
   `GearsOfWarJudgment-PC-<version>.zip`.
2. Unzip it into a folder you can write to (not `Program Files`). It contains two programs:
   - **`Launcher.exe`** and the `launcher` folder: settings, key bindings and **Play**.
   - **`GearsOfWarJudgment.exe`**: the game, one self-contained file. It also starts on its own.
3. Have your game files ready: the folder from your own disc that contains `default.xex` and the
   `GearGame` folder. Only the retail version is supported (title ID `4D530A26`).
4. Double-click `Launcher.exe`, choose that game folder and press **Play**. The folder is
   remembered, so you are only asked once. (If you put the game exe inside the game folder, or the
   game folder next to it, nothing is asked.)

That is all: no installer, nothing else to download, no extra runtime. The first start takes a few
seconds longer because the exe unpacks its files into `%LOCALAPPDATA%\GearsOfWarJudgmentPC\bin`.
Your settings, saves and logs are kept in the folder you put the exe in.

The launcher has quality level, resolution, frame limit, texture filtering, anti-aliasing, FSR, key
bindings, mouse sensitivity, language and more. In the game **Insert** opens a menu with the settings
that work at once.

### Requirements

- Windows 10 or 11, 64-bit
- A DirectX 12 graphics card. The quality is chosen from your card automatically
  (see [Quality](docs/FEATURES.md#automatic-quality)). It was developed and tested on an
  NVIDIA RTX 5070 Ti and **nothing else**; AMD, Intel and handheld GPUs use the same code but are
  untested.
- 8 GB of RAM or more (the game itself uses about 3 to 4 GB). The game files are roughly 7 GB; the
  cache adds a few hundred MB.
- A reasonably fast CPU: at 720p the processor is the limit, at 4K the graphics card.

### Linux

> **Experimental.** Tested on one computer. Crashes, wrong graphics and low frame rates are possible, and other graphics cards and
> distributions may not work at all.

The same launcher and game in one file, `GearsOfWarJudgment-<version>-x86_64.AppImage`. Make it executable, start it, choose
your game folder and press **Play**.

- It needs a graphics card with a current Vulkan driver and a distribution with glibc 2.39 or newer (Ubuntu 24.04, Fedora 40, Arch).
  It was played on an AMD card with Mesa's RADV driver; other cards are untested.
- There is a package for ARM too (`aarch64`). It was built and starts, but nobody has played it yet.
- Settings, saves and logs are in the folder `data` next to the file, or in `~/.local/share/GearsOfWarJudgment` if nothing
  can be written there.
- The first start compiles the shaders of the whole game in the background. A line at the bottom of the picture shows how far
  it is, and you can play meanwhile.
- The renderer is Vulkan. It has SMAA, FSR 1, the frame limiter, the overlay and the menu. DLSS, XeSS, the newer FSR
  versions, frame generation, HDR and ray tracing are only in the Windows version.

### macOS

> **Experimental.** Tested on one MacBook Air M1. Crashes, wrong graphics and low frame rates are possible, and other Macs may not
> work at all.

For Apple silicon with macOS 13.3 or newer: `GearsOfWarJudgment-<version>-macos.dmg`. Open it, drag the app into your
Applications folder, start it, choose your game folder and press **Play**.

- The app is not signed with an Apple developer certificate, so macOS asks the first time: *System Settings > Privacy &
  Security > Open Anyway*.
- It is a native ARM program with the Vulkan renderer on top of Metal (MoltenVK), and has the same picture options as on Linux.
- It was played on a MacBook Air M1 only, at 720p with about 40 to 60 frames per second. 1440p is for faster Macs.
- The first start prepares the shaders in the background, for about 20 minutes on an M1. A MacBook has no Insert key, so use the
  launcher for the settings.

## What is in it

| | |
|---|---|
| **Keyboard and mouse** | Real keyboard and mouse input into the game's own controls (no gamepad emulation in play), fully rebindable, with raw mouse look: no smoothing, no acceleration, frame-rate independent. Menus work with the mouse and show keyboard prompts. Xbox and other controllers work too. |
| **Frame limiter and unlock** | Default 60 fps with evenly spaced frames. Set **Frame limit: Unlocked** in the launcher for a fully unlocked frame rate (it also turns vsync off). **F8** switches the limiter off and on in game. The game's own 62 fps cap is lifted when unlocked. |
| **Launcher** | Every setting and key binding in one window, with **Play**. It shows **Update** when a new release is out and installs it; settings and saves stay. **Check for new versions** on the General page turns that off. |
| **In-game menu** | **Insert** opens it: frame limit, upscaler, sharpness, film grain, HDR, ray tracing, low latency, mouse, sound. A change shows at once and is saved. |
| **Performance overlay** | **F12** shows frame rate and frame time; pressed again it adds 1% and 0.1% lows and a frame time graph. |
| **Up to 4K** | The game can draw at 720p (original), 1440p or 4K, with correct colours at each. |
| **Ultrawide** | 21:9, 32:9 and 16:10 screens are filled with more of the world, not a stretched or cropped picture. The HUD keeps its shape. |
| **DLSS, FSR 4 / 3.1, XeSS** | Rebuilds a 1440p or 4K picture from 720p. *Auto* takes the best one for your card. |
| **Frame generation** | DLSS 2x, 3x and 4x on GeForce RTX, FSR on every card, timed to the game's own motion and the refresh rate. |
| **Reflex, Anti-Lag 2, XeLL** | 13.5 ms from input to finished picture instead of 44 ms at 60 FPS. |
| **HDR** | Fire, sparks and lamps use the brightness of an HDR screen. |
| **Ray tracing** | Global illumination, reflections, shadows, ambient occlusion, glass and water, and rooms lit by fire and gunshots, on any card with hardware ray tracing. *Path traced* works out all light live, without the painted light of the levels. **F7** compares. |
| **Neural rendering** | Experimental DLSS 5, with your own NVIDIA file. |
| **SMAA + FSR 1** | For integrated graphics, or when the upscaler is off. |
| **Lighter Low level** | Only on the **Low** quality level, the engine's heaviest effects (dynamic lights and shadows, decals, bloom, depth of field, ambient occlusion and similar) are turned off to help weak graphics cards and handhelds. Medium and High are never touched, and the game folder is not modified. It can be switched off in the launcher. |
| **Automatic quality** | Low / Medium / High chosen from your GPU, lowered for the next launch if 60 fps is not held. |
| **Shaders compiled ahead** | The first start compiles the shaders of the whole game and shows its progress, so they do not stutter in play. You can start playing at once and let it finish in the background. |
| **Cleaner image** | Film grain, motion blur and the game's own FXAA are off by default; community resolution-scaling fix applied. |
| **Saves** | Checkpoint saving and loading across restarts works. |

Everything is explained in detail, with every setting name, in **[docs/FEATURES.md](docs/FEATURES.md)**.

## Controls

Keyboard and mouse play goes straight into the game's own input system: it receives real key and
mouse events, so its aiming, cover and weapon logic behave exactly as with a controller. A
controller still works too (Xbox pads, and anything SDL recognises); the game switches between them
as you use them.

| Action | Default keys |
|---|---|
| Move | **W A S D** |
| Look and aim | **Mouse movement** |
| Fire / aim down the sights | **Left mouse button** / **Right mouse button** (hold) |
| Cover, vault, roll, sprint (hold) | **Space** |
| Pick up weapons and ammo, revive, use | **E** |
| Crouch | **Left Ctrl** or **C** |
| Melee, execute a downed enemy | **F** or **V** |
| Reload (hold to rev the chainsaw) | **R** or mouse button 4 |
| Zoom | **T** or middle mouse button |
| Swap weapons | **1**, or the **mouse wheel** |
| Grenade | **2** |
| Weapon slots | **3**, **4** |
| Look at a point of interest | **Q** |
| Tactical command | **H** |
| Walk (slow) | **Z** |
| Pause | **Escape** |
| Scoreboard | **/** |

Every one of these can be changed in the launcher (the **Controls** page: click an
action, then press the new key or mouse button; right-click adds a second key) or by hand in
`config/gowj.toml`, for example `bind_reload = "R,ThumbMouseButton"`. The list of setting names is
in the file's Controls section. **Insert** (menu), **F12** (overlay), **F7** (ray tracing), **F10** (two pictures, without and with ray tracing), **F8** (frame limit), **F5** and **F6**
(mouse sensitivity) and **F1** (release the mouse) are taken. A key can only do one thing: a key used elsewhere moves to the
action you give it.

**In menus** the game has no cursor, so the mouse drives the selection: scroll the **wheel** to move
up and down, **move the mouse** to step in that direction, **left click** to accept and **right
click** to go back. **Enter** accepts, **Backspace** goes back and **Escape** is Start. The button
prompts follow the device you use: your own keys, Xbox buttons, or PlayStation buttons with a DualShock or
DualSense. The pictures in the game change at once, the menus at the next start (setting `gowj_prompts`: auto,
keyboard, controller or playstation).

## Known issues

- **On Windows only tested on one PC** (Ryzen 7 5800X3D, RTX 5070 Ti, Windows 11). AMD and Intel graphics and
  handheld PCs are untested. They should pick lower quality settings automatically, but expect
  rough edges and please report what you see.
- **The processor is often the limit.** About 80 to 220 fps unlocked without ray tracing on a Ryzen 7 5800X3D, depending on the scene; a slower CPU gives less.
- **For an unlocked frame rate, set Frame limit to Unlocked in the launcher or the menu.** F8 in game
  does not turn off vsync, so it may stay at half your monitor's refresh rate.
- **Unlocked can stutter or tear** without a G-Sync or FreeSync monitor. Use the 60 fps limit if so.
- **The first start takes longer**, because the shaders of the whole game are compiled then: about two minutes on a
  Ryzen 7 5800X3D, longer with fewer cores. You can play at once if you like. It happens again after a driver update. The cache lives in `%LOCALAPPDATA%\GearsOfWarJudgmentPC\cache` and can be several hundred MB.
- **Small hitches in busy scenes**, about one frame in 200.
- **Single-player campaign only.** Multiplayer and Xbox Live features are not available.
- **Some help texts name controller buttons** when you play with the keyboard. Films are skipped with **Tab**.
- **Menus have no mouse cursor.** The game was not designed for one; the mouse moves the selection.
- Thin, distant geometry (antennas, wires) can shimmer without DLSS, FSR or XeSS.
- **Path tracing is heavy.** Scenes with many fires cost the most: the burning square of the convoy ran at about 60 fps
  instead of 90 at 4K from 720p, with drops to about 40 (RTX 5070 Ti). *High* costs less, and **F7** switches it off.
- The game renders at 720p by default. 1440p and 4K need a fast graphics card. *Renderer: Fast*, the default, roughly halves their cost. Unlocked, one scene of the first mission ran at 114 fps in 720p, 96 in 1440p and 71 in 4K with it (RTX 5070 Ti).
- FSR 4, Anti-Lag 2, XeLL and XeSS on Intel cards are built in but were never run on such a card; the development PC has an RTX 5070 Ti.
- Upscalers other than FSR 1, frame generation, HDR, low latency and ray tracing are only in the Windows version.

## Building from source

See **[BUILDING.md](BUILDING.md)** for Windows, Linux and macOS. You need `default.xex` from your own copy of the game: the
translated game code is made from it on your machine and is not part of this repository.

## Reporting problems

Open an issue and attach the newest file from the `logs` folder next to the program (and
`gowj_crash.log` if there is one). Say which graphics card and system you use.

## Credits

Built on the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk), which comes from the [Xenia](https://github.com/xenia-project/xenia)
project. The idea and the way of recompiling come from [XenonRecomp](https://github.com/hedge-dev/XenonRecomp).

A large part of the fast renderer comes from the ports of [Gears of War 3](https://github.com/Flippage/gears-of-war-3-recomp) and
[Gears of War 2](https://github.com/santiquiroz/gears-of-war-2-pc-port).

The switches for film grain, FXAA and the resolution fix follow the patches of xenia-canary for this game, and the Low level follows
the community mod "Coalesced_INT" from ModDB. No file of either is included.

Also used: NVIDIA DLSS, Reflex and Real-Time Denoisers, AMD FidelityFX and Anti-Lag 2, Intel XeSS and XeLL, SMAA.

## License

BSD 3-Clause ([LICENSE](LICENSE)). Third-party components keep their own licenses ([THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt)).

Gears of War is a trademark and copyright of its owners. This project is not affiliated with or endorsed by them, and the license does
not cover the game.
