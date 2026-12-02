"""Builds KatanaZero.vpk from the user's APK, in the browser.

web/worker.js runs this under Pyodide with the scripts from scripts/ next to it, so the web build makes exactly
what `prepare_apk.py` and `make_livearea.py` make on the command line. The VPK holds the prebuilt loader
(eboot.bin, param.sfo, LiveArea template), the LiveArea art drawn from the APK and game.apk itself, which the loader
reads from app0: when it is there.
"""
import json
import os
import sys
import tempfile
import zipfile

from PIL import Image

import make_livearea
import make_trophies
import prepare_apk

VPK_FILES = (  # base file -> path in the VPK
    ("eboot.bin", "eboot.bin"),
    ("param.sfo", "sce_sys/param.sfo"),
    ("template.xml", "sce_sys/livearea/contents/template.xml"),
)
LIVEAREA = (
    ("icon0.png", "sce_sys/icon0.png"),
    ("bg0.png", "sce_sys/livearea/contents/bg0.png"),
    ("startup.png", "sce_sys/livearea/contents/startup.png"),
)


_opened = None  # (path, temporary folder, ApkFiles) of the last APK inspect() accepted, for build()


def _close():
    global _opened
    if _opened:
        _opened[2].close()
        _opened[1].cleanup()
        _opened = None


def _open(path):
    """ApkFiles for `path`; an APK bundle is unpacked once (into the same virtual filesystem) and kept for build()."""
    global _opened
    if _opened and _opened[0] == path:
        return _opened[2]
    _close()
    work = tempfile.TemporaryDirectory()
    try:
        apk = prepare_apk.open_apk(path, work.name, log=lambda line: None)
    except BaseException:
        work.cleanup()
        raise
    _opened = (path, work, apk)
    return apk


def inspect(path):
    """Checks that `path` is an APK or APK bundle (APKM, XAPK, APKS) this port can use. Returns a dict for the page."""
    _close()  # the page mounts each chosen file at the same path, so never reuse an earlier one
    try:
        apk = _open(path)
        problem = prepare_apk.apk_problem(apk.names)
        if problem:
            _close()
            return {"ok": False, "error": problem}
        with apk.open(prepare_apk.KEEP_LIB) as runner:
            version = prepare_apk.runner_version(runner)
        if apk.paths == [path]:
            _close()  # a plain APK is cheap to open again; only an unpacked bundle is worth keeping
    except zipfile.BadZipFile:
        _close()
        return {"ok": False, "error": "This file is not an APK."}
    except ValueError as exc:
        _close()
        return {"ok": False, "error": str(exc)}
    result = {"ok": True, "version": version}
    if not version:
        result["warning"] = prepare_apk.UNKNOWN_RUNNER
    return result


def build(apk, out, base, glyphs=True, log=print, progress=lambda value, label: None):
    """Writes the VPK to `out` from the APK or APK bundle `apk` and the prebuilt loader files in the folder `base`."""
    if log is print:
        stdout = sys.stdout
        log = lambda line: print(line, file=stdout)
    stages = (
        ("game.droid:", 0.45, "Patching the game runner"),
        ("libyoyo.so:", 0.8, "Writing game.apk"),
        ("wrote ", 0.85, "Drawing the LiveArea art"),
        ("LiveArea", 0.9, "Packing the VPK"),
    )

    def stage_log(line):
        log(line)
        for prefix, value, label in stages:
            if line.startswith(prefix):
                progress(value, label)

    try:
        _build(apk, out, base, glyphs, log, progress, stage_log)
    finally:
        _close()  # frees an unpacked bundle
    progress(1.0, "Done")


def _build(apk, out, base, glyphs, log, progress, stage_log):
    # Pyodide's output and stage files live in the same virtual filesystem.
    with tempfile.TemporaryDirectory(dir=os.path.dirname(out) or ".") as work:
        game_apk = os.path.join(work, "game.apk")
        progress(0.02, "Recompressing the textures")
        files_in = _open(apk)
        prepare_apk.prepare(files_in, game_apk, glyphs, log=stage_log)
        # the art reads game.droid from the (inner) APK that holds it
        game = prepare_apk.game_data_member(files_in.names)
        make_livearea.game_art(files_in.path_of(game) if game else apk, work, log=stage_log)
        files = [(os.path.join(base, src), dst) for src, dst in VPK_FILES]
        files += [(os.path.join(work, src), dst) for src, dst in LIVEAREA]
        trophies_meta_path = os.path.join(base, "trophies.json")
        if os.path.isfile(trophies_meta_path):
            with open(trophies_meta_path, encoding="utf-8") as mf:
                meta = json.load(mf)
            icon_bytes_by_id = {}
            icons_zip_path = os.path.join(base, "trophy_icons.zip")
            if os.path.isfile(icons_zip_path):
                try:
                    with zipfile.ZipFile(icons_zip_path, "r") as izf:
                        names = set(izf.namelist())
                        for item in meta.get("items", ()):
                            tid = int(item["id"])
                            member = f"{tid}.bin"
                            if member in names:
                                icon_bytes_by_id[tid] = izf.read(member)
                except zipfile.BadZipFile:
                    pass
            icon0_path = os.path.join(work, "trophy_icon0.png")
            icon0_img = None
            if os.path.isfile(icon0_path):
                with Image.open(icon0_path) as im:
                    icon0_img = im.convert("RGBA")
            comm_id, trp_bytes, tsv_bytes = make_trophies.build_from_web_meta(
                meta, icon0_image=icon0_img, icon_bytes_by_id=icon_bytes_by_id
            )
            trp_out = os.path.join(work, "TROPHY.TRP")
            tsv_out = os.path.join(work, "trophies.tsv")
            with open(trp_out, "wb") as f:
                f.write(trp_bytes)
            with open(tsv_out, "wb") as f:
                f.write(tsv_bytes)
            files.append((trp_out, f"sce_sys/trophy/{comm_id}/TROPHY.TRP"))
            files.append((tsv_out, "trophies.tsv"))
            log(f"Trophies: {comm_id} ({len(icon_bytes_by_id)}/{len(meta.get('items', ()))} icons)")
        files.append((game_apk, "game.apk"))
        staged_vpk = os.path.join(work, "output.vpk")
        with zipfile.ZipFile(staged_vpk, "w", zipfile.ZIP_STORED) as vpk:
            for src, dst in files:
                info = zipfile.ZipInfo(dst, (2020, 1, 1, 0, 0, 0))
                with open(src, "rb") as fi, vpk.open(info, "w", force_zip64=False) as fo:
                    for chunk in iter(lambda: fi.read(1 << 22), b""):
                        fo.write(chunk)
        size = os.path.getsize(staged_vpk)
        os.replace(staged_vpk, out)
        log(f"{os.path.basename(out)}: {size / 1e6:.0f} MB")
