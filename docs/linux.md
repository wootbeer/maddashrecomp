# Linux and Steam Deck

The owner cannot test on Linux or a Steam Deck, so this keeps in one place
what has to stay true for them, what other ports of ours learned the hard
way, and what to do at release. The cloud sessions run the Linux build
(headless), so boot, menus and the file layer are exercised there; a Deck,
Gaming Mode, Wayland/gamescope and real controllers are not.

## Rules for code

- **Case.** Linux file names are case-sensitive; discs and extraction tools
  write any case (DEFAULT.XBE, MEDIA, Media). The game's own files go
  through the kernel layer, which finds any case (patch 0001: each name as
  written first, then case-insensitively). Our own code that opens a game
  file or folder by name must do the same: `join_any_case` in
  `src/assets.c`, `SDL_GlobDirectory(..., SDL_GLOB_CASEINSENSITIVE, ...)`
  as `start_guest` in `src/main.c`. Compare names with `SDL_strcasecmp`.
- **Separators.** Xbox paths (`D:\...`, `\Device\CdRom0\...`) use `\` and
  stay inside the kernel layer, which turns them into host paths. Host
  paths we build use `/` (accepted on Windows too); when reading a host
  path, accept both `/` and `\` (Windows gives `\`).
- **No Windows-only calls** outside `#ifdef _WIN32` (with a Linux branch:
  `shift_held` in `main.c`, the relaunch in `src/guest/relaunch.c`, the
  crash report).
- **Where files go.** Settings, saves, logs and imported game files live in
  `mdr_data_dir()`: next to the executable (portable.txt), or SDL's
  per-user folder (`~/.local/share/MadDashRecomp/MadDashRecomp`) when that
  folder cannot be written to. Never the current directory: Steam starts
  a non-Steam game from wherever it likes.
- **Paths with spaces and non-ASCII** (a Deck's SD card is under
  `/run/media/<user>/<label>/`): always quote in scripts, never split.

## Already in place (from Orta Recomp and GunValkyrie Recomp)

- xboxrecomp patches for POSIX: 0001 (case lookup, path parity, HDD
  folder), 0014 (a missing folder asked for with a trailing slash is "not
  found"), 0031 (the whole guest address space reserved up front: the
  Linux/Deck start crash), 0032 (open relative to a directory's handle),
  0033 (the cache drives' format kept, the directory search reset).
- The folder check finds `default.xbe` and the `game` folder in any case
  (GunValkyrie Recomp's fix).
- `tools/package.py`: Linux tarball (keeps the executable bit), stripped
  binary (symbols kept in `build-release/` for crash reports), and a
  warning when the binary needs a glibc newer than 2.35.
- Crash reports on Linux (`src/guest/crash_report.c`), C++ runtime linked
  statically in releases (`CMakeLists.txt`).
- The file picker on Linux uses the desktop portal or zenity: it needs
  Desktop Mode on a Deck.

## At release

1. Build on Ubuntu 22.04 (WSL2 works), `python tools/package.py`; the
   glibc line must say 2.35 or lower, no WARNING.
2. README: add a "Steam Deck / Linux" section (as Orta Recomp's): extract
   the `linux-x86_64` tarball, run `MadDashRecomp`; set up the game files
   once in Desktop Mode (the picker needs it), or put the disc image next
   to the executable before the first start and it is imported; then add
   it to Steam as a non-Steam game for Gaming Mode. Requirements: glibc
   2.35 or newer (Steam Deck, Ubuntu 22.04 and newer), Vulkan. Say where
   the log is (next to the executable, or the per-user folder above).
3. Ask a Deck or Linux player to check: first start (portable.txt made
   next to the executable), the game files from a folder whose names are
   in capitals, a race (an in-place reboot loads every level), saves kept
   after a restart, the F1 menu with the Deck's controls (View + Menu),
   sound, Gaming Mode at 800p and with an external display, frame
   interpolation at the Deck's refresh rate.
