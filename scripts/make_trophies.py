"""PS Vita trophy pack (TROPHY.TRP v2) builder, Steam fetcher, grade fitter, verifier and CLI for Katana ZERO.

    uv run python scripts/make_trophies.py fetch [--force]
    uv run python scripts/make_trophies.py build [--out DIR] [--offline] [--force]
    uv run python scripts/make_trophies.py meta --out PATH [--icons-zip PATH] [--offline]
    uv run python scripts/make_trophies.py verify [TROPHY.TRP] [--no-pubcmd]
    uv run python scripts/make_trophies.py dump TROPHY.TRP [--extract DIR]

Achievement names, descriptions, hidden flags, global unlock percentages and icons are fetched from public, keyless
Steam endpoints for Katana ZERO (app 460950) at build time into work/trophies/cache/ and are never committed in this
repository. Stable integer IDs (1..22) live in the committed trophies.lock file so shipped PS Vita trophy databases
never shift. Offline with no cache, builds fall back to generated placeholders and trophies.lock keys.
"""

from __future__ import annotations

import argparse
import hashlib
import html as html_lib
import html.parser
import http.client
import io
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
import zipfile
from collections.abc import Callable, Sequence
from dataclasses import dataclass
from pathlib import Path, PurePosixPath, PureWindowsPath

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]

NP_COMM_ID = "KTNZ00001_00"
STEAM_APP_ID = "460950"
POLICY = "large"
VERSION = "01.00"
PARENTAL_LEVEL = 0
TITLE = "Katana ZERO"
DETAIL = "Trophies for Katana ZERO."
PLATINUM_NAME = "Katana ZERO Platinum"
PLATINUM_DETAIL = "Unlock every trophy in Katana ZERO."
DEFAULT_LOCK_FILE = ROOT / "trophies.lock"
DEFAULT_WORK_DIR = ROOT / "work" / "trophies"

TRP_MAGIC = 0xDCA24D00
TRP_VERSION = 2
TRP_HEADER_SIZE = 64
TRP_ENTRY_SIZE = 64
TRP_ALIGN = 16
TRP_HEADER_FMT = ">IIQIII20s16s"
TRP_ENTRY_FMT = ">32sQQI12s"

UNSIGNED_SIGNATURE = "<!--Sce-Np-Trophy-Signature: " + ("x" * 320) + "-->\n"

MAX_TROPHIES = 128
MAX_NAME_BYTES = 127
MAX_DETAIL_BYTES = 1023
ICON0_SIZE = (320, 176)
TROPHY_ICON_SIZE = (240, 240)

NP_COMM_ID_RE = re.compile(r"^[A-Z0-9]{9}_\d\d$")
RETAIL_PREFIXES = ("NPWR",)
GRADE_POINTS = {"P": 0, "B": 15, "S": 30, "G": 90}
POLICY_POINTS = {"large": (950, 1050), "small": (285, 315), "freemium": (15, 315)}
IDEAL_GRADE_RATIOS = (15, 30, 55)

CACHE_SCHEMA_VERSION = 1
USER_AGENT = "Mozilla/5.0 (compatible; katana-zero-vita-trophies/1.0)"
COMMUNITY_STATS_URL = "https://steamcommunity.com/stats/{appid}/achievements?l={lang}"
GLOBAL_PCT_URL = "https://api.steampowered.com/ISteamUserStats/GetGlobalAchievementPercentagesForApp/v2/?gameid={appid}"
SCHEMA_FOR_GAME_URL = (
    "https://api.steampowered.com/ISteamUserStats/GetSchemaForGame/v2/?key={key}&appid={appid}&l={lang}"
)
ICON_CDN_BASES = (
    "https://shared.fastly.steamstatic.com/community_assets/images/apps/{appid}/{filename}",
    "https://shared.akamai.steamstatic.com/community_assets/images/apps/{appid}/{filename}",
    "https://cdn.akamai.steamstatic.com/steamcommunity/public/images/apps/{appid}/{filename}",
)

_SSR_SCRIPT_RE = re.compile(
    r'<script\b[^>]*\bid=["\']valve-ssr-data["\'][^>]*>(.*?)</script>',
    re.DOTALL | re.IGNORECASE,
)
_PCT_RE = re.compile(r"(\d+(?:\.\d+)?)\s*%")
_KEY_QUERY_RE = re.compile(r'(?i)([?&]key=)[^&#\s\'"]*')

_PUBCMD_CANDIDATES = (
    Path(r"C:\Program Files (x86)\SCE\PSP2\Tools\Publishing Tools\bin\psp2pubcmd.exe"),
    Path(r"C:\Program Files\SCE\PSP2\Tools\Publishing Tools\bin\psp2pubcmd.exe"),
)

# Grade palettes: (bg_top, bg_bottom, frame_outer, frame_inner, fill_circle, text_color)
_GRADE_PALETTES: dict[str, tuple[tuple[int, int, int], ...]] = {
    "P": ((14, 20, 34), (20, 30, 50), (168, 212, 240), (92, 138, 178), (22, 38, 62), (242, 236, 220)),
    "G": ((28, 22, 14), (42, 32, 16), (232, 184, 72), (164, 122, 42), (56, 42, 18), (246, 238, 214)),
    "S": ((20, 22, 28), (32, 36, 44), (196, 204, 214), (124, 134, 148), (40, 44, 54), (240, 242, 246)),
    "B": ((22, 16, 18), (38, 22, 18), (212, 140, 88), (144, 88, 52), (54, 30, 20), (242, 232, 214)),
}

_FONT_CANDIDATES = (
    "segoeuib.ttf",
    "arialbd.ttf",
    "DejaVuSans-Bold.ttf",
    "LiberationSans-Bold.ttf",
)


class TrophyError(ValueError):
    pass


class SteamFetchError(RuntimeError):
    pass


@dataclass(frozen=True)
class SteamAchievement:
    api_name: str | None
    name: str
    description: str
    hidden: bool
    percent: float | None
    icon_url: str
    icon_file: str | None = None
    icon_sha256: str | None = None

    @property
    def identifier(self) -> str:
        return self.api_name if self.api_name else self.name


@dataclass(frozen=True)
class SteamCache:
    steam_app_id: str
    cache_dir: Path
    achievements: tuple[SteamAchievement, ...]
    sources: dict[str, dict[str, str]]
    cache_sha256: str
    complete: bool = True

    def icon_path(self, achievement: SteamAchievement) -> Path | None:
        if not achievement.icon_file:
            return None
        path = self.cache_dir / achievement.icon_file
        return path if path.is_file() else None


@dataclass(frozen=True)
class GradeFit:
    grades: tuple[str, ...]
    points: int
    feasible: bool
    counts: tuple[int, int, int]


@dataclass(frozen=True)
class TrophyItem:
    id: int
    key: str | None
    grade: str
    hidden: bool
    name: str
    detail: str
    icon_path: Path | None = None
    icon_url: str = ""


@dataclass(frozen=True)
class TrophySet:
    np_comm_id: str
    policy: str
    version: str
    parental_level: int
    title: str
    detail: str
    platinum: TrophyItem | None
    items: tuple[TrophyItem, ...]

    @property
    def all_trophies(self) -> tuple[TrophyItem, ...]:
        return (self.platinum, *self.items) if self.platinum is not None else self.items

    @property
    def points(self) -> int:
        return sum(GRADE_POINTS[t.grade] for t in self.all_trophies)


@dataclass(frozen=True)
class TrpEntry:
    name: str
    offset: int
    size: int
    flag: int
    data: bytes


@dataclass(frozen=True)
class TrpArchive:
    version: int
    file_size: int
    dev_flag: int
    sha1: bytes
    sha1_ok: bool
    entries: tuple[TrpEntry, ...]

    def get(self, name: str) -> TrpEntry | None:
        return next((e for e in self.entries if e.name == name), None)


HttpFetcher = Callable[[str, dict[str, str]], bytes]


def _sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _write_atomic(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    part = path.with_name(f"{path.name}.{os.getpid()}.part")
    part.write_bytes(data)
    os.replace(part, path)


def _write_if_changed(path: Path, data: bytes) -> None:
    if path.is_file() and path.read_bytes() == data:
        return
    _write_atomic(path, data)


def _truncate_utf8(text: str, max_bytes: int) -> str:
    raw = text.encode("utf-8")
    if len(raw) <= max_bytes:
        return text
    ellipsis = "..."
    budget = max(0, max_bytes - len(ellipsis))
    trimmed = raw[:budget].decode("utf-8", errors="ignore").rstrip()
    return trimmed + ellipsis


def _sanitize_text(text: str, *, max_bytes: int, single_line: bool, fallback: str) -> str:
    cleaned = text.replace("\r\n", "\n").replace("\r", "\n")
    cleaned = "".join(" " if (ord(ch) < 0x20 and ch != "\n") else ch for ch in cleaned)
    if single_line:
        cleaned = " ".join(cleaned.splitlines())
    cleaned = cleaned.strip()
    if not cleaned:
        cleaned = fallback
    return _truncate_utf8(cleaned, max_bytes)


def validate_np_comm_id(comm_id: str) -> str:
    if not isinstance(comm_id, str) or not NP_COMM_ID_RE.fullmatch(comm_id):
        raise TrophyError(f"np_comm_id {comm_id!r} must match ^[A-Z0-9]{{9}}_\\d\\d$")
    if any(comm_id.startswith(prefix) for prefix in RETAIL_PREFIXES):
        raise TrophyError(f"refusing retail np_comm_id {comm_id!r}")
    return comm_id


# ---------------------------------------------------------------- ID lock (`trophies.lock`)


def read_lock(path: Path = DEFAULT_LOCK_FILE) -> list[tuple[int, str]]:
    """Read the committed TSV ID lock (`<id>\\t<steam_id>`)."""
    if not path.is_file():
        raise TrophyError(f"trophy lock file not found: {path}")
    entries: list[tuple[int, str]] = []
    seen_ids: set[int] = set()
    seen_keys: set[str] = set()
    for lineno, raw_line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        stripped = raw_line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        parts = raw_line.split("\t")
        if len(parts) != 2 or not re.fullmatch(r"\d+", parts[0]) or not parts[1].strip():
            raise TrophyError(f"{path}:{lineno}: invalid lock line {raw_line!r}")
        tid = int(parts[0])
        key = parts[1]
        if not (1 <= tid < MAX_TROPHIES):
            raise TrophyError(f"{path}:{lineno}: trophy id {tid} out of range 1..{MAX_TROPHIES - 1}")
        if tid in seen_ids or key in seen_keys:
            raise TrophyError(f"{path}:{lineno}: duplicate id or key ({tid}, {key!r})")
        seen_ids.add(tid)
        seen_keys.add(key)
        entries.append((tid, key))
    entries.sort(key=lambda pair: pair[0])
    if not entries:
        raise TrophyError(f"{path}: lock file is empty")
    expected = list(range(1, len(entries) + 1))
    if [tid for tid, _ in entries] != expected:
        raise TrophyError(f"{path}: locked IDs must be contiguous 1..{len(entries)}")
    return entries


# ---------------------------------------------------------------- Steam fetcher + cache


def _redact_url(url: str) -> str:
    parts = urllib.parse.urlsplit(url)
    if not parts.query:
        return _KEY_QUERY_RE.sub(r"\1<STEAM_WEB_API_KEY>", url)
    pairs = urllib.parse.parse_qsl(parts.query, keep_blank_values=True)
    redacted = [(k, "<STEAM_WEB_API_KEY>" if k.lower() == "key" else v) for k, v in pairs]
    return urllib.parse.urlunsplit(parts._replace(query=urllib.parse.urlencode(redacted)))


def default_http_get(url: str, headers: dict[str, str]) -> bytes:
    req_headers = {"User-Agent": USER_AGENT, **headers}
    try:
        request = urllib.request.Request(url, headers=req_headers)
        with urllib.request.urlopen(request, timeout=30) as response:
            return response.read()
    except (urllib.error.URLError, http.client.HTTPException, OSError, TimeoutError, ValueError) as error:
        raise SteamFetchError(f"GET {_redact_url(url)} failed: {error}") from None


def _parse_percent(value: object) -> float | None:
    if value is None or isinstance(value, bool):
        return None
    try:
        pct = float(value)
    except (TypeError, ValueError):
        return None
    return pct if math.isfinite(pct) and 0.0 <= pct <= 100.0 else None


def _icon_url_from_field(appid: str, value: str) -> str:
    value = value.strip()
    if not value:
        return ""
    if value.startswith(("http://", "https://")):
        return value
    return ICON_CDN_BASES[0].format(appid=appid, filename=value)


def _fallback_icon_urls(appid: str, icon_url: str) -> list[str]:
    if not icon_url:
        return []
    urls = [icon_url]
    filename = icon_url.rsplit("/", 1)[-1]
    if filename and not filename.startswith("http"):
        for template in ICON_CDN_BASES:
            candidate = template.format(appid=appid, filename=filename)
            if candidate not in urls:
                urls.append(candidate)
    return urls


def parse_community_ssr(html_text: str, appid: str) -> list[SteamAchievement] | None:
    match = _SSR_SCRIPT_RE.search(html_text)
    if not match:
        return None
    try:
        ssr = json.loads(match.group(1))
    except json.JSONDecodeError as error:
        raise SteamFetchError(f"Invalid valve-ssr-data JSON: {error}") from error
    render_ctx = ssr.get("renderContext") if isinstance(ssr, dict) else None
    raw_query_data = render_ctx.get("queryData") if isinstance(render_ctx, dict) else None
    if raw_query_data is None:
        return None
    if isinstance(raw_query_data, str):
        try:
            query_data = json.loads(raw_query_data)
        except json.JSONDecodeError as error:
            raise SteamFetchError(f"Invalid valve-ssr-data queryData JSON: {error}") from error
    elif isinstance(raw_query_data, dict):
        query_data = raw_query_data
    else:
        return None
    queries = query_data.get("queries") if isinstance(query_data, dict) else None
    if not isinstance(queries, list):
        return None

    schema_data = None
    pct_by_internal: dict[str, float] = {}
    for entry in queries:
        if not isinstance(entry, dict):
            continue
        qkey = entry.get("queryKey")
        if not isinstance(qkey, list) or not qkey or qkey[0] != "achievements":
            continue
        state = entry.get("state")
        data = state.get("data") if isinstance(state, dict) else None
        if not isinstance(data, dict):
            continue
        if qkey[-1] == "schema_v2":
            schema_data = data
        elif qkey[-1] == "globalpercentages":
            raw_pcts = data.get("percentages")
            if isinstance(raw_pcts, dict):
                for k, v in raw_pcts.items():
                    parsed_pct = _parse_percent(v)
                    if parsed_pct is not None:
                        pct_by_internal[str(k)] = parsed_pct

    if schema_data is None:
        return None
    groups = schema_data.get("groups")
    if not isinstance(groups, list):
        return []

    achievements: list[SteamAchievement] = []
    for group in groups:
        if not isinstance(group, dict):
            continue
        if group.get("archived") or group.get("developeronly") or group.get("ispublic") is False:
            continue
        for item in group.get("achievements") or []:
            if not isinstance(item, dict) or item.get("archived"):
                continue
            api_name = str(item.get("api_name") or "").strip()
            name = str(item.get("name") or "").strip()
            if not api_name and not name:
                continue
            internal_key = item.get("internal_key")
            pct = pct_by_internal.get(str(internal_key)) if internal_key is not None else None
            achievements.append(
                SteamAchievement(
                    api_name=api_name or None,
                    name=name or api_name,
                    description=str(item.get("description") or "").strip(),
                    hidden=bool(item.get("hidden", False)),
                    percent=pct,
                    icon_url=_icon_url_from_field(appid, str(item.get("icon_achieved") or "")),
                )
            )
    return achievements


class _LegacyAchieveParser(html.parser.HTMLParser):
    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self.achievements: list[SteamAchievement] = []
        self._div_depth = 0
        self._row_depth: int | None = None
        self._img_holder_depth: int | None = None
        self._pct_tag: str | None = None
        self._pct_nest = 0
        self._in_h3 = self._in_h5 = self._got_h3 = self._got_h5 = False
        self._name_parts: list[str] = []
        self._desc_parts: list[str] = []
        self._pct_parts: list[str] = []
        self._icon_url = ""
        self._icon_from_holder = False

    def _finish_row(self) -> None:
        if self._row_depth is None:
            return
        name = " ".join("".join(self._name_parts).split())
        if name:
            desc = " ".join("".join(self._desc_parts).split())
            pct_match = _PCT_RE.search(" ".join("".join(self._pct_parts).split()))
            pct = _parse_percent(pct_match.group(1)) if pct_match else None
            self.achievements.append(
                SteamAchievement(
                    api_name=None,
                    name=name,
                    description=desc,
                    hidden=False,
                    percent=pct,
                    icon_url=self._icon_url.strip(),
                )
            )
        self._row_depth = self._img_holder_depth = self._pct_tag = None
        self._pct_nest = 0
        self._in_h3 = self._in_h5 = False

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        attr_map = {k.lower(): (v or "") for k, v in attrs}
        classes = {tok.lower() for tok in attr_map.get("class", "").split()}
        if tag == "div":
            self._div_depth += 1
            if "achieverow" in classes:
                self._finish_row()
                self._row_depth = self._div_depth
                self._got_h3 = self._got_h5 = self._icon_from_holder = False
                self._name_parts, self._desc_parts, self._pct_parts = [], [], []
                self._icon_url = ""
                return
        if self._row_depth is None:
            return
        if tag == "div" and "achieveimgholder" in classes and self._img_holder_depth is None:
            self._img_holder_depth = self._div_depth
        if self._pct_tag is not None:
            if tag == self._pct_tag:
                self._pct_nest += 1
        elif "achievepercent" in classes:
            self._pct_tag = tag
            self._pct_nest = 1
        if tag == "h3" and not self._got_h3:
            self._in_h3 = True
        elif tag == "h5" and not self._got_h5:
            self._in_h5 = True
        elif tag == "img":
            src = attr_map.get("src", "").strip()
            if src:
                if self._img_holder_depth is not None and not self._icon_from_holder:
                    self._icon_url = src
                    self._icon_from_holder = True
                elif not self._icon_url:
                    self._icon_url = src

    def handle_endtag(self, tag: str) -> None:
        if self._row_depth is not None:
            if tag == "h3" and self._in_h3:
                self._in_h3 = False
                self._got_h3 = True
            elif tag == "h5" and self._in_h5:
                self._in_h5 = False
                self._got_h5 = True
            if self._pct_tag is not None and tag == self._pct_tag:
                self._pct_nest -= 1
                if self._pct_nest <= 0:
                    self._pct_tag = None
                    self._pct_nest = 0
        if tag == "div":
            if self._img_holder_depth is not None and self._div_depth == self._img_holder_depth:
                self._img_holder_depth = None
            if self._row_depth is not None and self._div_depth == self._row_depth:
                self._finish_row()
            self._div_depth = max(0, self._div_depth - 1)

    def handle_data(self, data: str) -> None:
        if self._row_depth is None:
            return
        if self._in_h3:
            self._name_parts.append(data)
        if self._in_h5:
            self._desc_parts.append(data)
        if self._pct_tag is not None:
            self._pct_parts.append(data)

    def close(self) -> None:
        super().close()
        self._finish_row()


def parse_community_page(html_text: str, appid: str) -> list[SteamAchievement]:
    ssr_items = parse_community_ssr(html_text, appid)
    if ssr_items:
        return ssr_items
    parser = _LegacyAchieveParser()
    parser.feed(html_text)
    parser.close()
    if parser.achievements:
        return parser.achievements
    raise SteamFetchError(f"Could not find achievements in Steam Community stats page for app {appid}")


def parse_global_percentages(raw_bytes: bytes) -> dict[str, float]:
    try:
        payload = json.loads(raw_bytes.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise SteamFetchError(f"Invalid global percentages JSON: {error}") from error
    container = payload.get("achievementpercentages") if isinstance(payload, dict) else None
    items = container.get("achievements") if isinstance(container, dict) else None
    if not isinstance(items, list):
        return {}
    out: dict[str, float] = {}
    for entry in items:
        if isinstance(entry, dict) and "name" in entry and "percent" in entry:
            parsed_pct = _parse_percent(entry["percent"])
            if parsed_pct is not None:
                out[str(entry["name"])] = parsed_pct
    return out


def parse_schema_for_game(raw_bytes: bytes) -> list[SteamAchievement]:
    try:
        payload = json.loads(raw_bytes.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise SteamFetchError(f"Invalid GetSchemaForGame JSON: {error}") from error
    raw_items = (
        payload.get("game", {}).get("availableGameStats", {}).get("achievements")
        if isinstance(payload, dict)
        else None
    )
    if not isinstance(raw_items, list) or not raw_items:
        raise SteamFetchError("GetSchemaForGame response has no achievements")
    out: list[SteamAchievement] = []
    for entry in raw_items:
        if not isinstance(entry, dict):
            continue
        api_name = str(entry.get("name") or "").strip()
        if not api_name:
            continue
        out.append(
            SteamAchievement(
                api_name=api_name,
                name=str(entry.get("displayName") or api_name).strip(),
                description=str(entry.get("description") or "").strip(),
                hidden=bool(int(entry.get("hidden") or 0)),
                percent=None,
                icon_url=str(entry.get("icon") or "").strip(),
            )
        )
    return out


def _safe_icon_filename(achievement: SteamAchievement, index: int) -> str:
    tail = achievement.icon_url.rsplit("/", 1)[-1].split("?", 1)[0]
    ext = Path(tail).suffix.lower()
    if ext not in (".jpg", ".jpeg", ".png", ".webp"):
        ext = ".jpg"
    stem = re.sub(r"[^A-Za-z0-9._-]+", "_", achievement.identifier).strip("._") or f"ach_{index:03d}"
    url_hash = _sha256(achievement.icon_url.encode("utf-8"))[:10]
    return f"{index:03d}_{stem[:40]}_{url_hash}{ext}"


def _compute_cache_sha256(
    steam_app_id: str,
    sources: dict[str, dict[str, str]],
    achievements: list[dict],
    *,
    complete: bool,
) -> str:
    payload = {
        "schema_version": CACHE_SCHEMA_VERSION,
        "steam_app_id": steam_app_id,
        "complete": complete,
        "sources": sources,
        "achievements": achievements,
    }
    return _sha256(json.dumps(payload, sort_keys=True, ensure_ascii=False).encode("utf-8"))


def load_cache(cache_dir: Path, *, allow_partial: bool = False) -> SteamCache | None:
    manifest_path = cache_dir / "manifest.json"
    stamp_path = cache_dir / "stamp.txt"
    if not manifest_path.is_file() or not stamp_path.is_file():
        return None
    try:
        data = json.loads(manifest_path.read_text(encoding="utf-8"))
        stamp_text = stamp_path.read_text(encoding="utf-8").strip()
    except (OSError, UnicodeDecodeError, json.JSONDecodeError):
        return None
    if (
        not isinstance(data, dict)
        or data.get("schema_version") != CACHE_SCHEMA_VERSION
        or str(data.get("steam_app_id")) != STEAM_APP_ID
    ):
        return None
    raw_achievements = data.get("achievements")
    sources = data.get("sources") or {}
    recorded_sha = data.get("cache_sha256")
    recorded_complete = data.get("complete", True)
    if (
        not isinstance(raw_achievements, list)
        or not raw_achievements
        or not isinstance(sources, dict)
        or not isinstance(recorded_sha, str)
        or not isinstance(recorded_complete, bool)
    ):
        return None
    expected_sha = _compute_cache_sha256(STEAM_APP_ID, sources, raw_achievements, complete=recorded_complete)
    if expected_sha != recorded_sha or stamp_text != recorded_sha:
        return None

    achievements: list[SteamAchievement] = []
    missing_icons = 0
    for entry in raw_achievements:
        if not isinstance(entry, dict):
            return None
        icon_file = entry.get("icon_file")
        icon_sha = entry.get("icon_sha256")
        icon_url = str(entry.get("icon_url") or "")
        if icon_file:
            icon_path = cache_dir / icon_file
            if not icon_path.is_file():
                return None
            if icon_sha and _sha256(icon_path.read_bytes()) != icon_sha:
                return None
        elif icon_url:
            missing_icons += 1
        achievements.append(
            SteamAchievement(
                api_name=entry.get("api_name"),
                name=str(entry.get("name") or ""),
                description=str(entry.get("description") or ""),
                hidden=bool(entry.get("hidden", False)),
                percent=_parse_percent(entry.get("percent")),
                icon_url=icon_url,
                icon_file=icon_file,
                icon_sha256=icon_sha,
            )
        )
    is_complete = recorded_complete and missing_icons == 0
    if not is_complete and not allow_partial:
        return None
    return SteamCache(
        steam_app_id=STEAM_APP_ID,
        cache_dir=cache_dir,
        achievements=tuple(achievements),
        sources=sources,
        cache_sha256=recorded_sha,
        complete=is_complete,
    )


def fetch_steam(
    cache_dir: Path,
    *,
    force: bool = False,
    download_icons: bool = True,
    http_get: HttpFetcher | None = None,
    api_key: str | None = None,
    log: Callable[[str], None] = print,
) -> SteamCache:
    if not force and download_icons:
        cached = load_cache(cache_dir, allow_partial=False)
        if cached is not None:
            return cached
    getter = http_get or default_http_get
    key = api_key if api_key is not None else os.environ.get("STEAM_WEB_API_KEY")
    raw_dir = cache_dir / "raw"
    icons_dir = cache_dir / "icons"
    sources: dict[str, dict[str, str]] = {}
    raw_files: list[tuple[str, bytes]] = []

    if key:
        schema_url = SCHEMA_FOR_GAME_URL.format(
            key=urllib.parse.quote(key, safe=""),
            appid=STEAM_APP_ID,
            lang="english",
        )
        raw_schema = getter(schema_url, {})
        raw_files.append(("schema_english.json", raw_schema))
        sources["raw/schema_english.json"] = {"url": _redact_url(schema_url), "sha256": _sha256(raw_schema)}
        items = parse_schema_for_game(raw_schema)
        # Supplement hidden descriptions from the community page when GetSchemaForGame omits them.
        if any(a.hidden and not a.description for a in items):
            try:
                comm_url = COMMUNITY_STATS_URL.format(appid=STEAM_APP_ID, lang="english")
                raw_comm = getter(comm_url, {"Cookie": "Steam_Language=english"})
                comm_items = parse_community_page(raw_comm.decode("utf-8", errors="replace"), STEAM_APP_ID)
                by_api = {a.api_name: a for a in comm_items if a.api_name}
                by_name = {a.name.casefold(): a for a in comm_items if a.name}
                merged = []
                for item in items:
                    sup = by_api.get(item.api_name) or by_name.get(item.name.casefold())
                    if sup and not item.description and sup.description:
                        merged.append(
                            SteamAchievement(
                                api_name=item.api_name,
                                name=item.name,
                                description=sup.description,
                                hidden=item.hidden,
                                percent=sup.percent,
                                icon_url=item.icon_url or sup.icon_url,
                            )
                        )
                    else:
                        merged.append(item)
                items = merged
            except SteamFetchError:
                pass
    else:
        comm_url = COMMUNITY_STATS_URL.format(appid=STEAM_APP_ID, lang="english")
        raw_comm = getter(comm_url, {"Cookie": "Steam_Language=english"})
        raw_files.append(("community_english.html", raw_comm))
        sources["raw/community_english.html"] = {"url": comm_url, "sha256": _sha256(raw_comm)}
        items = parse_community_page(raw_comm.decode("utf-8", errors="replace"), STEAM_APP_ID)
        if not any(a.api_name for a in items):
            raise SteamFetchError(
                f"Steam Community page for app {STEAM_APP_ID} returned legacy HTML without achievement api_names"
            )

    # Fetch global unlock percentages for rarity-based grade fitting.
    pct_by_api: dict[str, float] = {}
    try:
        pct_url = GLOBAL_PCT_URL.format(appid=STEAM_APP_ID)
        raw_pct = getter(pct_url, {})
        raw_files.append(("global_percentages.json", raw_pct))
        sources["raw/global_percentages.json"] = {"url": pct_url, "sha256": _sha256(raw_pct)}
        pct_by_api = parse_global_percentages(raw_pct)
    except SteamFetchError as error:
        log(f"Trophies: note: global percentages unavailable ({error}); using page values")

    merged_items: list[SteamAchievement] = []
    for item in items:
        pct = pct_by_api.get(item.api_name) if item.api_name and item.api_name in pct_by_api else item.percent
        merged_items.append(
            SteamAchievement(
                api_name=item.api_name,
                name=item.name,
                description=item.description,
                hidden=item.hidden,
                percent=pct,
                icon_url=item.icon_url,
            )
        )

    for fname, blob in raw_files:
        _write_atomic(raw_dir / fname, blob)

    final_items: list[SteamAchievement] = []
    missing_icons = 0
    for idx, item in enumerate(merged_items, start=1):
        icon_file = None
        icon_sha = None
        if download_icons and item.icon_url:
            fname = _safe_icon_filename(item, idx)
            rel = f"icons/{fname}"
            dest = icons_dir / fname
            if not force and dest.is_file():
                icon_bytes = dest.read_bytes()
                icon_file = rel
                icon_sha = _sha256(icon_bytes)
            else:
                downloaded = None
                for candidate in _fallback_icon_urls(STEAM_APP_ID, item.icon_url):
                    try:
                        downloaded = getter(candidate, {})
                        break
                    except SteamFetchError:
                        continue
                if downloaded:
                    _write_atomic(dest, downloaded)
                    icon_file = rel
                    icon_sha = _sha256(downloaded)
                else:
                    missing_icons += 1
                    log(f"Trophies: warning: could not download icon for {item.identifier}; using placeholder")
        elif item.icon_url:
            missing_icons += 1
        final_items.append(
            SteamAchievement(
                api_name=item.api_name,
                name=item.name,
                description=item.description,
                hidden=item.hidden,
                percent=item.percent,
                icon_url=item.icon_url,
                icon_file=icon_file,
                icon_sha256=icon_sha,
            )
        )

    serialized = [
        {
            "api_name": a.api_name,
            "name": a.name,
            "description": a.description,
            "hidden": a.hidden,
            "percent": a.percent,
            "icon_url": a.icon_url,
            "icon_file": a.icon_file,
            "icon_sha256": a.icon_sha256,
        }
        for a in final_items
    ]
    complete = download_icons and missing_icons == 0
    cache_sha = _compute_cache_sha256(STEAM_APP_ID, sources, serialized, complete=complete)
    manifest = {
        "schema_version": CACHE_SCHEMA_VERSION,
        "steam_app_id": STEAM_APP_ID,
        "complete": complete,
        "sources": sources,
        "achievements": serialized,
        "cache_sha256": cache_sha,
    }
    _write_atomic(cache_dir / "manifest.json", (json.dumps(manifest, indent=2, ensure_ascii=False) + "\n").encode("utf-8"))
    _write_atomic(cache_dir / "stamp.txt", (cache_sha + "\n").encode("utf-8"))
    return SteamCache(
        steam_app_id=STEAM_APP_ID,
        cache_dir=cache_dir,
        achievements=tuple(final_items),
        sources=sources,
        cache_sha256=cache_sha,
        complete=complete,
    )


# ---------------------------------------------------------------- Deterministic rarity-based grade fitting


def fit_grades(items: Sequence[tuple[str, float | None]], policy: str = POLICY) -> GradeFit:
    """Assign deterministic PS Vita grades ('G', 'S', 'B') from Steam global unlock percentages."""
    if policy not in POLICY_POINTS:
        raise TrophyError(f"Unknown trophy policy {policy!r}")
    n = len(items)
    if n == 0:
        raise TrophyError("Cannot fit grades for an empty achievement list")

    low, high = POLICY_POINTS[policy]
    min_g = 1 if policy == "large" else 0
    target_pts = (low + high) // 2 if policy != "freemium" else min(300, max(15, 30 * n))
    rg_i, rs_i, rb_i = IDEAL_GRADE_RATIOS

    best_feasible: tuple[tuple[int, int, int, int], int, int, int, int] | None = None
    best_infeasible: tuple[tuple[int, int, int], int, int, int, int] | None = None

    for g in range(min(min_g, n), n + 1):
        for s in range(n - g + 1):
            b = n - g - s
            pts = 90 * g + 30 * s + 15 * b
            if low <= pts <= high and (policy != "large" or g >= 1):
                ratio_err = (100 * g - rg_i * n) ** 2 + (100 * s - rs_i * n) ** 2 + (100 * b - rb_i * n) ** 2
                score = (ratio_err, abs(pts - target_pts), -g, -s)
                if best_feasible is None or score < best_feasible[0]:
                    best_feasible = (score, g, s, b, pts)
            else:
                dist = (low - pts) if pts < low else (pts - high if pts > high else 0)
                no_gold_penalty = 10_000 if (policy == "large" and g < 1) else 0
                infeas_score = (dist + no_gold_penalty, -g, -s)
                if best_infeasible is None or infeas_score < best_infeasible[0]:
                    best_infeasible = (infeas_score, g, s, b, pts)

    if best_feasible is not None:
        _, g_cnt, s_cnt, b_cnt, total_pts = best_feasible
        feasible = True
    else:
        assert best_infeasible is not None
        _, g_cnt, s_cnt, b_cnt, total_pts = best_infeasible
        feasible = False

    ranked = sorted(
        range(n),
        key=lambda idx: (
            items[idx][1] if (items[idx][1] is not None and math.isfinite(items[idx][1])) else 100.0,
            items[idx][0],
            idx,
        ),
    )
    assigned: dict[int, str] = {}
    for rank, idx in enumerate(ranked):
        if rank < g_cnt:
            assigned[idx] = "G"
        elif rank < g_cnt + s_cnt:
            assigned[idx] = "S"
        else:
            assigned[idx] = "B"
    return GradeFit(
        grades=tuple(assigned[i] for i in range(n)),
        points=total_pts,
        feasible=feasible,
        counts=(g_cnt, s_cnt, b_cnt),
    )


# ---------------------------------------------------------------- Icons + placeholders


def _load_font(size: int) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    win_fonts = Path(os.environ.get("WINDIR", r"C:\Windows")) / "Fonts"
    search_dirs = [win_fonts, Path("/usr/share/fonts/truetype/dejavu"), Path("/usr/share/fonts/truetype/liberation")]
    for name in _FONT_CANDIDATES:
        for folder in search_dirs:
            candidate = folder / name
            if candidate.is_file():
                try:
                    return ImageFont.truetype(str(candidate), size=size)
                except OSError:
                    continue
        try:
            return ImageFont.truetype(name, size=size)
        except OSError:
            continue
    try:
        return ImageFont.load_default(size=size)
    except TypeError:
        return ImageFont.load_default()


def _vertical_gradient(size: tuple[int, int], top: tuple[int, int, int], bottom: tuple[int, int, int]) -> Image.Image:
    width, height = size
    img = Image.new("RGBA", size)
    draw = ImageDraw.Draw(img)
    denom = max(height - 1, 1)
    for y in range(height):
        t = y / denom
        rgb = tuple(round(top[i] + (bottom[i] - top[i]) * t) for i in range(3))
        draw.line([(0, y), (width - 1, y)], fill=(*rgb, 255))
    return img


def _fit_text(draw: ImageDraw.ImageDraw, text: str, max_width: int, start_size: int, min_size: int = 12):
    for size in range(start_size, min_size - 1, -2):
        font = _load_font(size)
        bbox = draw.textbbox((0, 0), text, font=font)
        if bbox[2] - bbox[0] <= max_width:
            return font, bbox
    font = _load_font(min_size)
    return font, draw.textbbox((0, 0), text, font=font)


def _draw_centered_text(draw: ImageDraw.ImageDraw, center: tuple[int, int], text: str, fill, font) -> None:
    bbox = draw.textbbox((0, 0), text, font=font)
    w = bbox[2] - bbox[0]
    h = bbox[3] - bbox[1]
    x = center[0] - w // 2 - bbox[0]
    y = center[1] - h // 2 - bbox[1]
    draw.text((x, y), text, fill=fill, font=font)


def _star_points(cx: float, cy: float, outer_r: float, inner_r: float, points: int = 5) -> list[tuple[float, float]]:
    coords: list[tuple[float, float]] = []
    for i in range(points * 2):
        angle = -math.pi / 2 + i * math.pi / points
        r = outer_r if i % 2 == 0 else inner_r
        coords.append((cx + r * math.cos(angle), cy + r * math.sin(angle)))
    return coords


def _short_monogram(label: str, trophy_id: int) -> str:
    tokens = re.findall(r"[A-Za-z0-9]+", label.upper())
    if not tokens:
        return f"#{trophy_id}"
    if len(tokens) == 1:
        return tokens[0][:3]
    return "".join(tok[0] for tok in tokens[:3])


def _short_plate(label: str, grade: str, trophy_id: int) -> str:
    if grade == "P":
        return "PLATINUM"
    clean = " ".join(label.split()).upper()
    if not clean:
        return f"TROPHY {trophy_id:02d}"
    return clean if len(clean) <= 18 else clean[:17].rstrip() + "."


def draw_trophy_placeholder(grade: str, label: str, trophy_id: int) -> Image.Image:
    palette = _GRADE_PALETTES.get(grade, _GRADE_PALETTES["B"])
    bg_top, bg_bot, outer, inner, fill_circle, text_rgb = palette
    w, h = TROPHY_ICON_SIZE
    img = _vertical_gradient(TROPHY_ICON_SIZE, bg_top, bg_bot)
    draw = ImageDraw.Draw(img)
    draw.rectangle([6, 6, w - 7, h - 7], outline=(*outer, 255), width=4)
    draw.rectangle([14, 14, w - 15, h - 15], outline=(*inner, 255), width=2)
    for cx, cy in ((22, 22), (w - 26, 22), (22, h - 26), (w - 26, h - 26)):
        draw.rectangle([cx, cy, cx + 6, cy + 6], fill=(*outer, 255))
    cx, cy, radius = w // 2, 104, 62
    draw.ellipse([cx - radius, cy - radius, cx + radius, cy + radius], fill=(*fill_circle, 255), outline=(*outer, 255), width=5)
    r_in = radius - 9
    draw.ellipse([cx - r_in, cy - r_in, cx + r_in, cy + r_in], outline=(*inner, 255), width=2)
    if grade == "P":
        draw.polygon(_star_points(cx, cy + 2, 36, 15), fill=(*text_rgb, 255))
    else:
        mono = _short_monogram(label, trophy_id)
        font, _ = _fit_text(draw, mono, max_width=76, start_size=40, min_size=18)
        _draw_centered_text(draw, (cx, cy), mono, (*text_rgb, 255), font)
    plate_text = _short_plate(label, grade, trophy_id)
    draw.rectangle([24, 184, w - 25, 214], fill=(*bg_top, 255), outline=(*inner, 255), width=2)
    plate_font, _ = _fit_text(draw, plate_text, max_width=w - 64, start_size=18, min_size=11)
    _draw_centered_text(draw, (cx, 199), plate_text, (*outer, 255), plate_font)
    return img


def draw_icon0_placeholder(title: str = TITLE) -> Image.Image:
    w, h = ICON0_SIZE
    img = _vertical_gradient(ICON0_SIZE, (18, 16, 26), (34, 18, 24))
    draw = ImageDraw.Draw(img)
    outer = (224, 160, 72, 255)
    inner = (186, 74, 78, 255)
    band = (178, 98, 102, 255)
    cream = (242, 236, 218, 255)
    draw.rectangle([0, 108, w - 1, 126], fill=band)
    draw.rectangle([4, 4, w - 5, h - 5], outline=outer, width=3)
    draw.rectangle([10, 10, w - 11, h - 11], outline=inner, width=1)
    display_title = " ".join(title.split()).upper() or "TROPHIES"
    title_font, _ = _fit_text(draw, display_title, max_width=w - 40, start_size=34, min_size=14)
    _draw_centered_text(draw, (w // 2, 54), display_title, cream, title_font)
    sub_font = _load_font(16)
    _draw_centered_text(draw, (w // 2, 92), "TROPHIES", outer, sub_font)
    for dx in (-68, 68):
        cx, cy, r = w // 2 + dx, 92, 6
        draw.polygon([(cx, cy - r), (cx + r, cy), (cx, cy + r), (cx - r, cy)], fill=inner)
    return img


def encode_png(image: Image.Image) -> bytes:
    buf = io.BytesIO()
    image.convert("RGBA").save(buf, format="PNG")
    return buf.getvalue()


def cover_resize(image: Image.Image, target_size: tuple[int, int]) -> Image.Image:
    """Resize and center-crop `image` to fill `target_size` without distortion."""
    tw, th = target_size
    rgba = image.convert("RGBA")
    if rgba.size == target_size:
        return rgba
    scale = max(tw / rgba.width, th / rgba.height)
    nw = max(tw, round(rgba.width * scale))
    nh = max(th, round(rgba.height * scale))
    resized = rgba.resize((nw, nh), Image.Resampling.LANCZOS)
    left = (nw - tw) // 2
    top = (nh - th) // 2
    return resized.crop((left, top, left + tw, top + th))


def convert_icon_bytes(raw_bytes: bytes, size: tuple[int, int] = TROPHY_ICON_SIZE) -> bytes:
    with Image.open(io.BytesIO(raw_bytes)) as img:
        rgba = img.convert("RGBA")
        if rgba.size != size:
            rgba = rgba.resize(size, Image.Resampling.LANCZOS)
        return encode_png(rgba)


def resolve_icon0_bytes(explicit_icon0: Path | None = None, livearea_dir: Path | None = None) -> bytes:
    """Compose ICON0.PNG (320x176 RGBA) from LiveArea art when real art is present, else draw placeholder."""
    candidates: list[Path] = []
    if explicit_icon0 is not None:
        candidates.append(explicit_icon0)
    la = livearea_dir or (ROOT / "livearea")
    for name in ("trophy_icon0.png", "startup.png", "bg0.png"):
        candidates.append(la / name)
    for path in candidates:
        if not path.is_file():
            continue
        try:
            with Image.open(path) as img:
                # Skip 1x1 dummy placeholders used by CI when building eboot.bin without an APK.
                if img.width < 16 or img.height < 16:
                    continue
                return encode_png(cover_resize(img, ICON0_SIZE))
        except OSError:
            continue
    return encode_png(draw_icon0_placeholder(TITLE))


# ---------------------------------------------------------------- Resolution + SFM XML + TRP v2


def resolve_trophy_set(
    lock_entries: Sequence[tuple[int, str]],
    steam_cache: SteamCache | None = None,
) -> TrophySet:
    validate_np_comm_id(NP_COMM_ID)
    by_api: dict[str, SteamAchievement] = {}
    if steam_cache is not None:
        for ach in steam_cache.achievements:
            if ach.api_name:
                by_api[ach.api_name] = ach

    fit_inputs = [(key, by_api[key].percent if key in by_api else None) for _tid, key in lock_entries]
    grade_fit = fit_grades(fit_inputs, POLICY)

    items: list[TrophyItem] = []
    for (tid, key), grade in zip(lock_entries, grade_fit.grades, strict=True):
        ach = by_api.get(key)
        hidden = ach.hidden if ach else False
        if ach is not None:
            name = _sanitize_text(ach.name, max_bytes=MAX_NAME_BYTES, single_line=True, fallback=key)
            fallback_desc = "Hidden achievement." if hidden else f"Unlock {name}."
            detail = _sanitize_text(ach.description, max_bytes=MAX_DETAIL_BYTES, single_line=False, fallback=fallback_desc)
            icon_path = steam_cache.icon_path(ach) if steam_cache else None
            icon_url = ach.icon_url
        else:
            name = _sanitize_text(key, max_bytes=MAX_NAME_BYTES, single_line=True, fallback=f"Trophy {tid}")
            detail = _sanitize_text(f"Unlock {name}.", max_bytes=MAX_DETAIL_BYTES, single_line=False, fallback=name)
            icon_path = None
            icon_url = ""
        items.append(
            TrophyItem(
                id=tid,
                key=key,
                grade=grade,
                hidden=hidden,
                name=name,
                detail=detail,
                icon_path=icon_path,
                icon_url=icon_url,
            )
        )

    platinum = TrophyItem(
        id=0,
        key=None,
        grade="P",
        hidden=False,
        name=PLATINUM_NAME,
        detail=PLATINUM_DETAIL,
        icon_path=None,
        icon_url="",
    )
    return TrophySet(
        np_comm_id=NP_COMM_ID,
        policy=POLICY,
        version=VERSION,
        parental_level=PARENTAL_LEVEL,
        title=TITLE,
        detail=DETAIL,
        platinum=platinum,
        items=tuple(items),
    )


def escape_xml(text: str) -> str:
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    text = text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
    return text.replace("\n", "&#x0a;")


def _pid_of(trophy_set: TrophySet, item: TrophyItem) -> str:
    if trophy_set.platinum is None or item.grade == "P":
        return "-1"
    return "000"


def tropconf_xml(trophy_set: TrophySet) -> str:
    lines = [
        f'<trophyconf version="1.1" platform="psp2" policy="{trophy_set.policy}">',
        f" <npcommid>{trophy_set.np_comm_id}</npcommid>",
        f" <trophyset-version>{trophy_set.version}</trophyset-version>",
        f' <parental-level license-area="default">{trophy_set.parental_level}</parental-level>',
    ]
    for item in trophy_set.all_trophies:
        hidden = "yes" if item.hidden else "no"
        lines.append(f' <trophy id="{item.id:03d}" hidden="{hidden}" ttype="{item.grade}" pid="{_pid_of(trophy_set, item)}"/>')
    lines.append("</trophyconf>\n")
    return UNSIGNED_SIGNATURE + "\n".join(lines)


def trop_xml(trophy_set: TrophySet) -> str:
    lines = [
        f'<trophyconf version="1.1" platform="psp2" policy="{trophy_set.policy}">',
        f" <npcommid>{trophy_set.np_comm_id}</npcommid>",
        f" <trophyset-version>{trophy_set.version}</trophyset-version>",
        f' <parental-level license-area="default">{trophy_set.parental_level}</parental-level>',
        f" <title-name>{escape_xml(trophy_set.title)}</title-name>",
        f" <title-detail>{escape_xml(trophy_set.detail)}</title-detail>",
    ]
    for item in trophy_set.all_trophies:
        hidden = "yes" if item.hidden else "no"
        lines.append(f' <trophy id="{item.id:03d}" hidden="{hidden}" ttype="{item.grade}" pid="{_pid_of(trophy_set, item)}">')
        lines.append(f"  <name>{escape_xml(item.name)}</name>")
        lines.append(f"  <detail>{escape_xml(item.detail)}</detail>")
        lines.append(" </trophy>")
    lines.append("</trophyconf>\n")
    return UNSIGNED_SIGNATURE + "\n".join(lines)


def pack_trp(entries: Sequence[tuple[str, bytes]], *, dev_flag: int = 0) -> bytes:
    """Pack (name, bytes) entries into an unencrypted PS Vita v2 TROPHY.TRP container."""
    count = len(entries)
    offset = TRP_HEADER_SIZE + count * TRP_ENTRY_SIZE
    table = bytearray()
    payload = bytearray()
    for name, data in entries:
        raw_name = name.encode("ascii")
        if len(raw_name) >= 32:
            raise TrophyError(f"TRP entry name {name!r} exceeds 31 ASCII bytes")
        table += struct.pack(TRP_ENTRY_FMT, raw_name.ljust(32, b"\0"), offset, len(data), 0, bytes(12))
        payload += data
        pad = (-len(data)) % TRP_ALIGN
        payload += bytes(pad)
        offset += len(data) + pad
    total = offset
    zero_header = struct.pack(
        TRP_HEADER_FMT, TRP_MAGIC, TRP_VERSION, total, count, TRP_ENTRY_SIZE, dev_flag, bytes(20), bytes(16)
    )
    sha1 = hashlib.sha1(zero_header + table + payload).digest()
    header = struct.pack(
        TRP_HEADER_FMT, TRP_MAGIC, TRP_VERSION, total, count, TRP_ENTRY_SIZE, dev_flag, sha1, bytes(16)
    )
    return bytes(header + table + payload)


def unpack_trp(data: bytes) -> TrpArchive:
    if len(data) < TRP_HEADER_SIZE:
        raise TrophyError(f"TRP file too short ({len(data)} bytes)")
    magic, version, file_size, count, entry_size, dev_flag, sha1, pad = struct.unpack(
        TRP_HEADER_FMT, data[:TRP_HEADER_SIZE]
    )
    if magic != TRP_MAGIC:
        raise TrophyError(f"Bad TRP magic {magic:#010x}")
    if version != TRP_VERSION:
        raise TrophyError(f"Unsupported TRP version {version}")
    if entry_size != TRP_ENTRY_SIZE:
        raise TrophyError(f"Unsupported TRP entry size {entry_size}")
    if file_size != len(data):
        raise TrophyError(f"TRP header size {file_size} != file size {len(data)}")
    if pad != bytes(16):
        raise TrophyError("TRP header padding bytes are non-zero")
    table_end = TRP_HEADER_SIZE + count * entry_size
    if table_end > len(data):
        raise TrophyError("TRP entry table extends past EOF")
    expected_sha1 = hashlib.sha1(data[:28] + bytes(20) + data[48:]).digest()
    entries: list[TrpEntry] = []
    for i in range(count):
        at = TRP_HEADER_SIZE + i * entry_size
        raw_name, offset, size, flag, epad = struct.unpack(TRP_ENTRY_FMT, data[at : at + entry_size])
        if epad != bytes(12):
            raise TrophyError(f"TRP entry {i} padding bytes are non-zero")
        name = raw_name.split(b"\0", 1)[0].decode("ascii")
        if offset < table_end or offset + size > len(data) or offset % TRP_ALIGN != 0:
            raise TrophyError(f"TRP entry {name!r} has invalid offset/size ({offset:#x}, {size})")
        entries.append(TrpEntry(name=name, offset=offset, size=size, flag=flag, data=data[offset : offset + size]))
    return TrpArchive(
        version=version,
        file_size=file_size,
        dev_flag=dev_flag,
        sha1=sha1,
        sha1_ok=(sha1 == expected_sha1),
        entries=tuple(entries),
    )


def safe_trp_extract_path(dest_dir: Path, entry_name: str) -> Path:
    """Validate a TRP entry name and return a safe file path inside dest_dir."""
    if not entry_name or "\x00" in entry_name or "/" in entry_name or "\\" in entry_name or ":" in entry_name:
        raise TrophyError(f"Unsafe TRP entry name: {entry_name!r}")
    if entry_name in (".", ".."):
        raise TrophyError(f"Unsafe TRP entry name: {entry_name!r}")
    posix_p = PurePosixPath(entry_name)
    win_p = PureWindowsPath(entry_name)
    if posix_p.is_absolute() or win_p.is_absolute() or win_p.drive or posix_p.name != entry_name or win_p.name != entry_name:
        raise TrophyError(f"Unsafe TRP entry name: {entry_name!r}")
    root = dest_dir.resolve()
    target = (root / entry_name).resolve()
    if target.parent != root or target == root:
        raise TrophyError(f"TRP entry escapes extraction directory: {entry_name!r}")
    return target


def extract_trp(archive: TrpArchive, dest_dir: Path) -> list[Path]:
    dest_dir.mkdir(parents=True, exist_ok=True)
    written: list[Path] = []
    for entry in archive.entries:
        target = safe_trp_extract_path(dest_dir, entry.name)
        target.write_bytes(entry.data)
        written.append(target)
    return written


def key_map_text(trophy_set: TrophySet) -> str:
    lines = [f"np_comm_id\t{trophy_set.np_comm_id}", *(f"{item.id}\t{item.key}" for item in trophy_set.items)]
    return "\n".join(lines) + "\n"


def build_trp_bytes(
    trophy_set: TrophySet,
    *,
    icon0_bytes: bytes,
    icon_bytes_by_id: dict[int, bytes] | None = None,
) -> bytes:
    entries: list[tuple[str, bytes]] = [
        ("TROPCONF.SFM", tropconf_xml(trophy_set).encode("utf-8")),
        ("TROP.SFM", trop_xml(trophy_set).encode("utf-8")),
        ("ICON0.PNG", icon0_bytes),
    ]
    for item in trophy_set.all_trophies:
        png_bytes: bytes | None = None
        if icon_bytes_by_id and item.id in icon_bytes_by_id:
            try:
                png_bytes = convert_icon_bytes(icon_bytes_by_id[item.id], TROPHY_ICON_SIZE)
            except OSError:
                png_bytes = None
        elif item.icon_path is not None and item.icon_path.is_file():
            try:
                png_bytes = convert_icon_bytes(item.icon_path.read_bytes(), TROPHY_ICON_SIZE)
            except OSError:
                png_bytes = None
        if png_bytes is None:
            png_bytes = encode_png(draw_trophy_placeholder(item.grade, item.name, item.id))
        entries.append((f"TROP{item.id:03d}.PNG", png_bytes))
    return pack_trp(entries)


# ---------------------------------------------------------------- Web builder metadata & icon bundle helpers


def export_web_meta(trophy_set: TrophySet) -> dict:
    """Compact JSON metadata consumed by web/builder.py (paired with same-origin trophy_icons.zip)."""
    items_out = [
        {
            "id": item.id,
            "key": item.key,
            "grade": item.grade,
            "hidden": item.hidden,
            "name": item.name,
            "detail": item.detail,
        }
        for item in trophy_set.items
    ]
    return {
        "np_comm_id": trophy_set.np_comm_id,
        "policy": trophy_set.policy,
        "version": trophy_set.version,
        "parental_level": trophy_set.parental_level,
        "title": trophy_set.title,
        "detail": trophy_set.detail,
        "platinum": {
            "id": trophy_set.platinum.id,
            "name": trophy_set.platinum.name,
            "detail": trophy_set.platinum.detail,
        }
        if trophy_set.platinum is not None
        else None,
        "items": items_out,
    }


def export_web_icons_zip(trophy_set: TrophySet) -> tuple[bytes, int]:
    """Pack locally cached trophy icon bytes into a deterministic same-origin ZIP (<id>.bin entries)."""
    buf = io.BytesIO()
    count = 0
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_STORED) as zf:
        for item in trophy_set.items:
            if item.icon_path is None or not item.icon_path.is_file():
                continue
            info = zipfile.ZipInfo(f"{item.id}.bin", (2020, 1, 1, 0, 0, 0))
            zf.writestr(info, item.icon_path.read_bytes())
            count += 1
    return buf.getvalue(), count


def trophy_set_from_web_meta(meta: dict) -> TrophySet:
    plat = meta.get("platinum")
    platinum = (
        TrophyItem(
            id=int(plat["id"]),
            key=None,
            grade="P",
            hidden=False,
            name=str(plat["name"]),
            detail=str(plat["detail"]),
        )
        if plat is not None
        else None
    )
    items = tuple(
        TrophyItem(
            id=int(it["id"]),
            key=str(it["key"]),
            grade=str(it["grade"]),
            hidden=bool(it.get("hidden", False)),
            name=str(it["name"]),
            detail=str(it["detail"]),
            icon_url=str(it.get("icon_url") or ""),
        )
        for it in meta["items"]
    )
    return TrophySet(
        np_comm_id=validate_np_comm_id(str(meta["np_comm_id"])),
        policy=str(meta.get("policy", POLICY)),
        version=str(meta.get("version", VERSION)),
        parental_level=int(meta.get("parental_level", PARENTAL_LEVEL)),
        title=str(meta.get("title", TITLE)),
        detail=str(meta.get("detail", DETAIL)),
        platinum=platinum,
        items=items,
    )


def build_from_web_meta(
    meta: dict,
    *,
    icon0_image: Image.Image | None = None,
    icon_bytes_by_id: dict[int, bytes] | None = None,
) -> tuple[str, bytes, bytes]:
    """Pack TROPHY.TRP + trophies.tsv bytes in memory for the Pyodide web builder."""
    trophy_set = trophy_set_from_web_meta(meta)
    if icon0_image is not None:
        icon0_bytes = encode_png(cover_resize(icon0_image, ICON0_SIZE))
    else:
        icon0_bytes = encode_png(draw_icon0_placeholder(trophy_set.title))
    trp_bytes = build_trp_bytes(trophy_set, icon0_bytes=icon0_bytes, icon_bytes_by_id=icon_bytes_by_id)
    tsv_bytes = key_map_text(trophy_set).encode("utf-8")
    return trophy_set.np_comm_id, trp_bytes, tsv_bytes


# ---------------------------------------------------------------- Build + Verify + Dump


def build_trophies(
    *,
    out_dir: Path = DEFAULT_WORK_DIR,
    lock_file: Path = DEFAULT_LOCK_FILE,
    offline: bool = False,
    force: bool = False,
    icon0_path: Path | None = None,
    livearea_dir: Path | None = None,
    http_get: HttpFetcher | None = None,
    log: Callable[[str], None] = print,
) -> tuple[Path, Path, TrophySet]:
    lock_entries = read_lock(lock_file)
    cache_dir = out_dir / "cache"
    steam_cache: SteamCache | None = None
    if offline:
        steam_cache = load_cache(cache_dir, allow_partial=True)
        if steam_cache is None:
            log(f"Trophies: offline with no cache in {cache_dir}; falling back to placeholders and {lock_file.name}")
    else:
        try:
            steam_cache = fetch_steam(cache_dir, force=force, download_icons=True, http_get=http_get, log=log)
        except SteamFetchError as error:
            steam_cache = load_cache(cache_dir, allow_partial=True)
            if steam_cache is not None:
                log(f"Trophies: Steam unreachable ({error}); reusing partial cache in {cache_dir}")
            else:
                log(f"Trophies: Steam unreachable ({error}) and no cache; falling back to placeholders and {lock_file.name}")

    trophy_set = resolve_trophy_set(lock_entries, steam_cache)
    icon0_bytes = resolve_icon0_bytes(explicit_icon0=icon0_path, livearea_dir=livearea_dir)
    trp_bytes = build_trp_bytes(trophy_set, icon0_bytes=icon0_bytes)
    tsv_bytes = key_map_text(trophy_set).encode("utf-8")

    trp_path = out_dir / "TROPHY.TRP"
    tsv_path = out_dir / "trophies.tsv"
    _write_if_changed(trp_path, trp_bytes)
    _write_if_changed(tsv_path, tsv_bytes)
    log(
        f"Trophies: {trp_path} ({len(trp_bytes):,} bytes, {trophy_set.np_comm_id}, "
        f"{len(trophy_set.all_trophies)} trophies, {trophy_set.points} pts)"
    )
    return trp_path, tsv_path, trophy_set


def find_pubcmd() -> Path | None:
    if env_path := os.environ.get("PSP2PUBCMD"):
        p = Path(env_path)
        if p.is_file():
            return p
    if found := shutil.which("psp2pubcmd"):
        return Path(found)
    return next((c for c in _PUBCMD_CANDIDATES if c.is_file()), None)


def verify_trp(trp_path: Path, *, use_pubcmd: bool = True) -> list[str]:
    """Validate TROPHY.TRP structure, SHA-1, SFM XML, PNG dimensions, and optional psp2pubcmd."""
    errors: list[str] = []
    archive = unpack_trp(trp_path.read_bytes())
    if not archive.sha1_ok:
        errors.append("TRP header SHA-1 mismatch")
    conf_entry = archive.get("TROPCONF.SFM")
    trop_entry = archive.get("TROP.SFM")
    icon0_entry = archive.get("ICON0.PNG")
    if conf_entry is None:
        errors.append("missing TROPCONF.SFM")
    if trop_entry is None:
        errors.append("missing TROP.SFM")
    if icon0_entry is None:
        errors.append("missing ICON0.PNG")
    if errors:
        return errors

    assert conf_entry and trop_entry and icon0_entry
    with Image.open(io.BytesIO(icon0_entry.data)) as img:
        if img.size != ICON0_SIZE:
            errors.append(f"ICON0.PNG has size {img.size}, expected {ICON0_SIZE}")

    conf_root = ET.fromstring(conf_entry.data.decode("utf-8"))
    trop_root = ET.fromstring(trop_entry.data.decode("utf-8"))
    comm_id = (conf_root.findtext("npcommid") or "").strip()
    try:
        validate_np_comm_id(comm_id)
    except TrophyError as exc:
        errors.append(str(exc))

    conf_trophies = conf_root.findall("trophy")
    trop_trophies = trop_root.findall("trophy")
    if len(conf_trophies) != len(trop_trophies):
        errors.append(f"TROPCONF trophy count ({len(conf_trophies)}) != TROP count ({len(trop_trophies)})")

    pts = 0
    for idx, node in enumerate(conf_trophies):
        tid = int(node.attrib["id"])
        if tid != idx:
            errors.append(f"non-contiguous trophy id {tid} at index {idx}")
        grade = node.attrib["ttype"]
        pts += GRADE_POINTS.get(grade, 0)
        png = archive.get(f"TROP{tid:03d}.PNG")
        if png is None:
            errors.append(f"missing TROP{tid:03d}.PNG")
        else:
            with Image.open(io.BytesIO(png.data)) as img:
                if img.size != TROPHY_ICON_SIZE:
                    errors.append(f"TROP{tid:03d}.PNG has size {img.size}, expected {TROPHY_ICON_SIZE}")

    for node in trop_trophies:
        name_bytes = len((node.findtext("name") or "").encode("utf-8"))
        detail_bytes = len((node.findtext("detail") or "").encode("utf-8"))
        if name_bytes > MAX_NAME_BYTES:
            errors.append(f"trophy {node.attrib['id']} name exceeds {MAX_NAME_BYTES} UTF-8 bytes ({name_bytes})")
        if detail_bytes > MAX_DETAIL_BYTES:
            errors.append(f"trophy {node.attrib['id']} detail exceeds {MAX_DETAIL_BYTES} UTF-8 bytes ({detail_bytes})")

    policy = conf_root.attrib.get("policy", POLICY)
    low, high = POLICY_POINTS.get(policy, (0, 9999))
    if not (low <= pts <= high):
        errors.append(f"total points {pts} outside Sony {policy!r} budget ({low}-{high})")

    if use_pubcmd:
        pubcmd = find_pubcmd()
        if pubcmd is not None:
            proc = subprocess.run(
                [str(pubcmd), "file_verify", "--iformat", "psp2_trp", str(trp_path)],
                capture_output=True,
                text=True,
                check=False,
            )
            combined = (proc.stdout or "") + "\n" + (proc.stderr or "")
            pub_errors = [line.strip() for line in combined.splitlines() if line.lstrip().startswith("[Error]")]
            unexpected = [line for line in pub_errors if "Not signed." not in line]
            if unexpected:
                errors.extend(f"psp2pubcmd: {line}" for line in unexpected)
            elif proc.returncode != 0 and not pub_errors:
                errors.append(f"psp2pubcmd failed ({proc.returncode}): {combined.strip()}")

    return errors


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Build and verify the Katana ZERO PS Vita trophy pack (TROPHY.TRP).")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_fetch = sub.add_parser("fetch", help="Download Steam achievement metadata and icons into work/trophies/cache/")
    p_fetch.add_argument("--out", type=Path, default=DEFAULT_WORK_DIR)
    p_fetch.add_argument("--force", action="store_true")

    p_build = sub.add_parser("build", help="Build TROPHY.TRP and trophies.tsv")
    p_build.add_argument("--out", type=Path, default=DEFAULT_WORK_DIR)
    p_build.add_argument("--lock", type=Path, default=DEFAULT_LOCK_FILE)
    p_build.add_argument("--icon0", type=Path, default=None)
    p_build.add_argument("--offline", action="store_true")
    p_build.add_argument("--force", action="store_true")

    p_meta = sub.add_parser("meta", help="Export trophies.json (and optional same-origin trophy_icons.zip) for the web builder")
    p_meta.add_argument("--out", type=Path, required=True)
    p_meta.add_argument("--icons-zip", type=Path, default=None)
    p_meta.add_argument("--lock", type=Path, default=DEFAULT_LOCK_FILE)
    p_meta.add_argument("--cache-dir", type=Path, default=DEFAULT_WORK_DIR / "cache")
    p_meta.add_argument("--offline", action="store_true")

    p_verify = sub.add_parser("verify", help="Verify TROPHY.TRP (and run psp2pubcmd when installed)")
    p_verify.add_argument("trp", nargs="?", type=Path, default=DEFAULT_WORK_DIR / "TROPHY.TRP")
    p_verify.add_argument("--no-pubcmd", action="store_true")

    p_dump = sub.add_parser("dump", help="Inspect a TROPHY.TRP archive")
    p_dump.add_argument("trp", type=Path)
    p_dump.add_argument("--extract", type=Path, default=None)

    args = parser.parse_args(argv)
    try:
        if args.cmd == "fetch":
            cache = fetch_steam(args.out / "cache", force=args.force, download_icons=True)
            print(f"Fetched {len(cache.achievements)} Steam achievements into {cache.cache_dir}")
            return 0
        if args.cmd == "build":
            build_trophies(
                out_dir=args.out,
                lock_file=args.lock,
                offline=args.offline,
                force=args.force,
                icon0_path=args.icon0,
            )
            return 0
        if args.cmd == "meta":
            lock_entries = read_lock(args.lock)
            steam_cache: SteamCache | None = None
            want_icons = args.icons_zip is not None
            if args.offline:
                steam_cache = load_cache(args.cache_dir, allow_partial=True)
            else:
                try:
                    steam_cache = fetch_steam(args.cache_dir, force=False, download_icons=want_icons)
                except SteamFetchError as error:
                    steam_cache = load_cache(args.cache_dir, allow_partial=True)
                    if steam_cache is not None:
                        print(f"Trophies: Steam unreachable ({error}); reusing cache in {args.cache_dir}")
                    else:
                        print(f"Trophies: Steam unreachable ({error}); exporting fallback metadata from {args.lock.name}")
            trophy_set = resolve_trophy_set(lock_entries, steam_cache)
            payload = (json.dumps(export_web_meta(trophy_set), indent=2, ensure_ascii=False) + "\n").encode("utf-8")
            _write_if_changed(args.out, payload)
            print(f"Wrote {args.out} ({len(payload):,} bytes, {len(trophy_set.items)} trophies)")
            if args.icons_zip is not None:
                icons_zip_bytes, icon_count = export_web_icons_zip(trophy_set)
                _write_if_changed(args.icons_zip, icons_zip_bytes)
                print(
                    f"Wrote {args.icons_zip} ({len(icons_zip_bytes):,} bytes, "
                    f"{icon_count}/{len(trophy_set.items)} icons)"
                )
            return 0
        if args.cmd == "verify":
            errs = verify_trp(args.trp, use_pubcmd=not args.no_pubcmd)
            if errs:
                for err in errs:
                    print(f"ERROR: {err}", file=sys.stderr)
                return 1
            pub = find_pubcmd()
            note = f" (including {pub.name})" if (not args.no_pubcmd and pub) else ""
            print(f"OK: {args.trp}{note}")
            return 0
        if args.cmd == "dump":
            archive = unpack_trp(args.trp.read_bytes())
            print(f"TRP v{archive.version}: {archive.file_size:,} bytes, {len(archive.entries)} entries, sha1_ok={archive.sha1_ok}")
            for entry in archive.entries:
                print(f"  {entry.name:20s} offset=0x{entry.offset:06x} size={entry.size:7d}")
            if args.extract:
                extract_trp(archive, args.extract)
            return 0
    except (TrophyError, SteamFetchError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
