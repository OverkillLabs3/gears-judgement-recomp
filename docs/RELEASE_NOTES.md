# Gears of War: Judgment Recomp 0.3.0

**Gears of War: Judgment for Xbox 360, running natively on Windows, with experimental versions for Linux and macOS.**

The source code is in this repository.

**Downloads:**
- Windows: `GearsOfWarJudgment-PC-v0.3.0.zip`
- Linux (experimental): `GearsOfWarJudgment-0.3.0-x86_64.AppImage`
- Linux on ARM (experimental, never played): `GearsOfWarJudgment-0.3.0-aarch64.AppImage`
- macOS on Apple silicon (experimental): `GearsOfWarJudgment-0.3.0-macos.dmg`

`SHA256SUMS.txt` covers all of them. No game files are included: you need your own copy of the retail game.

![New in this version: path tracing, HDR, up to 4K, new launcher, ray tracing, neural rendering, DLSS, FSR 4, XeSS, frame generation, low latency, ultrawide, much faster, menu and overlay](https://raw.githubusercontent.com/OverkillLabs3/gears-judgement-recomp/main/docs/new-in-0.3.0.jpg)

## Highlights

- **Path tracing** (experimental). The painted light is taken out of the levels, and all of it is worked out live from the original lamps, the sun, the sky and fire.
- **Ray tracing** (experimental) in three lighter levels, *Low*, *High* and *Ultra*: global illumination, reflections, shadows, ambient occlusion, glass and water. For every card with hardware ray tracing, **F7** compares.
- **Neural rendering** (experimental): DLSS 5 with your own NVIDIA file.
- **DLSS, FSR 4 / 3.1 and XeSS.** *Auto* picks the best one for your card.
- **Frame generation:** DLSS 2x, 3x and 4x on GeForce RTX, FSR on every card.
- **Low latency** with NVIDIA Reflex, AMD Anti-Lag 2 and Intel XeLL.
- **HDR.** Fire, sparks and lamps use the brightness of an HDR screen.
- **Up to 4K** with correct colours.
- **Ultrawide:** 21:9, 32:9 and 16:10.
- **Much faster.** The new Fast renderer is the default, and the shaders of the whole game are prepared ahead.
- **New launcher:** every setting and key in one window, with updates from inside it.
- **In-game menu** on **Insert** and **performance overlay** on **F12**.
- **Linux and macOS** (experimental): an AppImage for Linux and an app for Macs with Apple silicon.

Ray and path tracing, neural rendering, DLSS, FSR 2 to 4, XeSS, frame generation, HDR, Reflex, Anti-Lag 2 and XeLL are in the Windows version only.

## Changelog

### 0.3.0
- **New: path tracing**, experimental, in the launcher and the menu as **Ray tracing quality**, **Path traced**. NVIDIA's Real-Time Denoisers take the noise out, on the cards of every maker.
- **New: ray tracing**, experimental, with global illumination, reflections, shadows, ambient occlusion, glass and water, and rooms lit by fire and gunshots. GeForce RTX, Radeon RX 6000, Intel Arc or newer.
- **New: F10** takes two pictures of the same view, without and with ray tracing, into the folder `screenshots`.
- **New: upscaling** with DLSS, FSR 4 / 3.1 and XeSS. *Auto* picks the best one for your card and stays off on integrated graphics.
- **New: frame generation** with DLSS 2x, 3x and 4x on GeForce RTX, and FSR on every card.
- **New: low latency** with NVIDIA Reflex, AMD Anti-Lag 2 or Intel XeLL, and a built-in way on every other card. At a 60 FPS limit input reaches the finished picture in 13.5 ms instead of 44.
- **New: HDR output.** Fire, sparks and lamps use the brightness of an HDR screen.
- **New: neural rendering**, experimental: DLSS 5 with your own `nvngx_dlssnr.dll`, with three styles, the model, strength and input size. Off by default.
- **New: launcher.** `Launcher.exe` replaces `Graphics Settings.exe`. It offers new releases, checks the download and installs it.
- **New: in-game menu** on **Insert** and a **performance overlay** on **F12**.
- **New: up to 4K** with correct colours. Dark scenes used to turn green at 1440p and blue at 4K.
- **New: ultrawide.** 21:9, 32:9 and 16:10 screens show more of the world. The HUD and films keep their shape.
- **New: button prompts** show your keys, Xbox buttons or PlayStation buttons, whichever you are using.
- **New: Linux and macOS support**, experimental.
- **New:** Italian in the list of languages, for game files that have it.
- **Faster:** the Fast renderer draws into ordinary textures instead of a model of the console's video memory and asks for visibility without stopping the card. *Graphics*, *Renderer: Standard* is the older way.
- **Better: shaders are compiled ahead**, on the first start, from your own game files. Press Esc to play at once; the rest follows in the background.
- **Better: even motion.** The game measured its own frames up to a third too long or too short. It now gets an even time step and runs in the rhythm of the graphics card.
- **Better: direct mouse.** A leftover of the console's stick easing is gone. If turning feels slower than before, raise the sensitivity with **F6**.
- **Better:** the quality levels set resolution, anti-aliasing, filtering, draw distance and detail. Low keeps the lighting and colours.
- **Fixed:** the picture could freeze while the sound went on, most often in heavy fights or after Alt+Tab (#25 by @Ampher-4).
- **Fixed:** crashes a few seconds after the start, while closing the game, and on a PC without a sound device.
- **Fixed:** a black window for up to a minute after an update, a new driver or a new card.
- **Fixed:** hints during play named the wrong key for some actions.
- **Fixed:** a resolution chosen in the launcher after the first start did not stay.
- **Fixed:** a different version of `default.xex` closed the game without a word. Now a message says what is needed.
- **Fixed:** the program could pick a copy of the game next to it instead of the folder you chose.
- **Fixed:** lights shone through walls (#26 by @Ampher-4).
- **Fixed:** the game crashed after a few seconds in Spanish.
- **Fixed:** the settings window did not fit on a screen with large scaling, such as a television at 300%.
- **Changed keys:** menu on **Insert** (was F4, which still opens the complete list), overlay on **F12** or F9, mouse sensitivity on **F5** and **F6** (was F11 and F12), and **F1** releases the mouse.

## Updating from 0.2.1
Extract over your existing folder and delete `Graphics Settings.exe`. Your `config` and `saves` folders keep working. The first start prepares the shaders again.

## Known limits
- Only parts of the campaign have been tested. Multiplayer and online features do not work.
- Windows: played only on an NVIDIA RTX 5070 Ti. AMD and Intel cards run the same code but have not been tried yet, ray tracing, FSR 4, Anti-Lag 2 and XeLL included.
- Drawing at 4K without an upscaler needs a fast graphics card.
- Path tracing is heavy. In a scene with many fires it ran at about 60 instead of 90 FPS at 4K from 720p (RTX 5070 Ti), with drops to about 40. *High* costs less.
- With path tracing the brightness of places and characters is close to the original, not the same.
- **The Linux and macOS versions are experimental.** Each was tested on one computer only. Crashes, wrong graphics and low frame rates are possible, and other systems may not work at all.
- **Linux on ARM has never been played by anyone.** The package was built and starts, and that is all that is known. Reports are welcome.
- Linux and macOS: upscalers other than the built-in one, frame generation, HDR and ray tracing are only in the Windows version.
- macOS: the first start prepares the shaders in the background, for about 20 minutes on an M1. You can play meanwhile. A MacBook has no Insert key: the settings are in the launcher.
- macOS: the app is not notarized: after the first blocked start, use **System Settings**, **Privacy & Security**, **Open Anyway**.
- Some help texts still name controller buttons when you play with the keyboard. The hint to skip a film shows the Back button: on the keyboard it is **Tab**.

Thanks to @Ampher-4 for two important fixes, and to everyone who reported issues and tested.
