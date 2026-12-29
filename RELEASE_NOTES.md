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
- **Much faster, on every graphics card.** The new Fast renderer is the default for AMD, Intel and NVIDIA. It draws
  into ordinary textures instead of a model of the console's video memory, asks for visibility results without stopping
  the card, and leaves out copies nothing reads. *Graphics > Renderer: Standard* is the older way.
- **Smooth when unlocked.** The game now runs in the rhythm of the graphics card instead of releasing frames in bursts
  that looked like stutter. Mouse turns follow the game's own time step.
- **Quality levels set everything.** Picking Low, Medium or High in the launcher also sets resolution, anti-aliasing,
  filtering, draw distance and detail. Low is as light as it gets.
- **Lights no longer shine through walls.**

## Fixed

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
- 4K needs a fast graphics card.
- A few in-game hint icons still show controller buttons.
- The first minutes can stutter while shaders build.
