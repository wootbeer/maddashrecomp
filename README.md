# Mad Dash Recomp: Mad Dash Racing (2001 Xbox) Recompiled and Port

You will need the game files from a licensed copy in order to play it.

A native PC port of Mad Dash Racing, made by statically recompiling the
Xbox game with [xboxrecomp](https://github.com/sp00nznet/xboxrecomp), with
graphics, audio and input of its own on [SDL 3](https://libsdl.org). Built
the same way as, and from the code of,
[Orta Recomp](https://github.com/wootbeer/ortarecomp).

Unofficial, and not affiliated with the rights holders. **No game data is
included.** You need your own copy of the game to play this.

**Alpha.** The game boots, its menus work and races play, but it has not
been played through yet: expect bugs. If something looks wrong, try with
Frame interp. off (F1 > Advanced) and report it (below).

For Windows, Linux / Steam Deck (Linux is untested so far) and Android
(64-bit ARM handhelds and phones; see [Android](#android)).

## Features

- **Higher resolutions:** render at 1x to 8x the original resolution.
- **Widescreen:** 16:9 or 21:9 with a wider view in races, or the original
  4:3; the menus and HUD kept in shape, the race HUD centred or out at the
  screen's edges. Bars, stretch or zoom to fit any window or screen.
- **Anti-aliasing:** MSAA up to 8x, or FXAA; anisotropic texture filtering
  up to 16x.
- **Smooth motion:** frame interpolation above 60 fps in races, for high
  refresh rate displays (beta), or Lossless Scaling's frame generation with
  your own copy of Lossless Scaling (experimental). On a weak PC, a steady
  30 fps (Display > Frame rate) with the game at full speed.
- **Color correction:** brightness, contrast, gamma and saturation, a CRT
  look, optional TV softening, and bloom.
- **Sound:** 3D positional audio through the Xbox's HRTF filters, on
  stereo speakers, headphones, 5.1 or 7.1 surround, the game's room reverb, a
  night mode and a master volume.
- **Controls:** controllers, keyboard and mouse, every button rebindable
  for each player. The menus work with the mouse too.
- **Local multiplayer:** up to 4 players on their own controllers (or one
  on the keyboard and mouse); choose who is player 1-4 in F1 > Gameplay >
  Assign players. Off, every controller plays player 1. Two-player
  split-screen tested; three and four players not yet.
- **Cheats:** unlock every character and every level (versus and story)
  without changing your save.
- **Extras:** skip the boot logos or the launcher, an FPS counter,
  fullscreen (Alt+Enter), portable by default, every setting on the
  command line.
- **Shader cache:** shaders are built while you play the first time and
  saved for next time.
- **Easy setup:** point the launcher at your disc image or game folder.
  No runtimes to install.
- **Crash and freeze reports** written to a log, to attach to bug reports.

## Game Files

You need Mad Dash Racing (USA), either:

- a disc image (`.iso`, `.xiso`, or a compressed `.chd` made with
  `chdman createdvd` or `createcd`), or
- a folder with the extracted game (`default.xbe` and its `media` folder).

default.xbe SHA-256:
33a763e8494d386bfa25ea99ac29fff19ef813ab50a8ef569f0ab00d5b43b273

On first launch, choose Game files in the launcher and pick your disc image
or folder. A disc image is copied into the app's data folder.

Settings, saves and game files are kept in the app's own folder (a
`portable.txt` there marks it). Delete `portable.txt` to use your user
folder instead.

## Playing

- F1, or Back + Start on a controller: the options menu (resolution,
  anti-aliasing, aspect ratio, picture, sound, controls, cheats and more).
- Alt+Enter: fullscreen.
- Keyboard: the arrow keys and WASD, Enter is Start, Tab is Back; F1 >
  Controls shows and changes every key and button.
- Command line: `--boot` starts the game without the launcher, and any
  setting can be given for that run, e.g.
  `MadDashRecomp --boot --scale 4 --msaa 4 --aspect 16:9`.
  `--import-iso FILE` imports a disc image without the launcher. `--help`
  lists them all.
- Needs a 64-bit PC with a Vulkan graphics driver: Windows 10/11, or Linux
  / Steam Deck (glibc 2.35 or newer: Steam Deck, Ubuntu 22.04 and newer).
  No Visual C++ runtime needed on Windows.

## Frame Generation

Options (F1) > Advanced > Frame gen.:  
**Interp.** blends the game's own frames (ours), in races; menus are shown
as drawn. On Android it wants a 120 Hz screen, and on a handheld its
highest performance mode: on a Retroid Pocket 6 at its default the GPU's
clock stays low and the busiest stretches of a race dropped to 80-90 fps
(blending is then held off for a few seconds); at the highest, a whole
race held 120 at 1x and 1.5x, 105-120 at 2x with blending never held
off (3x did not: 80-85 fps).  
**LS 2x/3x/4x** uses Lossless Scaling's frame generation (LSFG 3.1) to show
two to four pictures per game frame, 120 to 240 fps from the game's 60, so
it wants a screen that fast. It needs your own copy of
[Lossless Scaling](https://store.steampowered.com/app/993090/Lossless_Scaling/)'s
`Lossless.dll`: found in Steam's default library folder, in
`lossless_scaling` next to the settings, or chosen with the Lossless.dll
line. **LS mode** Performance is lighter on the GPU and rougher in fast
motion. Turning Lossless Scaling on or off takes effect at the next start.
On Android, choose your `Lossless.dll` (copied from your PC) with the
Lossless.dll line: it is copied into the app; phone GPUs may be too slow
for it. Experimental. Nothing from Lossless Scaling is in this repository or a
release.

## Android

- Install `MadDashRecomp-v<version>-android.apk` from the release (allow
  installs from your browser or file manager when asked). Later releases
  install over it and keep your settings and saves; an updater such as
  Obtainium can fetch them from the GitHub releases.
- Needs Android 11 or newer, a 64-bit ARM device and Vulkan 1.1. Tested on
  a Retroid Pocket 6 (Adreno 740); other devices, and Mali GPUs in
  particular, are untested.
- At the first start, **Game files > Disc image...** picks your `.iso` or `.chd`
  with the system file picker; its files are copied into the app's private
  storage, so the image can be deleted afterwards.
- The system Back button opens and closes the options menu (F1 on PC); its
  Quit closes the app. Controllers work as on PC. On-screen touch controls
  show while no controller is connected (Options > Touch controls: when,
  size, opacity); their buttons are labelled with the Xbox pad's names.
- **Performance:** a race holds 60 fps at the default settings. For 120
  with frame interpolation (Advanced > Frame gen.), use a 120 Hz screen
  and the handheld's highest performance mode (see
  [Frame Generation](#frame-generation)).
- **GPU driver** (Advanced): a custom Adreno driver such as Turnip, from
  the zip it comes in (with its `meta.json`); used from the next start.
  System goes back to the device's own.
- After a crash the next start offers to share the log; it can be shared
  any time by long-pressing the app icon, **Share log**.

## Steam Deck / Linux

- Extract the `linux-x86_64` download and run `MadDashRecomp`.
- Set up the game files once in Desktop Mode (the file picker needs it), or
  put your disc image next to the executable before the first launch and it
  is imported automatically.
- Then add `MadDashRecomp` to Steam as a non-Steam game to play in Gaming
  Mode (its Properties can take `MadDashRecomp.png`, next to it, as the
  icon); the launcher and the F1 menu work with the Deck's controls (View +
  Menu opens the menu in game).

## Reporting Issues

Every run writes `maddashrecomp.log` to the data folder (the app's folder
when portable, the default; otherwise `%APPDATA%\MadDashRecomp\MadDashRecomp`
on Windows, `~/.local/share/MadDashRecomp/MadDashRecomp` on Linux and Steam
Deck); the run before is kept as `maddashrecomp-previous.log`. After a crash
or a freeze, attach that log (the previous one if you have started the game
again) to your report in the GitHub Issues section, with what you were
doing. On Android, share it from the app icon (long-press, **Share
log**). `xbox_kernel.log` is written next to it; `--data-dir DIR` and
`--log-dir DIR` put the data and the logs somewhere else for that run.

## Building

See [BUILDING.md](BUILDING.md).

## Issues and Limitations

Known:
- Alpha: tested in the menus and on some levels on Windows; not played
  through, and not yet tested on Linux or the Steam Deck.
- Frame interpolation can show odd frames in some scenes.
- The first time you play a level it can be slow for a few seconds while
  shaders build ("Building shaders" shows in the corner). After that they're
  saved. New versions rebuild them once.
- Switching between 4:3 and widescreen takes effect at the next race.
- Three- and four-player split-screen has not been tested yet.
- Android: tested on one device (Retroid Pocket 6, Adreno); Mali GPUs and
  the touch buttons' actions in every menu and race are not yet tested.
- USA version only.

Else:
- Please see the "Issues" section in GitHub.

## Credits

- [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) by sp00nz and
  contributors: the recompiler and the Xbox kernel layer this port runs on
- [SDL](https://libsdl.org): windowing, graphics, audio and input
- [lsfg-vk](https://github.com/PancakeTAS/lsfg-vk) (MIT) and
  [DXVK](https://github.com/doitsujin/dxvk)'s shader compiler (zlib), through
  `lib/lsfg` from BattleTanx: Global Assault Recompiled: Lossless Scaling
  frame generation
- [SPIRV-Headers](https://github.com/KhronosGroup/SPIRV-Headers) (MIT), for
  building that
- [libadrenotools](https://github.com/bylaws/libadrenotools) (BSD-2-Clause):
  custom GPU drivers on Android
- [glslang](https://github.com/KhronosGroup/glslang) (BSD and others, see
  its license): the game's vertex programs made into GPU shaders of their own
- [libchdr](https://github.com/rtissera/libchdr) (BSD-3-Clause, with
  LZMA SDK, miniz, Zstandard and dr_flac): CHD disc images
- Orta Recomp and Concept of Love: the code this port started from

## License

The project's own code is GPL-3.0; see [COPYING](COPYING). Third-party
licenses are in [licenses/](licenses). The game itself remains the property
of its rights holders.
