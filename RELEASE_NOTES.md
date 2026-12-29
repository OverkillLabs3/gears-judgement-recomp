# Gears of War: Judgment for PC, v0.3.0

**No game data is included; you need your own copy of the retail game.**

## What's new in v0.3.0

- **New launcher.** `Launcher.exe` replaces `Graphics Settings.exe`: every setting and key binding in one window, with
  Play. It is the same launcher as in our other ports. Keep the `launcher` folder next to it.
- **Updates from the launcher.** When a new release is out, the launcher offers it, checks the download and installs it.
  Settings, saves and game files stay.
- **In-game menu.** **Insert** opens it: frame limit, anti-aliasing, FSR, sharpness, film grain, mouse and sound. SMAA and
  FSR stay on behind it, so a change shows at once, and it is saved.
- **New performance overlay.** **F12** shows frame rate and frame time, pressed again also the 1% and 0.1% lows and a
  graph. F9 still works. It is off at the start unless you switch it on in the launcher.
- **Up to 4K.** The game can draw at 720p, 1440p or 4K with correct colours. Dark scenes used to turn green at 1440p and
  blue at 4K.
- **Ultrawide.** 21:9, 32:9 and 16:10 screens show more of the world at the sides or above and below. The HUD and films
  keep their shape.
- **Much faster, on every graphics card.** The new Fast renderer is the default for AMD, Intel and NVIDIA. It draws
  into ordinary textures instead of a model of the console's video memory, asks for visibility results without stopping
  the card, and leaves out copies nothing reads. *Graphics > Renderer: Standard* is the older way.
- **DLSS, FSR 4 / 3.1 and XeSS.** They rebuild a 1440p or 4K picture from 720p, without the flicker that kept them out of
  earlier versions. *Auto* picks the best one for your card; it stays off on integrated graphics. *Upscaling quality* sets how much the
  game draws itself.
- **Low latency.** NVIDIA Reflex, AMD Anti-Lag 2 or Intel XeLL, and a built-in way on every other card. At a 60 FPS limit
  input reaches the finished picture in 13.5 ms instead of 44.
- **Frame generation:** DLSS 2x, 3x and 4x on GeForce RTX, FSR on every card. The pictures are timed to the game's own motion and the refresh rate.
- **Even motion:** the game used to measure its own frames up to a third too long or too short, so movement was uneven at any frame rate. It now gets an even time step.
- **Button prompts** in the game's icons show your keys, Xbox buttons or PlayStation buttons, whichever you are using.
- **Ray tracing.** Global illumination, reflections, shadows, ambient occlusion, glass and water, and rooms lit by fire and
  gunshots. For every card with hardware ray tracing: GeForce RTX, Radeon RX 6000, Intel Arc or newer. Off by
  default; **F7** compares.
- **Linux and macOS.** An AppImage for Linux and an app for Macs with Apple silicon, with the same launcher.
- **HDR output.** Fire, sparks and lamps use the brightness of an HDR screen.
- **Neural rendering (experimental).** DLSS 5 with your own `nvngx_dlssnr.dll`, off by default.
- **Direct mouse.** A leftover of the console's stick easing is gone, so the camera stops when the mouse stops. If turning
  feels slower than before, raise the sensitivity with F6.
- **Smooth when unlocked.** The game now runs in the rhythm of the graphics card instead of releasing frames in bursts
  that looked like stutter. Mouse turns follow the game's own time step.
- **Quality levels set everything.** Picking Low, Medium or High in the launcher also sets resolution, anti-aliasing,
  filtering, draw distance and detail. Low is light but keeps the lighting and colours.
- **Shaders compiled ahead.** The first start prepares the shaders of the whole game, read from your own game files, and
  shows how far it is. They used to be compiled in the middle of play. Press Esc to play at once; the rest is then compiled
  in the background.
- **Neural rendering has its settings:** three styles, the model, strength and input size, in the launcher and the menu.
- **Lights no longer shine through walls.**

## Fixed

- Hints during play name the key you have set for the action. Some named the wrong one, such as F for reloading.
- A resolution chosen in the launcher after the first start stays.
- The first start after an update, a new driver or a new card could show a black window for up to a minute. The stored
  graphics pipelines now survive updates.
- The picture could freeze for good while the sound went on, most often in heavy fights or after Alt+Tab.
- Crash a few seconds after the start, most often in Spanish.
- Crash while closing the game.
- Crash on a PC without a sound device.
- A different version of `default.xex` closed the game without a word; now a message says what is needed.
- The program could pick a copy of the game next to it instead of the folder you chose.

## Download

- Unzip `GearsOfWarJudgment-PC-v0.3.0.zip` to a writable folder, run `Launcher.exe`, choose your game folder, press Play.
- Updating: unzip over the old folder and delete `Graphics Settings.exe`. Your `config` and `saves` folders keep working.

## Changed keys

| | Before | Now |
|---|---|---|
| Menu | F4 | Insert (F4 still opens the complete list) |
| Overlay | F9 | F12 or F9 |
| Mouse sensitivity | F11, F12 | F5, F6 (now saved) |
| Release the mouse | Insert, F1 | F1 |

## Known issues

- Only the early campaign has been tested. Multiplayer and online features do not work.
- Played only on an NVIDIA RTX 5070 Ti. AMD, Intel and handheld graphics run the same code but have not been tried yet.
- FSR 4, Anti-Lag 2, XeLL and XeSS on Intel cards have not been tried on such cards.
- Drawing at 4K without an upscaler needs a fast graphics card.
- A few in-game hint icons still show controller buttons.
