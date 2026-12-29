# Current state

v0.3.0 is published (Windows, Linux, Android; from c3f3080); 0.3.1 (quick
taps, Android window size) is prepared; later work goes under "Next" in
CHANGELOG.md. The repository was set up from Orta
Recomp (v0.1.15): launcher, game-file picker (ISO or folder), F1 menu,
settings, renderer, mixer, crash reports, Android project and the 43
xboxrecomp patches, renamed for Mad Dash (`MadDashRecomp`,
`maddashrecomp.ini`, `MDR_*`, `mdr_*`). The game boots, plays its logos
(skippable), its menus and races on Windows; level loads reboot in place
(`relaunch.c`, `mdr_guest_reboot`, patch 0047). Facts about the game:
`docs/maddash-facts.md`.

## How it fits together

- `tools/recomp.py`: the USA `default.xbe` (or the ISO) -> `gen/` through
  xboxrecomp and patches 0001-0051. Data sections `.data` and `BINKDATA` are
  excluded from the code sweep. 24 seeds from the first boot
  (`tools/mdr_seeds.json`).
- `src/xbe.c`, `tools/recomp.py`: title ID 45530001, the one known dump
  hash and the section layout (keep the two in step).
- `src/guest/`: bring-up (`guest.c`), the dispatch (`program.c`, one
  program; `maddash_names.h`), ICALL/UNIMPL diagnostics
  (`guest_manual.c`, Orta's game hooks removed), crash reports, vertex
  programs on the CPU (`vsh.c`), a placeholder `widescreen.c`.
- `src/hle/d3d_hle.c`: Mad Dash's Direct3D hooks, re-addressed from
  XbSymbolDatabase names and checked in its code: frame clock
  (BlockUntilVerticalBlank, vblank callback), CreateDevice (our window),
  Clear, Present (3925's end of frame; no Swap), KickOff, BlockOnTime;
  per-call tracing (`MDR_D3D_TRACE`, hooks in `d3d_calltrace.c` from
  `tools/gen_d3d_calltrace.py --symbols build/xdk_symbols.txt`); the draw
  path (Orta's, fed from Mad Dash's sources): a push-buffer reader
  (`pb_catch_up`) for what the game writes as NV2A methods itself (vertex
  arrays, texture stages, simple render states, culling), vertex programs
  from Load/SelectVertexShader's program memory, Begin/End through the
  program, `MDR_PB_TRACE=first-last`.
- `src/hle/dsound_hle.c`, `src/audio/`: DirectSound on our mixer
  (GunValkyrie Recomp's December mixer and reverb), with 3936's own rules:
  mix-bin masks, the light HRTF (minifloat taps / 2048), azimuth,
  elevation, distance and front/back share; the reverb from the DSP
  image's effect 0 on the recompiled conversion (0x002882F5); chain():
  the image's crosstalk on bins 6-9 (`docs/maddash-facts.md`, "Sound
  mixing"; tools/dsp_*.py).
- `src/guest/stream_wait.c`: the file stream's consumer yields the guest
  CPU when its poll makes no progress (the console's preemption).
- xboxrecomp patches 0044 (IO status block order), 0045 (the title's
  main thread holds the guest CPU lock) and 0046 (cpuid, pushfd, popfd
  lifted: Bink's CPU check): the stream reader races, found in
  this game (`docs/maddash-facts.md`); 0048 (movsx from bp/sp was a
  zero extension: Bink's IDCT, the movies' wrong blocks). Worth sending upstream, and to
  Orta Recomp, whose main thread also ran unlocked. 0047: a warm reboot
  (the title boots again in the same process; old threads park at the
  guest CPU lock, a boot generation added to 0023's lock). 0023 now also
  GunValkyrie's 20 ms turns (a waiting thread gets the CPU). 0049: Orta's
  0046, xbox_kernel_set_log_path (the kernel log in the log folder,
  --log-dir; guest.c sets it before xbox_kernel_init). From Orta's
  review of upstream v0.19.0: 0015 now lets thread priorities reach the
  host thread (Windows only; Mad Dash sets one: the stream worker,
  time-critical around each read), 0050 read-only opens through the
  host's disk cache (Windows only). Not taken: Orta's TryEnter fix (not
  imported here; it removes the table 0047 resets). 0051, Concept of
  Love's: rcpss/rcpps/rsqrtss/rsqrtps as the Pentium III's 12-bit
  approximations (JSRF's skid sparks); Mad Dash's code has none of them,
  so regenerating changed only recomp_types.h.
  Not taken: Loons Recomp's 0051 (lost function starts) and its texture
  enable test: `docs/archive/loons-fixes-dec-2026.md`.
- `src/hle/input_hle.c`: Orta's input on SDL3, re-addressed for XAPI 3911
  (XGetDevices, XInputOpen/Close/GetState; XGetDeviceChanges runs on the
  masks it keeps current); no rumble (the game calls no XInputSetState);
  quick taps kept for one read (`mdr_input_watch_taps`, input_map.c).
- Not carried over: Orta's pd1 (second program), CRI/Sofdec and AIX (Mad
  Dash uses Bink), Orta's game hooks (widescreen, unlocks, difficulty, intro
  skip, launch guard), its wait trace.

## Next

1. The owner plays the rest of the game (other levels, Adventure's story
   and challenges, split-screen, the attract demo, saves) and sends logs.
   Local multiplayer (as BattleTanx Recompiled's): Gameplay > Local
   multiplayer (off: every controller plays player 1), Assign players
   (each presses in turn; saved as player1..4= by controller GUID),
   bindings per player (Controls' Player line; p2_..p4_ in the ini);
   routing in input_hle.c's route_ports. Two-player split-screen confirmed
   on Windows (16:9, HUD Edges, interpolation, 144 fps): the game splits
   with the window clip (0,0 640x240 / 0,240 640x240); HUD Edges judges
   each piece in its view (views_now from 3D draws' viewports and
   scissors, "d3d: views" in the log), the markers on the shared progress
   line stay with it. 3-4 players (quarters) not yet seen.
2. Races play on Windows (Tiki Village, the King's level): in-place level
   loads, sound effects (3D voices on the crosstalk mixbins), characters,
   music (no cut-outs heard in December; the race stream fed steadily under
   `MDR_DSOUND_TRACE=1`). New sound (Xbox reverb, corrected HRTF,
   crosstalk) checked over a Tiki race in stereo: no clipping, peaks
   -10 to -12 dBFS (highest -5.8), reverb only where the level sets a
   room, no warnings. Deferred 3D settings now wait for the game's
   commit (facts), not yet heard. Night mode (`mixer.c`, off by
   default) has its middle at a race's logged level, -27 dB; not yet
   heard. Head size and 7.1 output (sides
   from 3D sounds only) are in too, neither heard. Open: 5.1, the menus' ambience
   against the music. 3936's per-bin code puts the front share on a 3D
   voice's bins 6 and 8, not 6-7 (facts); we keep 6-7.
3. A boot hung once on Windows (frame 2, `interp 1`, 6x): the main thread
   polls a file request with Sleep(0) (0x0018C620 loop: request +4 <
   wanted; pump 0x0017B290), the stream worker (0x00180D10) waits on its
   request semaphore (queue at +0x4C, the reads ReadFile-with-OVERLAPPED
   via 0x000AD2EB), so the request's completion was never seen. Not seen
   in 8 cloud boots. Suspect: RECOMP_ASYNC_IO's STATUS_PENDING against
   XAPI's OVERLAPPED handling. Instrument if it repeats (the new 0023's
   turns may change it; 3 cloud boots fine).
4. Done and confirmed on Windows (detail in `docs/archive/state-dec-2026.md`):
   frame interpolation (races only; 144 fps by the King's lava at 6x; no
   terrain seams), widescreen (cameras widened, 2D and menu text squeezed
   back), HUD Edges, the Cheats page (`src/guest/unlocks.c`), Skip logos
   (`src/guest/logos.c`), the reverb, the launcher-only build.
5. Keep collecting `[ICALL] Failed` lines from logs into
   `tools/mdr_seeds.json` (`"observed": true`; none in the last race log).
   The 64 MB heap request at boot (docs/maddash-facts.md).
6. Mad Dash's data files: what the disc holds (for the folder check in
   `src/assets.c`), save format.
7. Reverb: the Xbox's (effect 0 in C, checked against the DSP code on
   Mad Dash's image; facts). Each environment change is logged.
8. Android (`android/`): builds (gradlew assembleDebug; the cloud has the
   SDK in /opt/android-sdk, NDK 28.2, CMake 3.31.6, and
   external/libadrenotools' nested submodule). On the owner's RP6 (Adreno
   740, stock driver): Tiki Village at 60 fps, dips only while loading;
   performance hints on. Icons from tools/make_icon.py.
   Touch buttons labelled A B X Y LT RT White Black Start (the owner chose
   Xbox names; actions unknown). The game files: the in-game picker (the
   owner chose it over descore's launcher). Turnip via libadrenotools;
   Mali: Orta's fs_wait/fs_no_in_place/bg_watch; fast cores:
   android_perf.c (GunValkyrie's, from Worms). Lossless Scaling built there
   too (as BattleTanx's): a picked DLL (content://) is copied to
   lossless_scaling/Lossless.dll (overlay.c take_picked_dll).
   Interpolating at 120 Hz (detail, logs 5-21:
   `docs/archive/android-perf-dec-2026.md`): a Tiki race holds 120 fps
   at 1x and 1.5x in the RP6's highest performance mode (at its default
   the GPU clock stays low and the busiest stretches dip to 80-90); 3x
   does not (pictures take turns: wait for the window, record, draw).
   2x (PurpleVK, log 22): 105-120, blending never held off -- the
   setting the owner keeps. Windows (9561ca0, RX 5700 XT): 144 fps at
   6x and 4x. Shared vertex streams save only ~5% (each draw brings its
   own range); keeping unchanged scenery on the GPU across frames would
   save the rest, not a quick change. Measuring:
   `debug.maddashrecomp.gpu_profile` 1-6, the 5 s "gfx: recording / the
   uploads" lines, "interp: the second before / this second". Declined
   by the owner (the jitter risk): submitting the scene before waiting
   for the window (the blend would be predicted, not measured; what 3x
   would need). Not done: texture changes rebind every descriptor set in
   SDL (two draws in three). Release prep (a7bdd07): README Android
   section, review fixes; the APK is built and signed on the owner's PC
   (android/README "Release build"): CI cannot build it (gen/ comes from
   the disc). In the background the game is held as the menu holds it
   (renderer.c background_watch); a lost window: patches/SDL/0004;
   one resized while claimed or its swapchain made: 0005, 0006 ("gfx: pictures WxH, window WxH").

## Testing

- Cloud: gdb (`thread apply all bt`) on a stuck run names the game
  functions; lavapipe (`apt-get install mesa-vulkan-drivers`),
  `SDL_VIDEO_DRIVER=offscreen SDL_AUDIO_DRIVER=dummy`; `MDR_FAST=4`, `MDR_SCREENSHOT=dir`,
  `MDR_CAPTURE=frame`, `MDR_INPUT_SCRIPT` (from Orta; they need the D3D
  and input hooks; "2a" presses on port 2; menu keys kf1/kdown/kenter...
  in ms, the menu's image saved as menu_<ms>.bmp; without MDR_NO_DRAW), `MDR_SCREENSHOT_FROM`, `MDR_NO_DRAW=1`. The cloud's
  files reach the title, Versus' character and level select (title at
  frame ~5880; "5900:right:6,6100:a:6,6500:a:6,7600:a:6"), not races.
- A lifted function against the original x86: `src/guest/bink_diff.c`
  saves guest memory around one call (MDR_BINK_DIFF=n), and Unicorn runs
  the same call from the XBE's code (found Bink's movsx bug, patch 0048).
- Before pushing C changes, check that they build for Windows:
  `x86_64-w64-mingw32-gcc -fsyntax-only` on the changed files (package
  gcc-mingw-w64-x86-64, the include paths from `build/dev/build.ninja`).
  `windows.h` defines `far`, `near` and other words as macros.
- After a patch changes (0047 this time): `git -C external/xboxrecomp
  checkout -- .` and `git -C external/xboxrecomp clean -fd`, then
  configure, so every patch is applied afresh.
- Windows: build from a Developer PowerShell; `--log run.log`, not
  PowerShell redirection. F12 captures a frame, F11 dumps threads.
