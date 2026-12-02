# PS Vita Trophies

Katana ZERO on PS Vita ships a local PS Vita trophy set (`KTNZ00001_00`, `large` policy: 1 Platinum + 22 trophies, 960 points) built by `scripts/make_trophies.py` and driven at runtime by `loader/loader/katana_trophies.c`.

## Requirements on PS Vita

- **PS Vita on retail firmware (HENkaku / Ensō)**: install the [NoTrpDrm](https://github.com/Rinnegatamante/NoTrpDrm) taiHEN plugin under `*main` in `ur0:tai/config.txt` and reboot.
  - NoTrpDrm disables the firmware's NP communication-signature check and `TROPHY.TRP` signature check so unsigned homebrew trophy packs work.
  - **NoNpDrm is not a substitute** — it does not patch trophy signature checks.
  - Without NoTrpDrm, trophy setup fails with `0x8055160c` or `0x80551617`; `katana_trophies.c` logs one `KTNZ_TROPHY disabled: ...` line and disables trophies for the session so gameplay carries on unaffected.
- **Vita3K**: accepts unsigned trophy packs directly with no plugin required.
- **Local-only / PSN caution**: homebrew trophy sets are not registered on Sony's servers. Treat them as local-only and do not sync a console containing homebrew trophy databases with a live PlayStation Network account.

## What is mapped

All 22 Steam achievements for Katana ZERO (Steam app `460950`, `ACH_BEAT_DRAGON`..`ACH_CAT`) are fetched at build time into `work/trophies/cache/` and paired with the Platinum trophy (`id = 0`, *Katana ZERO Platinum*, unlocked automatically by the PS Vita firmware when trophies `1..22` are unlocked).

- **Grades (960 points, `large` policy)**: derived deterministically from Steam's global unlock percentages by `fit_grades` into Sony's `large` point budget (950–1,050 points; 7 Gold + 7 Silver + 8 Bronze = 960 points).
- **`trophies.lock`**: locks the key→ID order (`1` = `ACH_BEAT_DRAGON` through `22` = `ACH_CAT`).
- Achievement names, descriptions, hidden flags, global unlock percentages, and icons are fetched from Steam at build time and are not committed to this repository.

**Keep IDs stable once shipped:** the PS Vita trophy database indexes unlocks by integer `id` (`0..127`), not by achievement key.

### Icons

No trophy PNGs are committed in this repository:

- **Trophies `1..22` (`TROP001.PNG`..`TROP022.PNG`, 240×240 RGBA)**: fetched from Steam's public achievement icon CDN (`shared.fastly.steamstatic.com`) and resized with Lanczos resampling.
- **Set banner (`ICON0.PNG`, 320×176 RGBA)**: drawn from Katana ZERO's own title background and neon logo (`livearea/trophy_icon0.png` generated from the user's APK by `scripts/make_livearea.py`).
- **Platinum (`TROP000.PNG`, 240×240 RGBA) and offline fallbacks**: drawn deterministically at build time by `scripts/make_trophies.py`. Offline builds with no cache fall back to generated placeholders and `trophies.lock` keys rather than failing.

### Web builder

When `.github/workflows/web-builder.yml` deploys the browser VPK builder, it exports Steam achievement metadata to `site/web/base/trophies.json` and bundles the 22 cached icons into a single same-origin `site/web/base/trophy_icons.zip` (~60 KB, generated at deploy time and never committed to git). In the user's browser, `web/worker.js` fetches both files from the same Pages origin (no cross-origin requests to Steam), `web/builder.py` renders `ICON0.PNG` from the user's APK, and packs `sce_sys/trophy/KTNZ00001_00/TROPHY.TRP` and `trophies.tsv` straight into `KatanaZero.vpk`.

## How it is wired

1. **Runtime (`loader/loader/katana_trophies.c`)**:
   - `katana_trophies_init(WORKER_THREAD_CPU_MASK)` runs in `main.c` after `vglInitExtended` and `asyncsave_init`. It reads `app0:trophies.tsv`, loads `SCE_SYSMODULE_NP` and `SCE_SYSMODULE_NP_TROPHY` (linked weakly via `SceNpManager_stub_weak` and `SceNpTrophy_stub_weak`), initialises NP / NP Trophy, creates the trophy context with a zeroed 160-byte signature, runs `SceNpTrophySetupDialog` while pumping `vglSwapBuffers(GL_TRUE)`, verifies `sceNpTrophySetupDialogGetResult()`, seeds the 128-bit unlocked bitmask from `sceNpTrophyGetTrophyUnlockState`, and starts one background worker thread off core 1.
   - `katana_trophies_term()` runs on `game_end()` to abort any in-flight handle, join the worker thread, destroy the trophy context, and unload any sysmodules loaded by the port.
   - Set `trophies=0` in `ux0:data/gms/katanazero/yyl.cfg` to disable trophy initialisation and unlocks.
   - Because `SceNpTrophySetupDialog` requires the PS Vita's Common Dialog memory pool, `main.c` keeps the Common Dialog pool (`vglInitExtended`) whenever `trophies=1` and `app0:trophies.tsv` is present, even if `maximizeMem=1` is set in `yyl.cfg`.
2. **Game hooks (`katana_trophies_install` in `loader/loader/katana_trophies.c`)**:
   - **`gml_Script_trigger_steam_achievement` (`entry_hook`)**: in the Netflix Android 1.1.10 runner, 19 of the 22 achievement triggers still call `trigger_steam_achievement("<ACH_NAME>")`, which forwards to the no-op stub `trigger_xbox_achievement`. Hooking `trigger_steam_achievement` captures the achievement key and queues its trophy ID on the background worker.
   - **`gml_Object_obj_miscmaster_Other_4` (`gml_replace`)**: restores the PC Room Start checks that Android compiled out — `global.level_unlocked > 8` (`ACH_BEAT_DRAGON`) and `global.secret[0,1,3,4,5] > 0.5` (`ACH_SECRET_0`, `ACH_SECRET_1`, `ACH_SECRET_3`, `ACH_SECRET_4`, `ACH_SECRET_5`, and `ACH_ALL_SECRETS` when all 5 keys are found). Because this runs on Room Start, existing saves also catch up for Dragon's tape and collected keys without re-toasting already-unlocked trophies.
   - **`gml_Object_obj_cutscene_bunker_basic_Step_0` (`gml_replace`)**: restores the PC L104 trigger for `ACH_FUNNY_PRANK` (`step == 6 && obj_player.invincible && obj_player.on_fire`), which Android removed.
3. **Build outputs**:
   - `sce_sys/trophy/KTNZ00001_00/TROPHY.TRP` — unencrypted v2 PS Vita trophy pack.
   - `trophies.tsv` — runtime key-to-ID map (`np_comm_id\tKTNZ00001_00`, then `<id>\t<key>`).
   - `NP_COMMUNICATION_ID` is intentionally omitted from `sce_sys/param.sfo`; the PS Vita runtime resolves `app0:sce_sys/trophy/KTNZ00001_00/TROPHY.TRP` from the `SceNpCommunicationId` passed to `sceNpTrophyCreateContext`.

## Testing

### Local checks (no console)

```powershell
# Fetch Steam cache (work/trophies/cache/), build TROPHY.TRP + trophies.tsv, and verify (including psp2pubcmd)
uv run python scripts/make_trophies.py build
uv run python scripts/make_trophies.py verify work/trophies/TROPHY.TRP

# Full PS Vita build (builds TROPHY.TRP + trophies.tsv automatically into KatanaZero.vpk)
uv run build.py --no-deps "<Katana ZERO APK>"

# Unit tests
uv run python -m unittest discover -s tests
```

### Vita3K and console verification checklist

1. **Setup dialog**: launch a freshly installed `KatanaZero.vpk` with `debugMode=1`; confirm `KTNZ_TROPHY setup started (KTNZ00001_00, 22 mapped)`, `KTNZ_TROPHY ready (KTNZ00001_00, <N> already unlocked)`, and `KTNZ_TROPHY hooks: trigger=1 miscmaster=1 bunker_prank=1` are logged, and **Katana ZERO** appears in the Trophies app with 23 entries.
2. **Unlock toast**: trigger an achievement in gameplay (e.g. kill Coffin Head on the Studio set for `ACH_COFFIN_HEAD`, or hang up the phone repeatedly in Factory for `ACH_FACTORY_HANGUP`); confirm the PS Vita trophy notification appears and `KTNZ_TROPHY unlocked #013 (ACH_COFFIN_HEAD)` is logged.
3. **Restored PC-only triggers**: enter a room with `level_unlocked > 8` (`ACH_BEAT_DRAGON`) or all 5 secret keys (`ACH_ALL_SECRETS`), or blow yourself up inside a bunker elevator (`ACH_FUNNY_PRANK`).
4. **Without NoTrpDrm (retail PS Vita only)**: disable NoTrpDrm and launch; confirm setup fails gracefully with `0x8055160c` or `0x80551617`, logs one `KTNZ_TROPHY disabled: ... (install NoTrpDrm under *main for retail firmware)` line, and gameplay carries on unaffected.
5. **Opt-out setting**: set `trophies=0` in `ux0:data/gms/katanazero/yyl.cfg` and confirm `KTNZ_TROPHY disabled: trophies=0` is logged.
