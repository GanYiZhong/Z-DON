"""The site's languages (zdon.taiko.ac): the pages are written in Traditional Chinese, and each other language is a
catalog site_data/i18n/<lang>.json mapping that source text to its translation (a missing entry shows the source).

The language of the request being served is kept per thread (the server answers each request on its own thread):
zdon_site.Site.handle sets it from the zdon_lang cookie (GET /lang/<code>?next=... sets it), else from the browser's
Accept-Language. T(text, **values) translates; with values, {name} fields in the text are filled after translating,
so a translation may move them. N_(text) only marks a text for the catalogs (translated later, where it is shown).

    python zdon_i18n.py           lists the texts a catalog lacks (and the ones nothing uses any more)
"""
from __future__ import annotations

import json
import re
import threading
from pathlib import Path

LANGS = {"zh-Hant": "繁體中文", "zh-Hans": "简体中文", "en": "English", "ja": "日本語", "ko": "한국어"}
DEFAULT = "zh-Hant"
FALLBACK = "en"  # a browser asking for none of these
CATALOG_DIR = Path(__file__).resolve().parent / "site_data" / "i18n"
SOURCES = ("zdon_site.py", "zdon_site_me.py", "zdon_site_stats.py", "zdon_site_import.py", "zdon_hiroba.py",
           "zdon_site_plate.py")

_here = threading.local()
_catalogs: dict[str, tuple[float, dict[str, str]]] = {}
_lock = threading.Lock()


def set_lang(lang: str) -> None:
    _here.lang = lang if lang in LANGS else DEFAULT


def lang() -> str:
    return getattr(_here, "lang", DEFAULT)


def catalog(code: str) -> dict[str, str]:
    """The catalog of a language, read again when its file changes."""
    path = CATALOG_DIR / f"{code}.json"
    try:
        mtime = path.stat().st_mtime
    except OSError:
        return {}
    with _lock:
        hit = _catalogs.get(code)
        if hit is None or hit[0] != mtime:
            try:
                data = json.loads(path.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                data = {}
            hit = (mtime, {k: v for k, v in data.items() if isinstance(v, str) and v})
            _catalogs[code] = hit
        return hit[1]


def T(text: str, **values) -> str:
    code = lang()
    out = text if code == DEFAULT else catalog(code).get(text, text)
    return out.format(**values) if values else out


def N_(text: str) -> str:
    return text


def pick(accept_language: str) -> str:
    """The language for an Accept-Language header (zh-TW / zh-HK / zh-Hant / zh: Traditional; zh-CN / zh-SG / zh-Hans:
    Simplified); none of ours: English."""
    tags = []
    for i, part in enumerate((accept_language or "").split(",")[:20]):
        tag, _, params = part.strip().partition(";")
        m = re.search(r"q=([0-9.]+)", params)
        try:
            q = float(m.group(1)) if m else 1.0
        except ValueError:
            q = 0.0
        if tag and q > 0:
            tags.append((-q, i, tag.strip().lower()))
    for _q, _i, tag in sorted(tags):
        if tag.startswith("zh"):
            return "zh-Hans" if re.search(r"-(cn|sg|hans)\b", tag) else "zh-Hant"
        for code in ("en", "ja", "ko"):
            if tag == code or tag.startswith(code + "-"):
                return code
    return FALLBACK if tags else DEFAULT


TEXT = re.compile(r"""\b(?:T|N_)\(\s*((?:[rRuU]?(?:"(?:[^"\\\n]|\\.)*"|'(?:[^'\\\n]|\\.)*')\s*)+)""")


def used_texts() -> set[str]:
    """Every literal given to T() or N_() in the site's code (adjacent literals joined)."""
    import ast
    out = set()
    root = Path(__file__).resolve().parent
    for name in SOURCES:
        src = (root / name).read_text(encoding="utf-8")
        for m in TEXT.finditer(src):
            try:
                out.add(ast.literal_eval("(" + m.group(1) + ")"))
            except (SyntaxError, ValueError):
                pass
    return out


def fields(text: str) -> set[str]:
    return set(re.findall(r"(?<!\{)\{(\w*)\}(?!\})", text))


if __name__ == "__main__":
    texts = used_texts()
    for code in LANGS:
        if code == DEFAULT:
            continue
        cat = catalog(code)
        missing = sorted(texts - set(cat))
        unused = sorted(set(cat) - texts)
        print(f"{code}: {len(cat)} texts, {len(missing)} missing, {len(unused)} unused")
        for t in missing:
            print("  missing:", t[:100])
