# Current state

v0.1.0, the first (alpha) release, published from 93c9812; later work
is listed under "Next" in CHANGELOG.md. The repository was set up from Orta
Recomp (v0.1.15): launcher, game-file picker (ISO or folder), F1 menu,
settings, renderer, mixer, crash reports, Android project and the 43
xboxrecomp patches, renamed for Mad Dash (`MadDashRecomp`,
`maddashrecomp.ini`, `MDR_*`, `mdr_*`). The game boots, plays its logos
(skippable), its menus and races on Windows; level loads reboot in place
(`relaunch.c`, `mdr_guest_reboot`, patch 0047). Facts about the game:
`docs/maddash-facts.md`.

## How it fits together

- `tools/recomp.py`: the USA `default.xbe` (or the ISO) -> `gen/` through
  xboxrecomp and patches 0001-0049. Data sections `.data` and `BINKDATA` are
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
  --log-dir; guest.c sets it before xbox_kernel_init).
- `src/hle/input_hle.c`: Orta's input on SDL3, re-addressed for XAPI 3911
  (XGetDevices, XInputOpen/Close/GetState; XGetDeviceChanges runs on the
  masks it keeps current); no rumble (the game calls no XInputSetState).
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
   line stay with it. 3-4 players (quarters) not yet seen. The item globe
   went back to the middle at each countdown figure and at "You win": the
   figure, drawn large off to the left, lay over it and over_wide kept it
   with it; now its middle must be on a piece that reaches across the
   view's middle (confirmed on Windows; "d3d: HUD edges, frame N" lines
   say why a top-left piece stays in the middle).
2. Races play on Windows (Tiki Village, the King's level): in-place level
   loads, sound effects (3D voices on the crosstalk mixbins), characters,
   music (no cut-outs heard in December; the race stream fed steadily under
   `MDR_DSOUND_TRACE=1`). New sound (Xbox reverb, corrected HRTF,
   crosstalk) checked over a Tiki race in stereo: no clipping, peaks
   -10 to -12 dBFS (highest -5.8), reverb only where the level sets a
   room, no warnings. Gap check: every voice SetPosition is deferred
   (apply 1) and applied at once; the first CommitDeferredSettings is
   logged to see that the game commits. Open: 5.1, the menus' ambience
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
   Interpolating (120 Hz, 1x): 120 fps most of a Tiki race; the busy
   stretches (1100 draws) 82-111, and under 1.5x it holds blending off
   5 s. GPU profile: not pixels (one-pixel draws saved ~2 ms of 10); per
   draw work. The vertex pre-pass now runs one dispatch a program, not a
   draw: busy stretches' pre-pass 3.1-3.9 ms -> 1.2-1.3, 90-114 fps there
   and blending never held off in a Tiki race (3 times before). The
   frame's uploads now go through one kept, cycled staging buffer (a new
   one a frame cost ~5 ms of each game frame): busiest recording 615 ->
   ~350 ms a second, 18 of 22 windows at 120 fps, the lowest 92 (GPU
   10.8 ms then: the dips left are the GPU's). Log lines every 5 s split
   the recording (per draw, uploads, pre-pass). GPU profile modes 5 (one
   triangle a draw) and 6 (no blending reads): each draw's own cost was
   over half the main pass (2.7-3.3 of ~5 ms), so the pre-pass draws read
   their records from a buffer by instance (vout_recs_up, after the
   pre-pass) instead of a uniform push a draw: game-frame pass 5.4 -> 4.6
   ms at ~1080 draws, owner: looks right. Left: two in three draws change
   textures, and SDL then binds every descriptor set again (not ours to
   change without reordering draws or patching SDL). Profile off (log
   16): 26 of 34 windows at 120 fps, 111-119 in most busy ones; blending
   held off twice, once at the race's start (pipelines made, the driver's
   cache saved just before) and once at its busiest (1300 draws, pairing
   8 ms a game frame). The dip's seconds (log 17, logged since a26d752):
   GPU 64-69% busy at 550-615 MHz, the main thread half waiting -- the
   clock not raised. In the RP6's highest performance mode (log 18) a
   whole race at 120, blending never held off (at 1.5x too, log 19). README says so.
   3x (log 20): held off 7 times, even in light scenes, GPU 60-80% busy
   at 615-680 MHz -- the pictures' turn-taking (wait, record, draw) is
   the limit there; the owner settled on 2x (not yet run). PurpleVK
   (a Turnip variant, log 21, its first run, 3x): held off 3 times, not 7;
   submitting 25-50 ms a second (stock 200-500), GPU 56-74% at 615 MHz. Not done:
   submitting the scene before waiting for the window (overlap; the blend
   would be predicted, not measured).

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
- After a patch changes (0023 this time): `git -C external/xboxrecomp
  checkout -- .` and `git -C external/xboxrecomp clean -fd`, then
  configure, so every patch is applied afresh.
- Windows: build from a Developer PowerShell; `--log run.log`, not
  PowerShell redirection. F12 captures a frame, F11 dumps threads.
