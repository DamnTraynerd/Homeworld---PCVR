# Homeworld: Unbound — Windows PC VR build changelog

An unofficial Windows PC VR build of Homeworld: Unbound, built on Unbound 0.14.
The version shows in the window title, at the bottom right of the main menu
("Unbound 0.14 PCVR 0.7.4"), and in the log at start-up.

Every version is tagged `pcvr-<version>` in the source history.

## 0.7.4 — review fixes
From a full review of every change since Unbound 0.14, plus tests on 16:9 and
5:4 screens and a five-minute play session:
- Text on the monitor is crisp again when playing flat. The smoothed text
  added for VR panels in 0.5 was also applied without a headset; it now only
  applies when VR is running.
- The mouse stays on the picture's edge when moved over the black bars,
  instead of giving the game positions outside its screen.

## 0.7.3 — correct proportions on widescreen monitors
- The game is laid out for a 4:3 screen and was stretched to fill the
  window — about 1.8x too wide on a 21:9 ultrawide. On the monitor it now keeps
  its proportions, centred with black bars at the sides (or top and bottom on
  a taller screen).
- `/stretch` launch option restores the old stretch-to-fill behaviour.
- Mouse, clipping areas, the ship preview in the managers, ship selection and
  labels, cutscene letterboxing and screenshots all account for the bars. Some
  clipping areas were also wrong before whenever the screen resolution differed
  from 1024x768; they now scale correctly.
- VR is unchanged by this (the headset view never used the monitor's shape).

## 0.7.2 — save crash fix
- Fixed a crash a few seconds into the game: the training mission's first
  auto-save couldn't create the `SavedGames\Training` folder on Windows, and
  the error handling crashed the game. The folder-creation code split paths on
  backslashes, but the path had already been rebuilt with forward slashes, so
  it tried to create several missing folders in one step, which Windows
  refuses. Saves now create every missing folder level.
- A save that still can't be written no longer crashes the game; it is logged
  and the game reports the failed save instead.
- Folder creation on Windows uses native Windows calls and logs the Windows
  error code if it fails.

## 0.7.1 — diagnostics
- Everything the game reports is written to `homeworld-log.txt` next to the
  .exe (previously lost on Windows), including all "VR:" lines.
- On a crash, `crash-report.txt` records exactly where in the code it
  happened, so crashes can be traced and fixed.
- Hidden `/crashTest` launch option deliberately crashes at start-up, to check
  the crash report works.
- No gameplay changes.

## 0.7 — anti-aliasing, version numbers
- 4x multisample anti-aliasing on the 3D world at full headset resolution.
  `/vrMSAA <n>` changes it (2, 4, 8; 0 turns it off). Falls back to no
  anti-aliasing if the graphics card refuses it.
- Version numbers in the window title, the main-menu version line and the log.
- This changelog.

## 0.6 — full headset resolution
- Each eye renders at the resolution SteamVR asks for, instead of being capped
  at the monitor's resolution. SteamVR's resolution setting now controls it.
- Falls back to the old window-sized method if the graphics driver refuses the
  per-eye buffers. The log says which method is in use.

## 0.5 — visual polish
- Texture filtering raised to the graphics card's maximum (16x anisotropic,
  from 8x): sharper hull textures at glancing angles.
- Smooth-edged text on panels and wrist cards, instead of blocky pixels.
- Stars sized for the headset's pixel density so they don't shimmer.

## 0.4 — distant objects
- Asteroids, dust and gas clouds, nebulae, missiles and effects now stay
  visible out to the same view distance as ships, and fade out instead of
  blinking out at the original game's range.

## 0.3 — view distance
- Ships drawn 6x the original game's distance by default (the Quest build uses 3x).
- "Range" wedge on the command wheel's View page cycles 3x / 6x / 10x.
- `/viewDistance <n>` launch option (1–10).

## 0.2 — quality-of-life fixes
- Saving over an existing save asks before overwriting (it didn't on desktop).
- Running out of the game's memory pool is logged instead of crashing silently.
- Fixed a sound race on restart that could cause rare crashes, which was
  completely unguarded on Windows.
- Player name defaults to the Windows account name.

## 0.1 — first Windows PC VR build
- Windows desktop build fixed (it no longer compiled).
- VR layer ported from Quest/Android (OpenGL ES, EGL) to Windows (desktop
  OpenGL, WGL) through OpenXR, for SteamVR.
- Valve Index controller bindings added alongside Quest Touch.
