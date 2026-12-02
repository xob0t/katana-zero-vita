"""Tests for scripts/make_trophies.py and web builder trophy packing (no network required)."""

import io
import json
import sys
import tempfile
import unittest
import zipfile
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import patch

from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "web")]

import builder  # noqa: E402
import make_trophies  # noqa: E402
import prepare_apk  # noqa: E402


def _png_bytes(size=(64, 64), color=(180, 40, 120, 255)) -> bytes:
    img = Image.new("RGBA", size, color)
    buf = io.BytesIO()
    img.save(buf, format="PNG")
    return buf.getvalue()


def _fake_ssr_html(keys: list[str]) -> bytes:
    achs = []
    pcts = {}
    for i, key in enumerate(keys, start=1):
        achs.append(
            {
                "api_name": key,
                "internal_key": str(i),
                "name": f"Title {i}",
                "description": f"Desc for {key}",
                "hidden": i % 2 == 1,
                "icon_achieved": f"icon_{i}.jpg",
            }
        )
        pcts[str(i)] = max(1.0, 65.0 - i * 2.7)
    ssr = {
        "renderContext": {
            "queryData": json.dumps(
                {
                    "queries": [
                        {"queryKey": ["achievements", "460950", "schema_v2"], "state": {"data": {"groups": [{"achievements": achs}]}}},
                        {"queryKey": ["achievements", "460950", "globalpercentages"], "state": {"data": {"percentages": pcts}}},
                    ]
                }
            )
        }
    }
    return f'<html><script type="application/json" id="valve-ssr-data">{json.dumps(ssr)}</script></html>'.encode("utf-8")


class TrophyTests(unittest.TestCase):
    def test_committed_lock_has_all_22_contiguous_achievements(self):
        entries = make_trophies.read_lock()
        self.assertEqual(len(entries), 22)
        self.assertEqual([tid for tid, _ in entries], list(range(1, 23)))
        keys = {k for _, k in entries}
        for must_have in ("ACH_BEAT_DRAGON", "ACH_BEAT_GAME", "ACH_ALL_SECRETS", "ACH_FUNNY_PRANK", "ACH_GOLD", "ACH_HARDMODE", "ACH_CAT"):
            self.assertIn(must_have, keys)

    def test_validate_np_comm_id_rejects_retail(self):
        self.assertEqual(make_trophies.validate_np_comm_id("KTNZ00001_00"), "KTNZ00001_00")
        with self.assertRaises(make_trophies.TrophyError):
            make_trophies.validate_np_comm_id("NPWR12345_00")
        with self.assertRaises(make_trophies.TrophyError):
            make_trophies.validate_np_comm_id("BAD")

    def test_fit_grades_large_22_trophies(self):
        entries = make_trophies.read_lock()
        items = [(key, 2.0 + idx * 2.5) for idx, (_, key) in enumerate(entries)]
        fit = make_trophies.fit_grades(items, "large")
        self.assertTrue(fit.feasible)
        self.assertEqual(fit.counts, (7, 7, 8))
        self.assertEqual(fit.points, 960)
        self.assertTrue(950 <= fit.points <= 1050)
        # Rarest 7 items must receive Gold.
        self.assertEqual(fit.grades[:7], ("G",) * 7)

    def test_fetch_build_verify_and_offline_cache_reuse(self):
        entries = make_trophies.read_lock()
        keys = [k for _, k in entries]
        ssr_bytes = _fake_ssr_html(keys)
        pct_bytes = json.dumps(
            {"achievementpercentages": {"achievements": [{"name": k, "percent": 2.5 + i * 2.5} for i, k in enumerate(keys)]}}
        ).encode("utf-8")
        icon_jpg = _png_bytes((64, 64))
        calls = []

        def fake_http(url, headers):
            calls.append(url)
            if "steamcommunity.com/stats/" in url:
                return ssr_bytes
            if "GetGlobalAchievementPercentagesForApp" in url:
                return pct_bytes
            return icon_jpg

        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td) / "trophies"
            la_dir = Path(td) / "livearea"
            la_dir.mkdir()
            (la_dir / "trophy_icon0.png").write_bytes(_png_bytes((320, 176), (10, 20, 30, 255)))

            trp_path, tsv_path, tset = make_trophies.build_trophies(
                out_dir=out_dir,
                livearea_dir=la_dir,
                http_get=fake_http,
                log=lambda _m: None,
            )
            self.assertEqual(tset.np_comm_id, "KTNZ00001_00")
            self.assertEqual(len(tset.all_trophies), 23)
            self.assertEqual(tset.points, 960)
            self.assertEqual(make_trophies.verify_trp(trp_path, use_pubcmd=True), [])

            tsv_lines = tsv_path.read_text(encoding="utf-8").splitlines()
            self.assertEqual(tsv_lines[0], "np_comm_id\tKTNZ00001_00")
            self.assertEqual(len(tsv_lines), 23)
            self.assertEqual(tsv_lines[1], "1\tACH_BEAT_DRAGON")
            self.assertEqual(tsv_lines[16], "16\tACH_FUNNY_PRANK")

            # Rebuilding offline reuses the verified cache without hitting HTTP.
            calls.clear()
            trp2, _, _ = make_trophies.build_trophies(
                out_dir=out_dir,
                livearea_dir=la_dir,
                offline=True,
                http_get=fake_http,
                log=lambda _m: None,
            )
            self.assertEqual(calls, [])
            self.assertEqual(trp2.read_bytes(), trp_path.read_bytes())

    def test_offline_fallback_without_cache(self):
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td) / "trophies"
            trp_path, tsv_path, tset = make_trophies.build_trophies(
                out_dir=out_dir,
                livearea_dir=Path(td) / "no_livearea",
                offline=True,
                log=lambda _m: None,
            )
            self.assertEqual(len(tset.all_trophies), 23)
            self.assertEqual(tset.points, 960)
            self.assertEqual(make_trophies.verify_trp(trp_path, use_pubcmd=False), [])
            self.assertTrue(tsv_path.is_file())

    def test_export_web_meta_and_same_origin_icons_zip(self):
        with tempfile.TemporaryDirectory() as td:
            icon_path = Path(td) / "icon1.png"
            icon_bytes = _png_bytes((64, 64), (210, 40, 90, 255))
            icon_path.write_bytes(icon_bytes)
            tset = make_trophies.TrophySet(
                np_comm_id="KTNZ00001_00",
                policy="large",
                version="01.00",
                parental_level=0,
                title="Katana ZERO",
                detail="Trophies for Katana ZERO.",
                platinum=None,
                items=(
                    make_trophies.TrophyItem(
                        id=1, key="ACH_BEAT_DRAGON", grade="B", hidden=True,
                        name="The Dragon's tape", detail="Complete The Dragon's tape.",
                        icon_path=icon_path,
                    ),
                ),
            )
            meta = make_trophies.export_web_meta(tset)
            item = meta["items"][0]
            self.assertNotIn("icon_url", item)
            self.assertNotIn("icon_urls", item)
            zip_bytes, count = make_trophies.export_web_icons_zip(tset)
            self.assertEqual(count, 1)
            with zipfile.ZipFile(io.BytesIO(zip_bytes), "r") as zf:
                self.assertEqual(zf.namelist(), ["1.bin"])
                self.assertEqual(zf.read("1.bin"), icon_bytes)

    def test_web_builder_packs_trophies_from_meta_and_icons_zip(self):
        entries = make_trophies.read_lock()
        tset = make_trophies.resolve_trophy_set(entries, None)
        meta = make_trophies.export_web_meta(tset)

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            base = root / "base"
            base.mkdir()
            for name, _ in builder.VPK_FILES:
                (base / name).write_bytes(b"base")
            (base / "trophies.json").write_text(json.dumps(meta), encoding="utf-8")
            with zipfile.ZipFile(base / "trophy_icons.zip", "w", zipfile.ZIP_STORED) as izf:
                izf.writestr("1.bin", _png_bytes((64, 64), (200, 10, 10, 255)))

            apk = root / "in.apk"
            with zipfile.ZipFile(apk, "w") as z:
                z.writestr(prepare_apk.MANIFEST, b"m")
                z.writestr(prepare_apk.KEEP_LIB, b"lib")
                z.writestr("assets/game.droid", b"data")

            def fake_prepare(_, dest, glyphs, *, log):
                Path(dest).write_bytes(b"game")

            def fake_art(_, dest, *, log):
                for name, _ in builder.LIVEAREA:
                    (Path(dest) / name).write_bytes(b"png")
                (Path(dest) / "trophy_icon0.png").write_bytes(_png_bytes((320, 176), (5, 10, 15, 255)))

            out_vpk = root / "KatanaZero.vpk"
            with (
                patch.object(prepare_apk, "prepare", fake_prepare),
                patch.object(builder.make_livearea, "game_art", fake_art),
                redirect_stdout(io.StringIO()),
            ):
                builder.build(apk, out_vpk, base)

            with zipfile.ZipFile(out_vpk) as z:
                names = set(z.namelist())
                self.assertIn("sce_sys/trophy/KTNZ00001_00/TROPHY.TRP", names)
                self.assertIn("trophies.tsv", names)
                trp_tmp = root / "extracted.trp"
                trp_tmp.write_bytes(z.read("sce_sys/trophy/KTNZ00001_00/TROPHY.TRP"))
                self.assertEqual(make_trophies.verify_trp(trp_tmp, use_pubcmd=True), [])
                tsv = z.read("trophies.tsv").decode("utf-8").splitlines()
                self.assertEqual(tsv[0], "np_comm_id\tKTNZ00001_00")
                self.assertEqual(len(tsv), 23)

    def test_extract_trp_rejects_path_traversal(self):
        with tempfile.TemporaryDirectory() as td:
            dest = Path(td) / "out"
            for bad_name in ("../outside.txt", "a/b.txt", "a\\b.txt", "/abs.txt", "C:evil.txt", "..", "."):
                archive = make_trophies.TrpArchive(
                    version=2,
                    file_size=64,
                    dev_flag=0,
                    sha1=b"\x00" * 20,
                    sha1_ok=True,
                    entries=(make_trophies.TrpEntry(name=bad_name, offset=64, size=3, flag=0, data=b"bad"),),
                )
                with self.assertRaises(make_trophies.TrophyError):
                    make_trophies.extract_trp(archive, dest)
            self.assertFalse((Path(td) / "outside.txt").exists())

    def test_malformed_nested_ssr_json_raises_steam_fetch_error(self):
        bad_ssr = '<html><script type="application/json" id="valve-ssr-data">{"renderContext":{"queryData":"{bad"}}</script></html>'
        with self.assertRaises(make_trophies.SteamFetchError):
            make_trophies.parse_community_ssr(bad_ssr, "460950")

    def test_legacy_html_without_api_names_fails_cleanly(self):
        legacy_html = (
            b'<div class="achieveRow"><div class="achieveImgHolder"><img src="https://example.com/a.jpg"></div>'
            b'<div class="achieveTxt"><h3>The Dragon\'s tape</h3><h5>Complete it.</h5></div></div>'
        )
        with tempfile.TemporaryDirectory() as td:
            with self.assertRaises(make_trophies.SteamFetchError):
                make_trophies.fetch_steam(
                    Path(td) / "cache",
                    download_icons=False,
                    http_get=lambda _u, _h: legacy_html,
                    api_key="",
                    log=lambda _m: None,
                )


if __name__ == "__main__":
    unittest.main()
