# Changelog

## 0.3.1

### Fixed

- Very quick presses of a key, mouse button or controller button are no
  longer missed.
- Android: the picture could stay at the size the screen had before the
  system bars hid (bars at the sides, stretched), if they hid just as the
  game's window was set up.

## 0.3.0

### Added

- **CHD disc images.** Besides `.iso` and `.xiso`, the game files can come
  from a compressed `.chd` image (made with MAME's `chdman createdvd` or
  `createcd`), which takes about half the space.
- **7.1 output** (F1 > Sound > Output): sounds beside you come from the side
  speakers too.
- **Night mode** (F1 > Sound): quiet sounds louder and loud ones softer, Low
  or High. Off by default.
- **Head size** (F1 > Sound): fits the 3D sound filters to a smaller or
  larger head. 100% is the Xbox's.

### Fixed

- Android: the game pauses while the app is in the background and goes on
  where it was when you come back. It used to run on out of sight.
- Android: coming back to the app during a race could crash it.
- A rare hang (0 fps) as a level loads: the game restarts itself for each
  one, and a thread left over from before could keep a lock the restarted
  game then waited for.
- Importing a damaged or wrong disc image no longer deletes the game files
  already there: the new copy is checked before it replaces them.
- Command line: a setting given twice is no longer saved, and a long
  `--lsfg-dll` path is no longer cut off.
- Windows: the logs are written when the folder's name has accents or
  non-Latin letters.
- The button that closes the options menu no longer reaches the game when
  a second controller is idle.
- On a first start, a `game` folder or a single disc image next to the
  program is found and used without asking.
- Local multiplayer: a controller that disconnects no longer moves the other
  players' controllers, and two controllers of the same model are not mixed up.
- Leaving Assign players before anyone pressed a button keeps the players as
  they were, instead of leaving nobody in control.
- Sound starts once an output device is there, if the game was started
  without one.

## 0.2.0

### Added

- Android (64-bit ARM, Android 11+, Vulkan): builds from the same code, with
  touch controls (both sticks, the D-pad for the menus, and the pad's
  buttons, labelled with their Xbox names), custom GPU drivers
  such as Turnip (Options > Advanced > GPU driver), the game's busiest
  threads kept on the phone's fast cores, and Mali GPUs handled as in Orta
  Recomp (draws no longer wait behind pipelines the driver never finishes),
  and Lossless Scaling frame generation with your own Lossless.dll
  (experimental; the DLL chosen is copied into the app), and its own icon
  (the paw). The system Back button opens the options menu; a crash's log
  can be shared from the next start or the app icon (long-press, Share
  log). Tested on a Retroid Pocket 6 (Adreno, stock driver and Turnip): a
  race at a steady 60 fps, and at 120 with frame interpolation up to 1.5x
  (105-120 at 2x) in the handheld's highest performance mode. Mali GPUs
  are not yet tested.

- Sound > Output: Mono (one speaker; both sides mixed as the Xbox's mono
  setting does).

- `--data-dir DIR` (also `--save-dir`) and `--log-dir DIR`: the settings,
  saves, caches and imported game files, or the logs, in another folder for
  that run.

### Fixed

- A short hitch, now and then, while the game's first scenes were still
  being prepared for your graphics card: a counter went below zero and
  held the picture back.
- Local multiplayer: players 2-4's button changes and the player
  assignment are kept when the settings are saved (they went back to what
  was saved before as the menu closed); Assign players highlights the
  player whose turn it is.
- Linux and Steam Deck: the windows show the app's paw icon (Windows and
  Android already did), and the download has `MadDashRecomp.png` for a
  Steam shortcut.
- The log's settings line includes changes made in the launcher (it showed
  the settings from before the launcher opened).
- `xbox_kernel.log` is written next to `maddashrecomp.log` (the data
  folder, or `--log-dir`), not in whatever folder the game was started
  from.

### Changed

- Sound, closer to the Xbox (from GunValkyrie Recomp, checked against Mad
  Dash's own DirectSound):
  - 3D sounds (the ambience and most effects) through the Xbox's HRTF
    filters read the way the sound chip reads them: they were mirrored
    (a sound on the left came mostly from the right) and too loud.
    Their direction, distance and, on 5.1, front/back sharing follow the
    game's own sound library.
  - The reverb is now the Xbox's own, run from the game's effects file
    with the game's own settings conversion, followed by the Xbox's
    crosstalk filter on 3D sounds.
  - The sound chip's resampling, volume steps and glides, and pitch
    steps; on 5.1 the LFE channel low-passed at 120 Hz as the Xbox's
    Dolby Digital encoder does.
  - Sounds the game plays on all six speakers are folded to stereo as the
    Xbox does (centre and backs into both sides); 2D sounds get the Xbox's
    default 6 dB of headroom.
- The guest CPU is shared in 20 ms turns, so a thread loading files can
  no longer hold off the others (from GunValkyrie Recomp).

- Faster drawing, most of all on Android: the game's vertex data is
  uploaded through one kept buffer instead of a new one each frame,
  streams the game hands over twice are sent once, and each draw's
  settings for the GPU vertex programs are read from one buffer instead of
  being pushed draw by draw.

- Shadow maps are drawn at most 4x the game's size: at higher render
  scales the game's 2048x1024 map took ~300 MB at 6x, enough for some AMD
  drivers to time out.

## 0.1.0 (alpha)

The first release. The game boots, its menus work and races play; it has
not been played through yet, so expect bugs.

### Added

What the original game on the Xbox does not have:

- Higher resolutions: 1x to 8x the original.
- Widescreen: 16:9 and 21:9 with a wider view in races; menus, text and the
  HUD kept in shape; the race HUD centred or at the screen's edges (HUD
  Edges). Bars, stretch or zoom to fit the window.
- MSAA up to 8x or FXAA, anisotropic filtering up to 16x.
- Frame interpolation above 60 fps in races (beta), Lossless Scaling frame
  generation with your own Lossless.dll (experimental), and a steady 30 fps
  option.
- Picture: brightness, contrast, gamma, saturation, a CRT look, TV
  softening, bloom.
- Sound: stereo, headphones (the Xbox's HRTF filters) or 5.1, master volume.
- Controls: keyboard and mouse, every button and key rebindable for each
  player; the menus work with the mouse.
- Local multiplayer on the PC: up to 4 controllers, the keyboard as one of
  them; Assign players picks who is player 1-4 (Gameplay page). Off, every
  controller plays player 1.
- Cheats: unlock every character, and every level in versus and the story,
  without changing the save.
- Skip the Eidos and Crystal Dynamics logos at boot (on by default), skip
  the launcher.
- A launcher: pick the game files (disc image or folder, checked against
  the USA release), set options before playing.
- An options menu in game (F1, or Back + Start), an FPS counter,
  fullscreen (Alt+Enter), every setting on the command line, portable by
  default.
- A shader cache, crash and freeze reports in the log.
- Windows and Linux / Steam Deck builds.
