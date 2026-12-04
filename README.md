# katana-zero-vita

PS Vita port of [Katana ZERO](https://store.steampowered.com/app/460950/Katana_ZERO/). It runs the Netflix Android
release (1.1.10). No game files are included: you need your own APK.

## [Build the game for your Vita in the browser →](https://xob0t.github.io/katana-zero-vita/web/)

The [web builder](https://xob0t.github.io/katana-zero-vita/web/) turns your APK into an installable VPK in about a
minute. Nothing to install on your computer, and your APK isn't uploaded anywhere.

1. Install kubridge, FdFix and `libshacccg.suprx` on the Vita. For PS Vita trophies on retail firmware, also install
   [NoTrpDrm](https://github.com/Rinnegatamante/NoTrpDrm) under `*main` in `ur0:tai/config.txt` (optional; without it
   the game still runs with trophies disabled — see [docs/trophies.md](docs/trophies.md)).
2. Open the web builder, drop in the Katana ZERO APK (Netflix Android release, version 1.1.10) and save the
   `KatanaZero.vpk` it makes. An APK bundle works too (APKMirror's `.apkm`, `.xapk` or `.apks`) if it includes the
   armeabi-v7a split.
3. Copy the VPK to `ux0:VPK/` and install it with VitaShell.
4. For the best experience, overclock: install [PSVshell](https://github.com/Electry/PSVshell) and give the game a
   500 MHz CPU profile. Without it the heavy rooms drop more frames (the loader alone sets 444 MHz).

The first launch compiles the graphics shaders into `ux0:data/shader_cache/KTNZ00001` and takes about a minute; a
status screen shows it. Later launches start the game in about 20 seconds. To update, build a new VPK and
install it over the old one. Saves are kept. Older builds kept the shader cache in
`KTNZ00001/v2` (512 folders); current builds compile a new cache once, on the first launch after the update, and
never read that folder again, so it can be deleted.

The game writes a log to `ux0:data/gms/shared/yyl.log` and keeps the previous launch's log as `yyl.old.log`. The log
files stay under 4 MB in all. `logging=0` in `yyl.cfg` turns the log off ([settings](docs/settings.md)).

### Moving progress between PC and Vita

The Vita keeps the story progress in the same file format as the Steam version, so the file can be copied either way.
Only the story progress moves; options, speedrun times and achievements stay on each system.

- Vita: `ux0:data/gms/katanazero/assets/KatanaSave.zero`
- PC: `%LOCALAPPDATA%\Katana_ZERO\KatanaSave.zero`. The game also keeps a copy named `KatanaSave<number>.zero` there (one
  per Steam account) and loads it first, so when copying to the PC, replace both files.

Copy with the game closed on both sides. The first launch of this version converts an existing Vita save and keeps
the original as `KatanaSave.zero.vita-backup`. A file the Vita doesn't recognize (edited, or from another PC game
version) is copied to `KatanaSave.zero.unrecognized-1` (then `-2`, ...) before anything can overwrite it, and the Vita
continues from its own last progress. If that copy can't be made (memory card full), the file is left exactly as it is:
the Vita keeps its progress in its own save slot until a later launch can make the copy.

## About the port

The game's Android runner (`libyoyo.so`) runs on the Vita through
[YoYo Loader Vita](https://github.com/Rinnegatamante/yoyoloader_vita), vendored in `loader/` from upstream `e32f68f`.
The loader patches the game in over 100 places (most with bit-for-bit identical results) and fixes vitaGL bugs that
caused a freeze and a crash.

### Performance

At 500 MHz, nearly every room holds 60 fps — including Bunker Pt. 2, Mansion, Studio, Club, Chinatown and every stage
of the secret Psychiatrist fight. Only the heaviest scenes (such as the minecart room at ~55 fps, or running without a
500 MHz overclock) dip below 60; as in the original, the game slows down with the frame rate.

- **30 FPS in combat** (**GRAPHICS → 30 FPS IN COMBAT**, off by default): runs combat and boss rooms at a steady 30 fps
  with the game's clock doubled (30 Hz input) while other rooms stay at 60. Saved and applied from the next room. With
  the latest optimizations it is mostly unnecessary unless you play without an overclock or enable heavy effects like
  bloom.

### Gameplay & visual differences

Every change below can be undone in `ux0:data/gms/katanazero/yyl.cfg`; see [docs/changes.md](docs/changes.md) for the
full list.

- **Enemy AI**: enemies think every other frame while hits still land on time (**GAME → ENEMY AI** turns this off).
- **Controls**: no touch controls — the front touch screen does nothing and the touch-only CONTROLS page is hidden.
- **Graphics defaults**: bloom, shaders, and restart/rewind FX start off (bloom cuts frame rate heavily in some rooms);
  re-enable them in **GRAPHICS**.
- **Simpler heavy-scene effects**: less lighting, lighter smoke/fog/explosions, no slow-mo HUD battery sparks, and no
  flamethrower flame lights.
- **Replays & rewind**: end-of-level VHS replays, the bunker montage, slow-mo ghosts, and death rewinds run on a native
  compact C engine (4 MB fixed LZ4 pool; `replays=2` restores the original GML recorder).
- **Chinatown stutter fix**: stops retrying rim shading in `chinatown_4` after it drops below 60 fps, avoiding repeated
  stutters on entry and restart (`lagLatch=0` restores the original behaviour).

### PC rules by default

The Android release tweaks combat timing and timers compared to PC; this port restores the PC rules by default:

- **Enemy timing & combat**: PC attack timing, melee cooldowns, and slash/smoke/death slow-mo rules (Android delays
  first attacks and shots by a few frames, hiding the bullet in the opening tutorial slow-mo). Switch back with
  **GAME → ENEMY TIMING: ANDROID** (`enemyTiming=1`).
- **Level timers & slow-mo**: PC time limits and slow-mo meter (Android makes time limits 1.5× and slow-mo 2× as long).
  Switch back with **GAME → TIMER & SLOW-MO: ANDROID** (`timerSlowmo=1`).

## Building from source

See [docs/BUILDING.md](docs/BUILDING.md): one `uv run build.py` command on Windows (no WSL) or Linux, how to
install a source build, and how the web builder is built.

## Changes to the loader

- Imports needed by runners built with NDK r26+: fortified libc, `*_l` locale functions, `pthread_rwlock_*`,
  bionic `readdir`, time functions.
- JNI object arrays hold real element pointers, so extension functions can take several strings.
- `loader/loader/netflix.c` replaces the `NetflixIntegration` extension offline. Cloud save slots are stored in
  `ux0:data/gms/<game>/assets/netflix/<slot>.sav`. Leaderboards and telemetry do nothing.
- `loader/loader/katana_trophies.c` hooks the game's achievement unlocks to native PS Vita trophies (`KTNZ00001_00`,
  22 achievements plus Platinum; see [docs/trophies.md](docs/trophies.md)).
- The game-specific speedups are in `loader/loader/`, mostly one file each; [docs/DEVELOPING.md](docs/DEVELOPING.md)
  maps them to their files, settings and the `exp_*` flags that turn each change off for comparison.

## Acknowledgements

- Askiisoft and Devolver Digital for Katana ZERO, and Netflix for the Android release this port runs.
- Rinnegatamante for [YoYo Loader Vita](https://github.com/Rinnegatamante/yoyoloader_vita), which this port is
  built on, and for [vitaGL](https://github.com/Rinnegatamante/vitaGL),
  [vitaShaRK](https://github.com/Rinnegatamante/vitaShaRK), the Vita port of
  [OpenAL Soft](https://github.com/Rinnegatamante/openal-soft) and the softfp VitaSDK packages.
- TheFloW for the original .so loader that YoYo Loader grew from, and for
  [kubridge](https://github.com/TheOfficialFloW/kubridge), [FdFix](https://github.com/TheOfficialFloW/FdFix) and
  VitaShell.
- JohnnyonFlame for GMLoader, which YoYo Loader uses as a reference.
- bythos14 for [SceShaccCgExt](https://github.com/bythos14/SceShaccCgExt) and frangarcj for
  [OpenSL ES](https://github.com/frangarcj/opensles) on the Vita.
- The [VitaSDK](https://vitasdk.org) team, and Team Molecule for HENkaku and Ensō.
- [Pyodide](https://pyodide.org), Pillow, python-lz4 and pyelftools, which run the web builder.

## License

Licensed under the [GNU General Public License v3.0](LICENSE).
