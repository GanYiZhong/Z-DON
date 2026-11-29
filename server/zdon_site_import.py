"""Import scores from a game's scores.db on my page (/me/import). A mixin of zdon_site.Site.

1. GET  /me/import?code=<access code>   the upload form for one of the member's linked game accounts
2. POST /me/import/upload (multipart)   the file is kept (a random name signed with the member's id, at most an hour)
                                        and the players in it are listed; the one whose player_id is the account's
                                        access code (the game's online player) is picked already
3. POST /me/import/run                  imports that player's scores into the account and deletes the file

The file is opened read-only (immutable, query_only, trusted_schema off) and only plain SELECTs run on its players,
scores and songs tables; nothing in it is executed. A chart's best play in the file (crown first, then score: the
game's own "keep the best" rule, scores.cpp import_from_pytaiko) is added as one play when it beats the account's best
on this server for that chart; a play that isn't better is skipped, so nothing better is ever covered. Plays already
here stay as they are (the server keeps every play; pages show the best). There is no input log, so no replay.

The same form takes a Donder Hiroba file (the donder-hiroba-plus upload payload or hiroba_scrape.js JSON,
zdon_hiroba.py): step 2 then shows which songs match an ESE chart of the published song manifest, and step 3
merges those the same way (played_at empty: Hiroba has no dates).
"""
from __future__ import annotations

import base64
import hmac
import json
import re
import secrets
import sqlite3
import time
import urllib.parse
from pathlib import Path

import zdon_hiroba as hiroba
import zdon_i18n as I18N
import zdon_site as S
from zdon_i18n import N_, T

UPLOAD_MAX = 64 * 1024 * 1024
HIROBA_MAX = 16 * 1024 * 1024  # a Hiroba file (JSON or payload)
UPLOAD_KEEP = 3600            # seconds an uploaded file waits for step 3
UPLOADS_PER_HOUR = 10
MAX_ROWS = 300_000            # plays read from one file
QUERY_SECONDS = 20
SQLITE_MAGIC = b"SQLite format 3\x00"
HASH = re.compile(r"^[0-9A-Za-z]{1,128}$")
TOKEN = re.compile(r"^[0-9A-Za-z_-]{16,64}$")
HIROBA_JS = Path(__file__).resolve().parent / "site_data" / "hiroba_sync.js"

IMPORT_SCHEMA = """
CREATE TABLE IF NOT EXISTS score_uploads (forge_uid TEXT NOT NULL, at INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS hiroba_keys (
    forge_uid TEXT NOT NULL, access_code TEXT NOT NULL, gen INTEGER NOT NULL, PRIMARY KEY (forge_uid, access_code)
);
CREATE TABLE IF NOT EXISTS score_imports (
    id INTEGER PRIMARY KEY AUTOINCREMENT, forge_uid TEXT NOT NULL, access_code TEXT NOT NULL, player_id TEXT,
    added INTEGER NOT NULL, not_better INTEGER NOT NULL, invalid INTEGER NOT NULL, at INTEGER NOT NULL
);
"""


class BadFile(Exception):
    pass


def parse_multipart(ctype: str, body: bytes) -> dict[str, tuple[str | None, bytes]] | None:
    """multipart/form-data -> {name: (filename or None, data)}; None when it isn't well formed."""
    m = re.search(r'boundary="?([^";]+)"?', ctype)
    if "multipart/form-data" not in ctype or not m:
        return None
    delim = b"--" + m.group(1).encode("latin-1")
    if not body.startswith(delim):
        return None
    out: dict[str, tuple[str | None, bytes]] = {}
    for chunk in body[len(delim):].split(b"\r\n" + delim):
        if chunk.startswith(b"--"):
            return out
        if not chunk.startswith(b"\r\n"):
            return None
        head, sep, data = chunk[2:].partition(b"\r\n\r\n")
        if not sep:
            return None
        disp = ""
        for line in head.decode("utf-8", "replace").split("\r\n"):
            k, _, v = line.partition(":")
            if k.strip().lower() == "content-disposition":
                disp = v
        name = re.search(r'(?:^|;)\s*name="([^"]*)"', disp)
        if name:
            fn = re.search(r'(?:^|;)\s*filename="([^"]*)"', disp)
            out[name.group(1)] = (fn.group(1) if fn else None, data)
    return None  # no closing delimiter: cut off


class GameDb(sqlite3.Connection):
    """An uploaded scores.db, with what open_scores_db found in it."""
    cols: set[str] = set()
    kinds: dict[str, str] = {}


def open_scores_db(path: Path) -> GameDb:
    """The uploaded file, read-only; BadFile when it isn't a game's scores.db."""
    with path.open("rb") as f:
        if f.read(16) != SQLITE_MAGIC:
            raise BadFile(N_("這不是 SQLite 資料庫檔。"))
    uri = "file:" + urllib.parse.quote(path.resolve().as_posix(), safe="/:") + "?mode=ro&immutable=1"
    con = sqlite3.connect(uri, uri=True, check_same_thread=False, factory=GameDb)
    try:
        con.row_factory = sqlite3.Row
        for pragma in ("PRAGMA query_only=ON", "PRAGMA trusted_schema=OFF"):
            try:
                con.execute(pragma)
            except sqlite3.DatabaseError:
                pass
        deadline = time.monotonic() + QUERY_SECONDS
        con.set_progress_handler(lambda: int(time.monotonic() > deadline), 10_000)
        try:
            con.kinds = {r["name"]: r["type"] for r in con.execute("SELECT name, type FROM sqlite_master")}
        except sqlite3.DatabaseError as e:
            raise BadFile(N_("無法讀取這個資料庫（檔案可能損壞）。")) from e
        if con.kinds.get("scores") != "table" or con.kinds.get("players") != "table":
            raise BadFile(N_("檔案裡沒有遊戲的成績表（scores、players）；請選遊戲資料夾裡的 scores.db。"))
        con.cols = {r["name"] for r in con.execute("PRAGMA table_info(scores)")}
        if not {"player_id", "hash", "difficulty", "crown", "score"} <= con.cols:
            raise BadFile(N_("成績表少了必要的欄位，不是遊戲的 scores.db。"))
    except BaseException:
        con.close()
        raise
    return con


def file_players(con: GameDb) -> list[dict]:
    """The players in the file that have scores: id, name, plays, charts, last played."""
    names = {}
    try:
        names = {str(r[0]): r[1] for r in con.execute("SELECT player_id, username FROM players LIMIT 1000")}
    except sqlite3.DatabaseError:
        pass
    played = "MAX(played_at)" if "played_at" in con.cols else "0"
    rows = con.execute(f"""SELECT CAST(player_id AS TEXT) AS pid, COUNT(*) AS plays,
                                  COUNT(DISTINCT hash || '/' || difficulty) AS charts, {played} AS last
                           FROM scores WHERE hash IS NOT NULL AND hash != '' GROUP BY pid
                           ORDER BY plays DESC LIMIT 50""").fetchall()
    return [{"id": r["pid"], "name": str(names.get(r["pid"]) or ""), "plays": r["plays"], "charts": r["charts"],
             "last": r["last"] or 0} for r in rows]


def _int(v, lo: int, hi: int) -> int | None:
    if isinstance(v, bool) or not isinstance(v, (int, float, str)):
        return None
    try:
        n = int(v)
    except (TypeError, ValueError):
        return None
    return n if lo <= n <= hi else None


def clean_play(r: sqlite3.Row, cols: set[str], now: int) -> dict | None:
    """One row of the file's scores table as a play for this server, or None when a value is out of range."""
    h = r["hash"]
    if not isinstance(h, str) or not HASH.match(h):
        return None
    p = {"hash": h, "difficulty": _int(r["difficulty"], 0, 4), "crown": _int(r["crown"], 0, 3),
         "score": _int(r["score"], 0, 9_999_999)}
    for c, hi in (("rank", 100), ("good", 100_000), ("ok", 100_000), ("bad", 100_000), ("drumroll", 100_000),
                  ("max_combo", 100_000)):
        p[c] = _int(r[c], 0, hi) if c in cols else 0
    if any(v is None for v in p.values()):
        return None
    played = _int(r["played_at"], 1, now + 86400) if "played_at" in cols else None
    p["played_at"] = played or 0
    mods = r["modifiers"] if "modifiers" in cols else ""
    p["modifiers"] = mods[:500] if isinstance(mods, str) else ""
    return p


def file_titles(con: GameDb, hashes: set[str]) -> dict[str, tuple[str, str]]:
    if not hashes or con.kinds.get("songs") != "table":
        return {}
    cols = {r["name"] for r in con.execute("PRAGMA table_info(songs)")}
    hcols = [c for c in ("hash_0", "hash_1", "hash_2", "hash_3", "hash_4") if c in cols]
    if not hcols or "title" not in cols:
        return {}
    sub = "subtitle" if "subtitle" in cols else "''"
    out: dict[str, tuple[str, str]] = {}
    for r in con.execute(f"SELECT {', '.join(hcols)}, title, {sub} AS subtitle FROM songs LIMIT 200000"):
        for c in hcols:
            h = r[c]
            if h in hashes and h not in out and isinstance(r["title"], str) and r["title"]:
                out[h] = (r["title"][:200], (r["subtitle"] if isinstance(r["subtitle"], str) else "")[:200])
    return out


def import_player(store, con: GameDb, player_id: str, access_code: str) -> dict:
    """Adds the file's best play per chart for player_id where it beats the account's best here."""
    cols = con.cols
    now = int(time.time())
    sel = ", ".join(c if c in cols else f"0 AS {c}" for c in
                    ("hash", "difficulty", "crown", "rank", "score", "good", "ok", "bad", "drumroll", "max_combo",
                     "played_at"))
    sel += ", modifiers" if "modifiers" in cols else ", '' AS modifiers"
    best: dict[tuple[str, int], dict] = {}
    invalid = plays = 0
    for r in con.execute(f"SELECT {sel} FROM scores WHERE CAST(player_id AS TEXT) = ? LIMIT ?",
                         (player_id, MAX_ROWS)):
        plays += 1
        p = clean_play(r, cols | {"modifiers"}, now)
        if p is None:
            invalid += 1
            continue
        key = (p["hash"], p["difficulty"])
        cur = best.get(key)
        if cur is None or (p["crown"], p["score"]) > (cur["crown"], cur["score"]):
            best[key] = p
    new_titles = file_titles(con, {p["hash"] for p in best.values()})
    added, not_better = merge_best(store, access_code, best, new_titles)
    # the player's nameplate dan (players.dan / gold / rainbow, set by the game's dan results)
    pcols = {r["name"] for r in con.execute("PRAGMA table_info(players)")}
    if {"dan", "gold", "rainbow"} <= pcols:
        r = con.execute("SELECT dan, gold, rainbow FROM players WHERE CAST(player_id AS TEXT) = ? LIMIT 1",
                        (player_id,)).fetchone()
        dan = _int(r["dan"], -1, 30) if r else None
        if dan is not None and dan >= 0:
            raise_plate_dan(store, access_code, dan, bool(r["gold"]), bool(r["rainbow"]))
    return {"plays": plays, "charts": len(best), "added": added, "not_better": not_better, "invalid": invalid}


def raise_plate_dan(store, access_code: str, dan: int, gold: bool, rainbow: bool) -> None:
    """The nameplate's dan as the game keeps it (dan_result.cpp, entry.cpp): a higher dan replaces it with its gold and
    rainbow; the same dan only adds gold / rainbow; a lower one changes nothing."""
    with store.lock:
        u = store.one("SELECT plate_dan, plate_gold, plate_rainbow FROM users WHERE access_code=?", (access_code,))
        if u is None:
            return
        if dan > u["plate_dan"]:
            store.run("UPDATE users SET plate_dan=?, plate_gold=?, plate_rainbow=? WHERE access_code=?",
                      (dan, int(gold), int(rainbow), access_code))
        elif dan == u["plate_dan"] and ((gold and not u["plate_gold"]) or (rainbow and not u["plate_rainbow"])):
            store.run("UPDATE users SET plate_gold=?, plate_rainbow=? WHERE access_code=?",
                      (int(gold or u["plate_gold"]), int(rainbow or u["plate_rainbow"]), access_code))


def merge_best(store, access_code: str, best: dict[tuple[str, int], dict],
               titles: dict[str, tuple[str, str]]) -> tuple[list[dict], int]:
    """Adds each play of best ({(hash, difficulty): play}) that beats the account's best here (crown, then score)
    as one play; song titles for the added charts' hashes go in where none is known. ([added, with "before"], skipped)"""
    now = int(time.time())
    have: dict[tuple[str, int], tuple[int, int]] = {}
    for r in store.q("SELECT hash, difficulty, crown, score FROM scores WHERE access_code=?", (access_code,)):
        k = (r["hash"], r["difficulty"])
        v = (r["crown"] or 0, r["score"] or 0)
        if k not in have or v > have[k]:
            have[k] = v
    new = [p for k, p in best.items() if k not in have or (p["crown"], p["score"]) > have[k]]
    new.sort(key=lambda p: (p["played_at"], p["hash"], p["difficulty"]))
    titles = {h: t for h, t in titles.items() if t[0] and h in {p["hash"] for p in new}}
    with store.lock:
        store.db.execute("BEGIN")
        try:
            for p in new:
                store.db.execute(
                    """INSERT INTO scores(access_code, hash, difficulty, score, good, ok, bad, drumroll, max_combo, crown,
                                          rank, input_log, played_at, modifiers, received_at)
                       VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)""",
                    (access_code, p["hash"], p["difficulty"], p["score"], p["good"], p["ok"], p["bad"], p["drumroll"],
                     p["max_combo"], p["crown"], p["rank"], "[]", p["played_at"] or None, p["modifiers"],
                     p["played_at"] or now))
            for h, (title, sub) in titles.items():
                store.db.execute("""INSERT INTO songs(hash, title, subtitle, updated_at) VALUES (?,?,?,?)
                                    ON CONFLICT(hash) DO NOTHING""", (h, title, sub, now))
            store.db.execute("COMMIT")
        except Exception:
            store.db.execute("ROLLBACK")
            raise
    return [dict(p, before=have.get((p["hash"], p["difficulty"]))) for p in new], len(best) - len(new)


class ImportPages:
    """Mixed into zdon_site.Site."""

    def init_import(self):
        with self.s.lock:
            self.s.db.executescript(IMPORT_SCHEMA)
        self.upload_dir = Path(self.cfg["data_dir"]) / "score_uploads"
        self.upload_max = int(float(self.cfg.get("site", {}).get("score_upload_mb", 0) or 0) * 1024 * 1024) or UPLOAD_MAX
        self.hiroba_catalog = hiroba.Catalog(Path(self.cfg["data_dir"]) / "songs" / "song_manifest.json")

    def _upload_path(self, uid: str, token: str, kind: str = "db") -> Path:
        return self.upload_dir / (self._sign(f"score-upload:{kind}:{uid}:{token}")[:40] + "." + kind)

    def _sweep_uploads(self) -> None:
        if not self.upload_dir.is_dir():
            return
        for f in [*self.upload_dir.glob("*.db"), *self.upload_dir.glob("*.hiroba")]:
            try:
                if time.time() - f.stat().st_mtime > UPLOAD_KEEP:
                    f.unlink()
            except OSError:
                pass

    def _import_account(self, req, code: str):
        linked = self._linked(req.sess["uid"])
        return next((r for r in linked if r["access_code"] == code), linked[0] if linked and not code else None)

    def import_page(self, req, query, flash: str = "", err: bool = False, status: int = 200):
        if not req.sess:
            req.redirect("/auth/login?next=" + urllib.parse.quote("/me/import"))
            return
        acct = self._import_account(req, query.get("code", ""))
        if acct is None:
            self.page(req, T("匯入成績"), f"<h1>{T('匯入成績')}</h1><p>"
                      f"{T('請先在{link}我的頁面{end}綁定遊戲帳號。', link='<a href=/me>', end='</a>')}</p>",
                      flash=flash, err=err)
            return
        code = acct["access_code"]
        linked = self._linked(req.sess["uid"])
        pick = ""
        if len(linked) > 1:
            pick = '<div class="acct-tabs">' + "".join(
                f'<span>{S.esc(r["username"])}</span>' if r["access_code"] == code else
                f'<a href="/me/import?code={urllib.parse.quote(r["access_code"])}">{S.esc(r["username"])}</a>'
                for r in linked) + "</div>"
        mb = self.upload_max // (1024 * 1024)
        hb = T("{title}也可以：選 donder-hiroba-plus「taiko.wiki Rating Upload」存下的資料（例如 {payload}），"
               "或 {scraper} 爬下的 {full}／{scores}。曲目用日文曲名對到 ESE 的譜面，上傳後會先列出對得上和對不上的歌再匯入。"
               "Hiroba 沒有遊玩日期，匯入的成績以匯入時間記錄。", title=f'<b>{T("Donder Hiroba（街機）的成績")}</b>',
               payload="<code>Hiroba.txt</code>", scraper="<code>hiroba_scrape.js</code>",
               full="<code>hiroba_full.json</code>", scores="<code>scores.json</code>")
        body = f"""<h1>{T("匯入成績")}</h1>
<p class="small"><a href="/me?a={urllib.parse.quote(code)}">{T("← 我的頁面")}</a></p>{pick}
<div class="card"><h2 style="margin-top:0">{T("匯入到「{name}」", name=S.esc(acct["username"]))}</h2>
<p class="small">{T("選遊戲資料夾裡的 {file}（Z-DON 或 YataiDON 都可以，最大 {mb} MB）。上傳後會列出檔案裡的玩家讓你選，"
"再把那位玩家每個譜面最好的成績（先比王冠、再比分數）加進這個帳號；這裡已經有更好的成績就略過，不會蓋掉。"
"匯入的成績沒有重播。檔案只會被讀取，匯入完或一小時後刪除。", file="<code>scores.db</code>", mb=mb)}</p>
<p class="small muted">{T("遊戲要先關掉再上傳，檔案才是最新的。")}</p>
<p class="small">{hb}</p>
<form method="post" action="/me/import/upload" enctype="multipart/form-data">
<input type="hidden" name="csrf" value="{self._csrf(req.sess)}"><input type="hidden" name="code" value="{S.esc(code)}">
<input type="file" name="db" accept=".db,.txt,.json,application/vnd.sqlite3,application/x-sqlite3,application/json,text/plain" required>
<button class="btn small">{T("上傳")}</button></form></div>
{self._hiroba_card(req, code)}"""
        self.page(req, T("匯入成績"), body, status=status, flash=flash, err=err)

    def import_upload(self, req) -> None:
        """POST /me/import/upload: reads the multipart body itself (the site's form() takes small forms only)."""
        try:
            length = int(req.headers.get("Content-Length", "-1"))
        except ValueError:
            length = -1
        too_big = length > self.upload_max + 64 * 1024
        if length < 0 or too_big:
            req.close_connection = True  # the body stays unread
        body = req.rfile.read(length) if length > 0 and not too_big else b""
        parts = parse_multipart(req.headers.get("Content-Type", ""), body) or {}
        if too_big or len(parts.get("db", (None, b""))[1]) > self.upload_max:
            self.page(req, T("檔案太大"), f"<h1>{T('檔案太大')}</h1><p>{T('最大 {mb} MB。', mb=self.upload_max // (1024 * 1024))}"
                      f"<a href='/me/import'>{T('回上一頁')}</a></p>", 413)
            return
        form = {k: v[1].decode("utf-8", "replace") for k, v in parts.items() if v[0] is None}
        if not self._post_ok(req, form):
            self.page(req, T("無效的請求"), f"<h1>{T('無效的請求')}</h1><p>{T('請重新整理頁面再試一次。')}</p>", 403)
            return
        uid = req.sess["uid"]
        code = form.get("code", "")
        q = {"code": code}
        if not self._owns(uid, code):
            self.import_page(req, q, T("找不到這個遊戲帳號。"), True)
            return
        fn, data = parts.get("db", (None, b""))
        if fn is None or not data:
            self.import_page(req, q, T("請選一個檔案。"), True)
            return
        kind = "db" if data.startswith(SQLITE_MAGIC) else "hiroba"
        if kind == "hiroba":
            if len(data) > HIROBA_MAX:
                self.import_page(req, q, T("Hiroba 的檔案最大 {mb} MB。", mb=HIROBA_MAX // (1024 * 1024)), True)
                return
            try:
                who, plays = hiroba.charts(hiroba.load(data))
            except hiroba.BadHiroba as e:
                self.import_page(req, q, T("這不是 scores.db，也不是 Hiroba 的資料（{why}）。", why=T(str(e))), True)
                return
            if not plays:
                self.import_page(req, q, T("這不是 scores.db，也找不到 Hiroba 的成績（需要有分數的譜面）。"), True)
                return
            if not self.hiroba_catalog.ready():
                self.import_page(req, q, T("伺服器還沒有曲目清單，暫時無法匯入 Hiroba 的成績。"), True)
                return
        now = int(time.time())
        with self.s.lock:
            n = self.s.one("SELECT COUNT(*) AS n FROM score_uploads WHERE forge_uid=? AND at>?", (uid, now - 3600))["n"]
            if n >= UPLOADS_PER_HOUR:
                self.import_page(req, q, T("上傳太多次，請一小時後再試。"), True)
                return
            self.s.run("INSERT INTO score_uploads VALUES (?,?)", (uid, now))
        self._sweep_uploads()
        token = secrets.token_urlsafe(18)
        path = self._upload_path(uid, token, kind)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        del data, body, parts
        if kind == "hiroba":
            self._hiroba_preview(req, code, token, fn or "", who, hiroba.match(self.hiroba_catalog, plays))
            return
        try:
            con = open_scores_db(path)
            try:
                players = file_players(con)
            finally:
                con.close()
        except (BadFile, sqlite3.DatabaseError) as e:
            path.unlink(missing_ok=True)
            self.import_page(req, q, T(str(e)) if isinstance(e, BadFile) else T("無法讀取這個資料庫（檔案可能損壞）。"), True)
            return
        if not players:
            path.unlink(missing_ok=True)
            self.import_page(req, q, T("檔案裡沒有任何成績。"), True)
            return
        default = next((p for p in players if p["id"] == code), players[0])
        acct = self._import_account(req, code)
        mine = f' <span class="small muted">{T("（這個帳號）")}</span>'
        rows = "".join(
            f'<tr><td><label><input type="radio" name="player_id" value="{S.esc(p["id"])}"'
            f'{" checked" if p is default else ""}> {S.esc(p["name"] or T("（沒有名字）"))}</label>'
            f'{mine if p["id"] == code else ""}</td>'
            f'<td class="small muted">{S.esc(p["id"][:4] + "…" + p["id"][-4:] if len(p["id"]) > 10 else p["id"])}</td>'
            f'<td class="num">{p["charts"]:,}</td><td class="num">{p["plays"]:,}</td>'
            f'<td class="small muted">{S.when(p["last"]) if p["last"] else "—"}</td></tr>' for p in players)
        body = f"""<h1>{T("匯入成績：選玩家")}</h1>
<p class="small"><a href="/me/import?code={urllib.parse.quote(code)}">{T("← 重新選檔案")}</a></p>
<div class="card"><p class="small">{T("檔案 {file} 裡有這些玩家。選要匯入到「{name}」的那位：",
 file=f'<code>{S.esc((fn or "")[:80])}</code>', name=S.esc(acct["username"]))}</p>
<form method="post" action="/me/import/run"><input type="hidden" name="csrf" value="{self._csrf(req.sess)}">
<input type="hidden" name="code" value="{S.esc(code)}"><input type="hidden" name="token" value="{S.esc(token)}">
<table><tr><th>{T("玩家")}</th><th>ID</th><th class="num">{T("譜面")}</th><th class="num">{T("遊玩")}</th><th>{T("最後遊玩")}</th></tr>{rows}</table>
<p><button class="btn small">{T("匯入")}</button></p></form></div>"""
        self.page(req, T("匯入成績"), body)

    def import_run(self, req, form) -> None:
        uid = req.sess["uid"]
        code, token, player = form.get("code", ""), form.get("token", ""), form.get("player_id", "")
        q = {"code": code}
        if not self._owns(uid, code):
            self.import_page(req, q, T("找不到這個遊戲帳號。"), True)
            return
        kind = "hiroba" if form.get("kind") == "hiroba" else "db"
        path = self._upload_path(uid, token, kind) if TOKEN.match(token) else None
        if path is None or not path.exists() or time.time() - path.stat().st_mtime > UPLOAD_KEEP:
            self.import_page(req, q, T("上傳的檔案已經過期，請重新上傳。"), True)
            return
        if kind == "hiroba":
            self._hiroba_run(req, uid, code, path)
            return
        try:
            con = open_scores_db(path)
            try:
                if player not in {p["id"] for p in file_players(con)}:
                    self.import_page(req, q, T("請選檔案裡的一位玩家。"), True)
                    return
                res = import_player(self.s, con, player, code)
            finally:
                con.close()
        except (BadFile, sqlite3.DatabaseError) as e:
            self.import_page(req, q, T(str(e)) if isinstance(e, BadFile) else T("無法讀取這個資料庫（檔案可能損壞）。"), True)
            return
        finally:
            if path.exists():
                path.unlink(missing_ok=True)
        self._import_done(req, uid, code, player, res["added"], res["not_better"], res["invalid"],
                          f'<div>{T("略過（資料不完整）")}<b>{res["invalid"]:,}</b></div><div>{T("檔案裡的遊玩")}<b>{res["plays"]:,}</b></div>',
                          T("每個譜面只取檔案裡最好的一次（{n} 個譜面）。上傳的檔案已刪除。", n=f'{res["charts"]:,}'))

    def _import_done(self, req, uid: str, code: str, source: str, added: list, not_better: int, invalid: int,
                     more: str, note: str) -> None:
        self.s.run("""INSERT INTO score_imports(forge_uid, access_code, player_id, added, not_better, invalid, at)
                      VALUES (?,?,?,?,?,?,?)""", (uid, code, source, len(added), not_better, invalid, int(time.time())))
        if added:
            self.invalidate_board()
        shown = added[-200:][::-1]
        trs = "".join(
            f'<tr><td><a href="/song/{S.esc(p["hash"])}">{S.esc(self.song_name(p["hash"]))}</a></td>'
            f'<td>{S.course_badge(p["difficulty"])}</td><td class="num">{p["score"]:,}</td><td>{S.crown_badge(p["crown"])}</td>'
            f'<td class="small muted num">{format(p["before"][1], ",") if p["before"] else T("（新）")}</td></tr>' for p in shown)
        table = (f'<table><tr><th>{T("曲目")}</th><th>{T("難度")}</th><th class="num">{T("分數")}</th><th></th><th class="num">{T("原本最佳")}</th></tr>'
                 f'{trs}</table>' + (f'<p class="small muted">{T("只列出最近的 200 筆。")}</p>' if len(added) > 200 else "")
                 ) if added else f"<p class='muted'>{T('沒有比這裡更好的成績，什麼都沒有加入。')}</p>"
        qc = urllib.parse.quote(code)
        body = f"""<h1>{T("匯入完成")}</h1>
<p class="small"><a href="/me?a={qc}">{T("← 我的頁面")}</a>　<a href="/me/scores?code={qc}">{T("遊玩紀錄")}</a></p>
<div class="card"><div class="kv"><div>{T("匯入")}<b>{len(added):,}</b></div><div>{T("略過（這裡已有更好或相同的）")}<b>{not_better:,}</b></div>
{more}</div>
<p class="small muted">{note}</p></div>
<div class="card">{table}</div>"""
        self.page(req, T("匯入完成"), body)

    # ------------------------------------------------------------------------------------------------------------
    # Donder Hiroba sync (a bookmarklet run on the member's own logged-in donderhiroba.jp tab)
    #
    # The bookmarklet carries a key naming the member and the game account (signed; "重新產生" changes its gen, which
    # turns the old one off). It loads /me/import/hiroba.js, which reads the member's Hiroba score pages with GET only
    # (as hiroba_scrape.js does) and posts them as a plain form to /me/import/hiroba-push: no CORS and no password, the
    # member's Hiroba login never leaves the browser. The push only keeps the data as an upload and redirects to
    # /me/import/hiroba, where the member, logged in here, sees what matches and presses 匯入 (the step-3 run above).
    # A leaked key can do no more than offer data for that confirmation.

    def _hiroba_gen(self, uid: str, code: str) -> int:
        r = self.s.one("SELECT gen FROM hiroba_keys WHERE forge_uid=? AND access_code=?", (uid, code))
        return r["gen"] if r else 0

    def _hiroba_key(self, uid: str, code: str) -> str:
        payload = base64.urlsafe_b64encode(
            json.dumps([uid, code, self._hiroba_gen(uid, code)], separators=(",", ":")).encode()).decode().rstrip("=")
        return payload + "." + self._sign("hiroba-key:" + payload)[:32]

    def _hiroba_key_owner(self, key: str) -> tuple[str, str] | None:
        payload, _, sig = key.partition(".")
        if not payload or len(key) > 600 or not hmac.compare_digest(sig, self._sign("hiroba-key:" + payload)[:32]):
            return None
        try:
            uid, code, gen = json.loads(base64.urlsafe_b64decode(payload + "=" * (-len(payload) % 4)))
        except (ValueError, TypeError):
            return None
        if not isinstance(uid, str) or not isinstance(code, str) or gen != self._hiroba_gen(uid, code):
            return None
        return (uid, code) if self._owns(uid, code) else None

    def _hiroba_bookmarklet(self, req, code: str) -> str:
        base = self.public_url or f"http://{req.headers.get('Host', '')}"
        cfg = json.dumps({"key": self._hiroba_key(req.sess["uid"], code), "base": base, "lang": I18N.lang()})
        return ("javascript:(function(){window.ZDON_HB=" + cfg + ";var s=document.createElement('script');"
                "s.src=ZDON_HB.base+'/me/import/hiroba.js?t='+Date.now();s.onerror=function(){alert("
                + json.dumps(T("Z-DON：無法載入同步程式，請稍後再試。"), ensure_ascii=False)
                + ")};document.head.appendChild(s)})()")

    def _hiroba_card(self, req, code: str) -> str:
        js = S.esc(self._hiroba_bookmarklet(req, code))
        how = T("把下面的按鈕{b}拖到瀏覽器的書籤列{end}。之後在已登入的 {hiroba} 點這個書籤，它會在那個分頁讀取你的成績（只讀，不改任何東西），"
                "讀完回到這裡讓你確認再匯入。第一次要逐首讀取，可能要幾分鐘；之後只讀有變動的歌。你的 Hiroba 帳號密碼不會經過 Z-DON。",
                b="<b>", end="</b>", hiroba='<a href="https://donderhiroba.jp/" rel="noopener">donderhiroba.jp</a>')
        drag = S.js_str(T("請把這個按鈕拖到書籤列，再到 donderhiroba.jp 點它。"))
        return f"""<div class="card"><h2 style="margin-top:0">{T("從 Donder Hiroba 同步")}</h2>
<p class="small">{how}</p>
<p><a class="btn small" href="{js}" onclick="alert({drag});return false">{T("Z-DON 同步")}</a></p>
<p class="small muted">{T("這個書籤只對這個遊戲帳號有效，請不要分享。外流的話按「重新產生」，舊的書籤就失效。")}</p>
<form method="post" action="/me/import/hiroba-key" style="display:inline">
<input type="hidden" name="csrf" value="{self._csrf(req.sess)}"><input type="hidden" name="code" value="{S.esc(code)}">
<button class="btn small sec">{T("重新產生")}</button></form></div>"""

    def hiroba_key_new(self, req, form) -> None:
        uid, code = req.sess["uid"], form.get("code", "")
        if not self._owns(uid, code):
            self.import_page(req, {"code": code}, T("找不到這個遊戲帳號。"), True)
            return
        with self.s.lock:
            self.s.run("""INSERT INTO hiroba_keys VALUES (?,?,1) ON CONFLICT(forge_uid, access_code)
                          DO UPDATE SET gen = gen + 1""", (uid, code))
        self.import_page(req, {"code": code}, T("已重新產生同步書籤：請把新的按鈕拖到書籤列，舊的已失效。"))

    def hiroba_js(self, req) -> None:
        req.send(200, HIROBA_JS.read_bytes(), "text/javascript; charset=utf-8", {"Cache-Control": "no-cache"})

    def hiroba_push(self, req) -> None:
        """POST /me/import/hiroba-push (a form from donderhiroba.jp: key, data = the scrape's JSON). No session or CSRF
        here (the member's cookie is not sent cross-site): the key names the account, and nothing is imported before the
        member confirms on /me/import/hiroba."""
        try:
            length = int(req.headers.get("Content-Length", "-1"))
        except ValueError:
            length = -1
        limit = HIROBA_MAX * 3 + 4096  # urlencoded: a byte may take three
        if length < 0 or length > limit:
            req.close_connection = True
            self.page(req, T("資料太大"), f"<h1>{T('資料太大')}</h1><p>{T('Hiroba 的資料太大，無法同步。')}</p>", 413)
            return
        raw = req.rfile.read(length) if length else b""
        form = {k: v[-1] for k, v in urllib.parse.parse_qs(raw.decode("utf-8", "replace"), keep_blank_values=True).items()}
        del raw
        owner = self._hiroba_key_owner(form.get("key", ""))
        if owner is None:
            self.page(req, T("書籤已失效"), f"<h1>{T('書籤已失效')}</h1><p>"
                      f"{T('這個同步書籤已經失效。請到{link}匯入成績{end}頁把新的「Z-DON 同步」按鈕拖到書籤列。', link='<a href=/me/import>', end='</a>')}</p>",
                      403)
            return
        uid, code = owner
        data = form.get("data", "").encode("utf-8")
        q = urllib.parse.quote(code)

        def fail(msg: str) -> None:
            self.page(req, T("同步失敗"), f"<h1>{T('同步失敗')}</h1><p>{S.esc(msg)}</p><p><a href='/me/import?code={q}'>{T('回匯入成績')}</a></p>",
                      400)

        if len(data) > HIROBA_MAX:
            fail(T("Hiroba 的資料最大 {mb} MB。", mb=HIROBA_MAX // (1024 * 1024)))
            return
        try:
            _, plays = hiroba.charts(hiroba.load(data))
        except hiroba.BadHiroba as e:
            fail(T(str(e)))
            return
        if not plays:
            fail(T("沒有讀到任何有分數的譜面。"))
            return
        now = int(time.time())
        with self.s.lock:
            n = self.s.one("SELECT COUNT(*) AS n FROM score_uploads WHERE forge_uid=? AND at>?", (uid, now - 3600))["n"]
            if n >= UPLOADS_PER_HOUR:
                fail(T("同步太多次，請一小時後再試。"))
                return
            self.s.run("INSERT INTO score_uploads VALUES (?,?)", (uid, now))
        self._sweep_uploads()
        token = secrets.token_urlsafe(18)
        path = self._upload_path(uid, token, "hiroba")
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        req.redirect(f"/me/import/hiroba?code={q}&token={urllib.parse.quote(token)}")

    def hiroba_pushed(self, req, query) -> None:
        """GET /me/import/hiroba?code&token: the pushed data's preview, for the member it belongs to."""
        code, token = query.get("code", ""), query.get("token", "")
        if not req.sess:
            here = "/me/import/hiroba?" + urllib.parse.urlencode({"code": code, "token": token})
            req.redirect("/auth/login?next=" + urllib.parse.quote(here))
            return
        uid = req.sess["uid"]
        q = {"code": code}
        if not self._owns(uid, code):
            self.import_page(req, q, T("找不到這個遊戲帳號（請用綁定它的帳號登入）。"), True)
            return
        path = self._upload_path(uid, token, "hiroba") if TOKEN.match(token) else None
        if path is None or not path.exists() or time.time() - path.stat().st_mtime > UPLOAD_KEEP:
            self.import_page(req, q, T("同步的資料已經過期或已匯入，請再點一次書籤。"), True)
            return
        if not self.hiroba_catalog.ready():
            self.import_page(req, q, T("伺服器還沒有曲目清單，暫時無法匯入 Hiroba 的成績。"), True)
            return
        try:
            who, plays = hiroba.charts(hiroba.load(path.read_bytes()))
        except hiroba.BadHiroba as e:
            self.import_page(req, q, T(str(e)), True)
            return
        self._hiroba_preview(req, code, token, T("Donder Hiroba 同步"), who, hiroba.match(self.hiroba_catalog, plays))

    # ------------------------------------------------------------------------------------------------------------
    # Donder Hiroba

    @staticmethod
    def _title_list(label: str, titles: list[str]) -> str:
        if not titles:
            return ""
        items = "、".join(S.esc(t) for t in titles[:300]) + ("……" if len(titles) > 300 else "")
        return (f'<details><summary class="small">{T("{label}（{n} 首）", label=label, n=f"{len(titles):,}")}</summary>'
                f'<p class="small">{items}</p></details>')

    def _hiroba_preview(self, req, code: str, token: str, fn: str, who: dict, m: dict) -> None:
        acct = self._import_account(req, code)
        name = " ".join(x for x in (who["name"], T("太鼓番 {no}", no=who["taiko_no"]) if who["taiko_no"] else "") if x)
        several = self._title_list(T("同名的譜面有好幾個版本，沒有匯入"), m["several"])
        missing = self._title_list(T("ESE 裡找不到，沒有匯入"), m["missing"])
        shown = ("：" + S.esc(name)) if name else ""
        disabled = "" if m["best"] else " disabled"
        body = f"""<h1>{T("匯入 Hiroba 成績")}</h1>
<p class="small"><a href="/me/import?code={urllib.parse.quote(code)}">{T("← 重新選檔案")}</a></p>
<div class="card"><p class="small">{T("檔案 {file}", file=f"<code>{S.esc(fn[:80])}</code>")}{shown}</p>
<div class="kv"><div>{T("對得上的歌")}<b>{m["matched"]:,}</b></div><div>{T("可匯入的譜面")}<b>{len(m["best"]):,}</b></div>
<div>{T("對不上的歌")}<b>{len(m["several"]) + len(m["missing"]):,}</b></div></div>
<p class="small">{T("要匯入到「{name}」。每個譜面比這裡的最佳好（先比王冠、再比分數）才加入，不會蓋掉更好的成績。", name=S.esc(acct["username"]))}</p>
{several}{missing}
<form method="post" action="/me/import/run"><input type="hidden" name="csrf" value="{self._csrf(req.sess)}">
<input type="hidden" name="code" value="{S.esc(code)}"><input type="hidden" name="token" value="{S.esc(token)}">
<input type="hidden" name="kind" value="hiroba"><p><button class="btn small"{disabled}>{T("匯入")}</button></p>
</form></div>"""
        self.page(req, T("匯入 Hiroba 成績"), body)

    def _hiroba_run(self, req, uid: str, code: str, path: Path) -> None:
        try:
            who, plays = hiroba.charts(hiroba.load(path.read_bytes()))
            if not self.hiroba_catalog.ready():
                raise hiroba.BadHiroba(N_("伺服器還沒有曲目清單。"))
            m = hiroba.match(self.hiroba_catalog, plays)
        except hiroba.BadHiroba as e:
            self.import_page(req, {"code": code}, T(str(e)), True)
            return
        finally:
            path.unlink(missing_ok=True)
        added, not_better = merge_best(self.s, code, m["best"], m["titles"])
        off = len(m["several"]) + len(m["missing"])
        self._import_done(req, uid, code, "hiroba:" + who["taiko_no"], added, not_better, off,
                          f'<div>{T("對不上 ESE 的歌")}<b>{off:,}</b></div><div>{T("Hiroba 的譜面")}<b>{len(plays):,}</b></div>',
                          T("對得上 {songs} 首歌、{charts} 個譜面。Hiroba 沒有遊玩日期，成績以現在的時間記錄。上傳的檔案已刪除。",
                            songs=f'{m["matched"]:,}', charts=f'{len(m["best"]):,}'))
