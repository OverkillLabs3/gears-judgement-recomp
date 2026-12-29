# Features

Everything this project adds on top of the recompiled game, what it does, and which setting
controls it. Settings can be changed in the launcher, some of them in game with **Insert**, or by editing `config/gowj.toml`
(created on first run from `config/gowj.default.toml`; delete it to return to the defaults).

- [Performance overlay (F12)](#performance-overlay-f12)
- [Frame rate: limiter and unlock (F8)](#frame-rate-limiter-and-unlock-f8)
- [In-game menu (Insert)](#in-game-menu-insert)
- [Keyboard and mouse](#keyboard-and-mouse)
- [Image quality: SMAA and FSR](#image-quality-smaa-and-fsr)
- [Ultrawide and 16:10 screens](#ultrawide-and-1610-screens)
- [Upscalers: DLSS, FSR, XeSS](#upscalers-dlss-fsr-xess)
- [Frame generation](#frame-generation)
- [Low latency](#low-latency)
- [HDR](#hdr)
- [Ray tracing](#ray-tracing)
- [Neural rendering (experimental)](#neural-rendering-experimental)
- [Automatic quality](#automatic-quality)
- [Shader and pipeline cache](#shader-and-pipeline-cache)
- [Cleaner picture](#cleaner-picture)
- [Saves](#saves)
- [Other behaviour](#other-behaviour)
- [Advanced switches](#advanced-switches)

---

## Performance overlay (F12)

Press **F12** for a small panel in the top right corner with the frame rate and the frame time. Press it again
for more, and a third time to hide it. **F9**, the key of earlier versions, does the same.

| Part | Meaning |
|---|---|
| `101 FPS  9.9 ms` | Frames per second and average frame time over the last second (frames the game actually rendered). |
| `1% low`, `0.1% low` | The average frame rate of the slowest 1% and 0.1% of the frames of the last minute. This is the number that tells you about stutter. It appears after ten seconds and starts over after loading. |
| Graph | The last 240 frame times, from 0 to 50 ms. |
| `Frame limit: 60 FPS` | The current limit, or unlocked. |
| `quality: high (auto)` | The quality level in use and why. If the game could not hold 60 fps for a while, this line turns into a warning that quality will be lowered on the next launch. |

`gowj_show_fps = true` (*Overlay at startup* in the launcher) shows it from the start.

## Frame rate: limiter and unlock (F8)

Out of the box the game is held at **60 fps with evenly spaced frames**. Press **F8** at any
time to switch to **unlocked** and press it again to return to the limit. A short message says
which one is active, and so does the expanded overlay.

Why a limiter at all: on a high-refresh display, a game running at an uneven 100 fps feels worse than a
steady 60, because frames arrive 3, 4 or 5 refreshes apart. The limiter releases each frame on an
exact schedule. With a variable refresh rate (G-Sync / FreeSync) monitor an unlocked frame rate is
smooth, so use that: set `d3d12_allow_variable_refresh_rate_and_tearing = true` and press F8.

**Unlocked keeps a rhythm too.** Frames that come in bursts look like stutter at any frame rate, because the game then
moves by a different amount of time than each picture stays on screen. Two things prevent that: at most two frames wait
for the graphics card (`d3d12_frames_in_flight = 2`), so the game runs in the card's own rhythm, and a frame that comes
more than 5% earlier than usual waits for its turn (`gowj_pace_smooth`). Neither lowers the frame rate noticeably.

The original game also has its own hard cap of 62 fps built into the engine. When the limiter is off, that
cap is raised as well (the engine's `MaxSmoothedFrameRate` setting is found in memory and rewritten
a few times while the game runs). Without that, "unlocked" would still stop at 62.

| Setting | Default | What it does |
|---|---|---|
| `vsync` | `true` | Waits for the display refresh. The launcher sets this to `false` when the frame limit is Unlocked; with it on, an unlocked game can be held to about half the refresh rate. Takes effect at start. |
| `gowj_pace_hz` | `60` | Frame limit in frames per second. `0` = unlocked. Any number is a cap (`30`, `90`, `120`...). F8 toggles between `0` and this value without a restart. |
| `gowj_pace_smooth` | `true` | Even rhythm for an unlocked frame rate, or below a limit the PC cannot hold. `false` = release every frame at once. |
| `gowj_present_limit` | `true` | Skips re-sending an unchanged image to the display. The game otherwise re-presents the same frame several times, each costing a full-resolution pass. |
| `gowj_pace_lead_us` | `3000` | How long before the display's refresh the limiter releases a frame (microseconds). Leave it. |
| `gowj_pace_refresh_hz` | `0` | Display refresh used by the limiter. `0` = read it from the primary display. |
| `vsync` | `true` | Vertical sync. |
| `d3d12_allow_variable_refresh_rate_and_tearing` | `false` | Allows variable refresh rate. Turn on with an unlocked frame rate on a G-Sync / FreeSync monitor. |

The unlock can be disabled with the environment variable `GOWJ_FPSUNLOCK=0` (the limiter and F8 still work, but
the engine's own 62 fps cap then stays).

## In-game menu (Insert)

**Insert** opens a menu with the settings that work without a restart: frame limit, upscaler, sharpness, film grain, HDR,
ray tracing, low latency, mouse sensitivity, inverted look, mute and the overlay at start. Use the mouse, or the arrow keys and Enter. **Insert** or
**Escape** closes it. The game gets no keyboard or mouse input while it is open. SMAA and FSR stay on behind it, so a
change shows at once. It is saved to `config/gowj.toml`.

**F4** opens the complete list of settings by their names in that file, for advanced use (the backtick key opens the
console). Changes there are saved with its button. A few settings are only read when the graphics system starts
(internal resolution, render path, texture-cache sizes); change those and restart. SMAA and FSR pause while it is open.

What this project added, by category:

**gfx** (picture)

| Setting | Default | |
|---|---|---|
| `gowj_quality` | `auto` | Quality level: `auto`, `low`, `medium`, `high`. See [Automatic quality](#automatic-quality). |
| `gowj_smaa` | on (not on `low`) | SMAA 1x anti-aliasing. |
| `gowj_fsr` | `true` | The whole final-image pass (SMAA + FSR). Off = the plain stretch the runtime does itself. |
| `gowj_fsr_easu` | `true` | FSR edge-adaptive upscaling to your screen. Off = bilinear stretch. |
| `gowj_fsr_sharpness` | `0.5` | FSR sharpening in stops: `0` sharpest, `2` softest. |
| `gowj_film_grain` | `false` | The game's animated film grain. Off removes a lot of the "shimmer". |
| `gowj_motion_blur` | `false` | The game's motion blur. |
| `gowj_game_fxaa` | `false` | The game's own FXAA pass. Off is sharper; SMAA replaces it. |
| `gowj_scaling_fix` | `true` | The community resolution-scaling fix for the post-process chain. |

**perf** (frame rate): the settings in the table in the previous section.

**mnk** (keyboard and mouse): see the next section.

**GPU / Display**: standard graphics settings of the runtime that matter most:
`draw_resolution_scale_x` and `_y` (internal resolution: 1 is 720p, 2 is 1440p, 3 is 4K), `anisotropic_override`
(0 to 5, texture filtering up to 16x), `native_2x_msaa`, the `texture_cache_memory_limit_*`
sizes, `render_target_path_d3d12`, `fullscreen`, `present_dither`.

## Keyboard and mouse

The game was made for a gamepad. This build has a complete keyboard and mouse scheme (controls are in
the [README](../README.md#controls)), and controllers still work (Xbox pads and anything SDL knows).

**Mouse look.** The mouse is not turned into a fake thumbstick. Its movement is written straight into the game's look
input, so the camera turns by exactly the distance you move the mouse:

- no smoothing: the game's built-in thumbstick low-pass filter is removed
- no acceleration: the game's stick-acceleration ramp is removed, so turning is 1:1
- no speed limit: a fast flick is not capped at the maximum speed a thumbstick could turn
- independent of frame rate: the same hand movement turns the same angle at 60 or 200 fps
- no "sliding" after you stop moving the mouse

| Setting | Default | |
|---|---|---|
| `mnk_raw_look_scale` | `0.003` | Sensitivity. Higher turns farther per mouse pixel. **F5 / F6** lower / raise it by 5% of the default while playing; the new value is saved. |
| `mnk_yaw_scale` | `1.0` | Horizontal multiplier. |
| `mnk_pitch_scale` | `1.5` | Vertical multiplier. |
| `mnk_invert_y` | `false` | Invert vertical look. |
| `mnk_raw_look` | `true` | The direct-angle look above. Off = the old emulated thumbstick (rate limited, console feel). |
| `mnk_guest_smoothing` | `false` | On brings back the game's thumbstick low-pass filter. |
| `mnk_view_accel` | `false` | On keeps the game's turn acceleration. |
| `mnk_uncapped_look` | `true` | Allows flicks faster than a thumbstick's maximum turn rate. |
| `mnk_mouse` | `true` | Use the mouse for looking. |
| `mnk_mode` | `true` | Keyboard and mouse scheme on/off. |

**Pointer.** The pointer is captured by default and confined to the window. **F1**
releases or recaptures it; it is released automatically when the window loses focus.

**Menus.** The game's menus have no cursor, so the mouse drives the selection: the **wheel** scrolls,
**moving the mouse** steps up/down/left/right (`mnk_menu_mouse_step`, default 120 pixels per step),
**left click** accepts and **right click** goes back (`mnk_menu_mouse_nav`).

**Real keyboard input.** In play the keyboard and mouse are not turned into a virtual gamepad. Key and
mouse-button events are handed to the game's own input system (the same entry point a controller's
buttons go through), so the engine's built-in key bindings drive the game: movement, cover, aiming,
reload, melee and the rest. The engine's keyboard binding table is rewritten from your settings (in a
cached copy of your own game file; the game folder is never changed), which is what makes every key
rebindable. Debug and cheat commands that share that table are removed from any key you use.
When you last touched a controller the game keeps its controller behaviour (rumble, controller
hints); touching the keyboard or mouse switches back.

**Rebinding.** Open the launcher and go to **Controls**: click an action, then press
the new key or mouse button (wheel notches work too); right-click an action to add a second key,
**Delete** clears it, **Esc** cancels. Or edit `config/gowj.toml`; every action has a line such as
`bind_reload = "R,ThumbMouseButton"` (keys separated by commas). The actions are `bind_forward`,
`bind_backward`, `bind_left`, `bind_right`, `bind_action`, `bind_crouch`, `bind_walk`, `bind_fire`,
`bind_aim`, `bind_melee`, `bind_reload`, `bind_zoom`, `bind_swap_weapon`, `bind_grenade`,
`bind_pickup`, `bind_poi`, `bind_tactical`, `bind_weapon1`, `bind_weapon2`, `bind_scoreboard`. The
key names are listed in the Controls section of the config file. Escape always pauses.
`mnk_native = false` goes back to the older virtual-gamepad scheme (`keybind_*` settings).

**Button prompts.** `gowj_prompts` is `auto` (the device in use), `keyboard`, `controller` (Xbox) or `playstation`. The
buttons painted into the game's icons, such as "hold X" next to a weapon on the ground, are redrawn while the game runs: as
the keys you have bound, as PlayStation buttons, or as they were. They change as soon as you change the device. The texts in
menus and loading tips are prepared at the start, for the device used last. A PlayStation controller that another program
passes on as an Xbox controller is taken for one; choose `playstation` then.

**Comfort.** `gowj_fov` sets the field of view of the everyday camera modes (the game uses 80;
aiming keeps its own zoom). `gowj_no_camera_shake = true` removes the roadie-run camera shake.
Both are also in the launcher.

## Image quality: SMAA and FSR

The game renders at 1280x720 on every quality level. A final pass on the graphics
card then improves that image before it reaches your screen:

1. **SMAA 1x** finds edges and smooths them. The original game's anti-aliasing is weak, and this
   works well on the sharp, high-contrast edges of this game.
2. **FSR 1.0 EASU** upscales the result to your screen's resolution, preserving edges far better
   than a plain stretch.
3. **FSR RCAS** sharpens the upscaled image. `gowj_fsr_sharpness` sets how much (`0` sharpest,
   `2` softest, default `0.5`).

All three can be switched off separately (`gowj_smaa`, `gowj_fsr_easu`, `gowj_fsr`). The pass costs about
a millisecond or less on a desktop card. It stays on behind the in-game menu, and is skipped while the F4 list or the console is open.

This path is used when the upscaler below is off, and in menus. With an upscaler running SMAA is
skipped, because the upscaler already smooths the edges, and the sharpening is weaker.

## Ultrawide and 16:10 screens

The game draws in the shape of your screen (*Picture shape* in the launcher, `gowj_screen_shape`). A wide screen keeps the
height of the 16:9 view and shows more at both sides; a 16:10 one shows more above and
below. The HUD stays undistorted, and the films and loading pictures keep 16:9 with black bars. On a wide screen the dimming of the pause menu ends where 16:9 does.

| Screen | The game draws (x1, x2, x3) |
|---|---|
| 2560x1080, 5120x2160 | 1704x720, 3408x1440, 5112x2160 |
| 3440x1440 | 1720x720, 3440x1440, 5160x2160 |
| 3840x1600 | 1728x720, 3456x1440, 5184x2160 |
| 5120x1440 (32:9) | 2560x720, 5120x1440, 7680x2160 |
| 2560x1600 (16:10) | 1280x800, 2560x1600, 3840x2400 |

Wider than 32:9 is not possible: the console's picture memory ends there. `gowj_screen_shape = "16:9"` brings the original
picture back, stretched to the screen. Windows only.

## Upscalers: DLSS, FSR, XeSS

The game draws fewer pixels and the upscaler rebuilds the picture at the size of your screen from several frames. From
720p a 4K picture comes close to one drawn at 4K. *Upscaling quality* in the launcher sets how much the game draws itself:

| Screen | Native | Quality | Performance |
|---|---|---|---|
| 4K | 4K | 1440p | 720p |
| 1440p | 1440p | | 720p |
| 1080p | | 720p | |

Only 720p, 1440p and 4K are on offer because the game draws cleanly at whole multiples of its own size. Native is pure
anti-aliasing (DLAA, FSR native). It is the same setting as *Render resolution*, which takes its place when the upscaler is off.

| `gowj_upscaler` | |
|---|---|
| `auto` (default) | DLSS on GeForce RTX, XeSS on Intel, FSR on everything else. Off on integrated graphics and cards with under 3.5 GB, and when the render resolution is already that of the screen. |
| `dlss` | NVIDIA DLSS. |
| `fsr` | The newest FSR the card can run: FSR 4 on Radeon cards that support it, else FSR 3.1. |
| `fsr3` | Always FSR 3.1, which runs on every card. |
| `xess` | Intel XeSS, on every maker's cards. |
| `off` | SMAA and FSR 1.0 as described above. |

An upscaler that does not start on your card hands over to FSR. The expanded performance overlay (F12) says which one is
running and at which sizes. It gets exact motion for the camera and for moving characters, and the HUD is laid over the
finished picture untouched. Windows only.

## Frame generation

*Frame generation* in the launcher shows made-up pictures between those of the game. They make motion smoother, but the game
does not react faster, so it is best from 60 frames per second up.

Every picture is shown as far after the last one as the moments of the game they stand for lie apart, so a turn runs evenly even
when the game's frames do not. There are never more pictures than the screen can show: at 80 frames per second from the game and
240 Hz, *4x* makes two pictures for each frame instead of three.

A picture has to wait for the frame after it: in 4K on an RTX 5070 Ti, with 60 to 70 frames per second from the game, it is shown
65 to 86 ms after the moment it stands for. Every ten seconds the log gets a `FRAMEGEN` line with the pictures made and shown, how evenly, and how far behind the game.

| Launcher | `gowj_frame_generation` | `gowj_frame_generation_dlss` | Cards |
|---|---|---|---|
| FSR (2x) | `true` | not set | all |
| DLSS (2x) | `true` | `2` | GeForce RTX 40 and newer |
| DLSS (3x), (4x) | `true` | `3`, `4` | GeForce RTX 50 |

A card that cannot make that many pictures makes fewer; one without DLSS frame generation uses FSR. Read at the start of the
game; between the DLSS steps you can switch in the in-game menu. The F12 overlay shows
the pictures on the screen, and next to it how many of them come from the game.

## Low latency

`gowj_low_latency` (`off`, `on`, `boost`; default `on`) holds the game back until just before a frame is needed, so that
it reads the newest input: with **NVIDIA Reflex**, **AMD Anti-Lag 2** or **Intel XeLL**, and with the game's own limiter
on every other card. Measured from a stick movement to the finished picture on an RTX 5070 Ti:

| Frame limit | Before | Now |
|---|---|---|
| 60 | 44 ms | 13.5 ms |
| 120 | 22 ms | 13.5 ms |

## HDR

Switch HDR on in Windows, then `gowj_hdr = true` (*HDR* in the launcher or the menu). Highlights such as fire, sparks and
lamps go up to what the screen reports, while shadows, the HUD and ordinary white look the same as before. The game itself
only knows ordinary brightness, so the highlights are extended from its picture, not read from hidden data.

| Setting | Default | |
|---|---|---|
| `gowj_hdr_paper_white` | `200` | Brightness of ordinary white and the HUD in nits. |
| `gowj_hdr_peak` | `0` | Brightest highlights in nits; `0` asks the screen. |

## Ray tracing

`gowj_ray_tracing = true`, *Ray tracing* in the launcher (Graphics) or the menu, or **F7** in the game to switch it on and off for
a comparison. It needs the Fast renderer and a card with hardware ray tracing (DirectX Raytracing 1.1): GeForce RTX, Radeon RX 6000,
Intel Arc or newer. Nothing of it is made for one maker.

The light of the game is baked into its levels. With *Low*, *High* and *Ultra* that light stays the source; *Path traced* takes it out,
see below. Rays are traced through the real triangles of the
level, with their textures, bumps and holes, on the screen or not:

- **Global illumination**: light bounces from surface to surface, takes on their colours and fills the shade. As many bounces as it takes.
- **Ambient occlusion**: corners, cracks and the space under things get darker by what is around them. This takes the place of the
  game's own.
- **Reflections**: polished floors, metal and armour mirror the room, following the grain and bumps of their material.
- **Shadows**: characters cast a traced shadow from the same light the game uses, sharp at their feet and softer further away.
- **Glass and water**: they mirror what is around them and bend what is behind them, and ripples throw moving lines of light on what is
  close to the water.
- **Light from fire and shots**: flames, explosions, muzzle flashes and glowing signs light the room and cast shadows. In the original
  they only light characters.

| Setting | Values | |
|---|---|---|
| `gowj_ray_quality` | `"low"`, `"high"`, `"ultra"`, `"path"` | a ray for every nine pixels, for every four, or four paths of up to three bounces for every four; `"path"` is path tracing |
| `gowj_ray_strength` | `0.25` to `2` | how strongly bounced light, reflections and fire show |
| `gowj_ray_reflections` | `1`, `0` | reflections |
| `gowj_ray_shadows` | `1`, `0` | shadows; `0` keeps the game's own. Path tracing always traces them |
| `gowj_ray_glass` | `1`, `0` | glass and water |
| `gowj_ray_glow` | `1`, `0` | light from fire and shots |
| `gowj_ray_denoiser` | `"nrd"`, `"own"` | what takes the noise out of path tracing |

**F10** takes two pictures of the same moment, one without ray tracing and one with it, for comparing. They are PNG files in the folder
`screenshots` next to the game.

### Path tracing

`gowj_ray_quality = "path"`, *Path traced* in the launcher and the menu. The painted light is taken out of the picture: every surface is
drawn in its own colour only. All light is then worked out live, in every frame:

- The lamps, the sun and the light of the sky are the ones the makers of the levels put there. They are read from the files of the level
  while it loads, with their colour, reach, cone and what they are allowed to light.
- Fire, explosions, muzzle flashes and signs light what is around them, as what they are at that moment.
- Every one of them casts real shadows, of walls and pillars as well as of characters, and its light bounces from surface to surface.
- The complete geometry of the level is read from its files too, so that walls outside of the view keep light out and throw it back.

It looks close to the original but not the same: some corners are brighter, others darker. Until the lamps of a level are read, and where a level has none, the picture is the one of *High*.

What *Low*, *High* and *Ultra* do not do: the sun and lamps of a level are part of its baked light, so their shadows on walls and floors
stay the baked ones. What none of them does: characters behind the camera are not mirrored, because the game does not draw them. The noise of
*Path traced* is taken out by NVIDIA's Real-Time Denoisers (NRD), which run on the cards of every maker; the other levels have a filter of
their own.

Measured on an RTX 5070 Ti in the hall of the museum, without frame generation:

| | 4K drawn in full (DLAA) | 4K from 1440p (DLSS) |
|---|---|---|
| off | 115 fps | 140 fps |
| low | 83 fps | 126 fps |
| high | 69 fps | 119 fps |
| ultra | 49 fps | 87 fps |
| path | 58 fps | 98 fps |

When the game draws at 1440p it needs about 0.9 GB of video memory more, and 1.3 GB with path tracing.

## Neural rendering (experimental)

NVIDIA's DLSS 5 model relights the finished picture: deeper contact shadows, more contrast in materials. GeForce RTX only, and
**you have to bring your own copy** of `nvngx_dlssnr.dll` and put it next to the game; it is not part of this project. Then
`gowj_neural = true`, or *Neural rendering* in the menu. It is not how the game was meant to look, and it is slow:

| Lines the model works on (`gowj_neural_height`) | RTX 5070 Ti at 4K from 720p |
|---|---|
| off | 142 fps |
| 720 | 124 fps |
| 1080 (default) | 114 fps |
| 1440 | 96 fps |

That is with the model *Automatic* picks, the optimized one. The original model changes the picture more and costs more: 99 fps where the
optimized one reaches 128.

All of it is in the launcher and in the in-game menu once neural rendering is on:

| Setting | Values | |
|---|---|---|
| `gowj_neural_style` | `0`, `1`, `2` | NVIDIA's three looks, *Style 1* to *Style 3* |
| `gowj_neural_preset` | `0`, `1`, `2` | the model: automatic, original, optimized |
| `gowj_neural_strength` | `0` to `2` | how much of it you see; `1` is NVIDIA's setting |
| `gowj_neural_height` | `360` to `2160` | lines the model works on |
| `gowj_neural_compare` | `true` | shows it on the right half only (settings file) |

## Low level: lighter game settings

On the **Low** quality level only, the engine's own renderer switches are turned off. This removes a
large part of the work on weak graphics cards and handhelds. It is not applied on Medium or High, and
not when the level is Auto and Auto picks Medium or High.

Lighting and colours stay as they are on the other levels.

Turned off: dynamic and static decals, dynamic shadows, light-environment shadows, motion blur, ambient occlusion, bloom, light shafts,
distortion, SpeedTree leaves and fronds, lens flares, fog volumes, floating-point render targets,
radial blur, subsurface scattering, image reflections, separate translucency, dynamic iris and textured
fog. Detail mode goes from 2 to 1 and the engine's anisotropy setting to 0 (the filtering you pick in
the launcher still applies).

How it works: the game keeps these switches in its `Coalesced_*.bin` files. On Low, the program reads
your own copies, changes those values, and saves the result in
`%LOCALAPPDATA%\GearsOfWarJudgmentPC\cache\coalesced`. The game is then pointed at the saved copy. **Nothing
in your game folder is modified**, and on Medium and High the game reads its normal files. To turn it
off while staying on Low, switch off *Lighter effects on Low* in the launcher
(`gowj_low_end_tweaks = false`, or the variable `GOWJ_LOW_END=0`). The setting list follows a community
low-end Coalesced mod for Xenia from ModDB.

## Draw distance

The game hides objects beyond a per-object distance. A scale on that distance is the single biggest
speed-up for slow processors, because every object that is not drawn is also not processed. Measured on
the Low level in a street scene on a Ryzen 7 5800X3D (processor limited, frame limiter and vsync off):

| Draw distance | Frames per second | Look |
|---|---|---|
| 1.0 (the game's own) | 104 | reference |
| 0.8 | 113 | same |
| 0.6 | 123 | same in the test street |
| 0.5 (Low default) | about 140 | far props start to thin out |
| 0.4 | 159 | distant props missing, effects reduced |
| 0.3 | 198 | effects such as the burning tree start to disappear |

On a scene where the graphics card was the limit a scale of 0.6 raised 62.7 to 70.2 fps, and a
scale of 1.5 lowered it to 59.9. `gowj_draw_distance = "auto"` uses 0.5 on Low, 0.75 on Medium and the
game's own distance on High; set a number in quotes (`"0.4"` ... `"1.5"`) or use *Draw distance* in
the launcher (Short / Normal / Far). It is applied through the same cached copy of your own game
file as the Low level settings; the game folder is not changed.

## Automatic quality

Every time the game starts it looks at your graphics card and picks a level:

| Level | Internal resolution | SMAA | Texture filtering | Chosen when |
|---|---|---|---|---|
| **low** | 1280x720 | off | 4x | integrated or handheld GPU, or under 3.5 GB of video memory |
| **medium** | 1280x720 | on | 8x | a graphics card with under 11 GB of video memory |
| **high** | 1280x720 | on | 16x | a graphics card with 12 GB or more, on a 1080p-or-larger screen |

Texture-cache size and the number of background pipeline-compile threads also follow the level and
your hardware (video memory budget and CPU core count). The upscaler is on except on integrated graphics and small cards.
AMD, Intel and NVIDIA cards are treated the same and use the same renderer.

In the launcher, picking a level also sets resolution, anti-aliasing, filtering, draw distance and detail to
match it (Low is 720p, no SMAA, 4x, short distance). Change any of them afterwards, or pick the level again
to go back to its own set.

**It lowers itself when needed.** If, after the first 75 seconds, the game stays below 60 fps (the typical
frame takes over 18.5 ms, or more than 1 frame in 20 takes over 20 ms) for three checks in a row
(90 seconds), the **next** launch uses one level lower, and the expanded performance overlay tells you.
It never raises the level by itself. The decision is remembered in
`%LOCALAPPDATA%\GearsOfWarJudgmentPC\user\autotune.ini` (delete that file to reset it).

**To choose yourself:** set `gowj_quality = "low"`, `"medium"` or `"high"` in `config/gowj.toml`
(or in the launcher). Any individual setting you add to `config/gowj.toml` (for example
`draw_resolution_scale_x`, `anisotropic_override`, `native_2x_msaa`, `gowj_smaa`) overrides the level
for that one setting, and automatic lowering is then off for the resolution you set. The log line starting
with `QUALITY` says what was detected and why.

## Language

*Game language* in the launcher lists every language that came with the game files: English, French, Spanish,
Korean, Chinese, Polish, Czech, Hungarian, Danish, Dutch, Norwegian and Finnish. The console had no language id for
Czech, Hungarian, Danish, Dutch, Norwegian and Finnish, so the game picks those from the country; the launcher sets
`user_language` and `user_country` together (Spanish uses Mexico, the Latin American text on the disc). German,
Italian, Portuguese, Russian and Japanese were not on the disc this port was made from (another release of the
game may have them). Takes effect on the next start.

## Shader and pipeline cache

The graphics card has to compile a pipeline for every combination of shaders and states the game
uses, and each can take a few hundred milliseconds, which shows up as a freeze the first time you see something new.

So they are compiled **before the game starts**, as modern games do it. This program has a list of the shaders and
states that were met on a tour through every chapter of both campaigns. At the first start it reads
the shaders from your own game files (a few seconds) and compiles them with all processor cores, in the order of the
campaign. A window shows how far it is. Press **Esc** or click it to play at once: the rest is then compiled while you
play, and whatever is on screen comes first. The list holds hashes and states, no code of the game. It is
used with the Fast renderer. `GOWJ_PRELOAD=0` turns it off.

Something the list does not have is compiled in the background: the game does not stop, the object appears a moment later.

On a Ryzen 7 5800X3D the first start takes about two minutes, on a processor with fewer cores accordingly longer.

All results are kept in a **pipeline library** on disk. Later starts do not wait: what a picture needs is loaded first, the
rest behind it. Loaded they take about 1.5 GB of memory, so a PC with less than 16 GB only loads what the current area
needs. The files are in
`%LOCALAPPDATA%\GearsOfWarJudgmentPC\cache` (a pipeline library of a few hundred MB plus the runtime's shader
store). They are safe to delete; they are rebuilt at the next start. They are specific to your GPU and driver,
so a driver update starts them over. `GOWJ_PSOLIB=0` turns the pipeline library off.

## Cleaner picture

Defaults chosen for a sharper, steadier image than the original:

- **Film grain off** (`gowj_film_grain`): per-frame noise was a large part of the shimmering.
- **Motion blur off** (`gowj_motion_blur`): the radial speed blur and the camera blur are removed.
- **Game FXAA off** (`gowj_game_fxaa`): replaced by SMAA.
- **Resolution-scaling fix on** (`gowj_scaling_fix`): the post-process chain stays correct above 720p.
- **Dithering** (`present_dither`): hides banding in smoke, sky and dark walls.
- **Alpha-test fix** (`use_fuzzy_alpha_epsilon`): stops alpha-tested edges flickering on NVIDIA.

## Saves

Checkpoint saves work across restarts. The recompiled game's storage checks needed several fixes (it
re-rolled storage aliases between sessions and created empty slot files, which made it report your
progress as corrupted). Saves are kept in the `saves` folder next to the program.

## Other behaviour

- **Graphics card choice.** On a PC with more than one graphics card, the one with the most video memory is used
  (set `d3d12_adapter = <index>` to choose another).
- **Power throttling.** The program opts out of Windows' power and timer throttling, which on handhelds and
  laptops with efficiency cores can otherwise park the game on slow cores.
- **Logs.** A log per run is written to `logs`. Include the newest one in a bug report. If the program
  crashes, `gowj_crash.log` is written next to it.
- **Game folder.** The first run asks for your game folder and remembers it in `gowj_game_path.txt`.

**Out-of-bounds reads.** The console's memory is flat, so code that reads a few bytes past the end of a
buffer works there. On a PC that read can land on a page that is not mapped. One routine in the game does this
during start (guest address 0xBF5D0000, found from the crash report registers), which closed the game roughly one
launch in six. A read of an unmapped or no-access page just past a buffer now returns zeros, as on the console.
Writes, reads near address zero and every other fault are untouched and still end in a crash report
(`gowj_crash.log`, with registers and the failing instruction). `GOWJ_OVERREAD_GUARD=0` turns the guard off.

**Mouse-friendly camera and quiet screen.** `gowj_mouse_camera = true` stops the camera re-centring its pitch by
itself while you move, turns off the engine's own mouse smoothing (the mouse path here is already direct), and hides
the engine's on-screen developer messages. `gowj_skip_logos = true` (or *Skip startup logo movie* in the launcher) skips the startup logo movie.

## Advanced switches

Environment variables (set before starting the program):

| Variable | Effect |
|---|---|
| `GOWJ_FPS=0` | Remove the FPS counter. |
| `GOWJ_FPSUNLOCK=0` | Do not raise the engine's own 62 fps cap. |
| `GOWJ_PSOLIB=0` | Turn the pipeline library off. |
| `GOWJ_PRELOAD=0` | Do not prepare the shaders of the whole game at the first start. |
| `GOWJ_QUALITY=low\|medium\|high` | Force a quality level for this run. |

Any setting can also be given on the command line as `--setting=value`, which overrides the config
file.
