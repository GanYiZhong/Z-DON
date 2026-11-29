"""Tests for the site's languages (zdon_i18n.py; the picker and Accept-Language in zdon_site.Site.handle).

    cd server && python -m unittest test_zdon_i18n -v

Checks that every text the site shows is in every catalog with the same {fields}, and serves pages in each language
from a whole server on a random local port with a temporary data folder (never zdon_data or zdon_server.toml).
"""
from __future__ import annotations

import re
import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from http.server import ThreadingHTTPServer
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import zdon_i18n as I  # noqa: E402
import zdon_server as Z  # noqa: E402


class CatalogTest(unittest.TestCase):
    def test_complete(self):
        texts = I.used_texts()
        self.assertGreater(len(texts), 200)
        for code in I.LANGS:
            if code == I.DEFAULT:
                continue
            cat = I.catalog(code)
            with self.subTest(lang=code):
                self.assertEqual(sorted(texts - set(cat)), [], "missing")
                for src in texts:
                    self.assertEqual(I.fields(cat[src]), I.fields(src), src)

    def test_pick(self):
        for header, want in (("zh-TW,zh;q=0.9", "zh-Hant"), ("zh-HK", "zh-Hant"), ("zh", "zh-Hant"),
                             ("zh-CN,zh;q=0.9,en;q=0.8", "zh-Hans"), ("zh-Hans-SG", "zh-Hans"), ("ja-JP,ja;q=0.9", "ja"),
                             ("ko-KR", "ko"), ("en-US,en;q=0.9", "en"), ("fr-FR,fr;q=0.9", "en"),
                             ("fr,ja;q=0.5", "ja"), ("en;q=0.2,ko;q=0.8", "ko"), ("", "zh-Hant"), ("ja;q=0", "zh-Hant")):
            self.assertEqual(I.pick(header), want, header)

    def test_translate(self):
        I.set_lang("en")
        try:
            self.assertEqual(I.T("魔王"), "Extreme")
            self.assertIn("7", I.T("全站第 {rank} 名", rank=7))
            self.assertEqual(I.T("not a catalog text {x}", x=1), "not a catalog text 1")
        finally:
            I.set_lang(I.DEFAULT)
        self.assertEqual(I.T("魔王"), "魔王")


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *a, **k):
        return None


class PagesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        root = Path(cls.tmp.name)
        toml = root / "zdon_server.toml"
        toml.write_text(f'data_dir = "{(root / "data").as_posix()}"\n[site]\nsession_secret = "test-secret"\n',
                        encoding="utf-8")
        cfg = Z.load_config(toml)
        cls.store = Z.Store(cfg["data_dir"] / "zdon.db")
        api = Z.Api(cfg, cls.store)
        cls.site = Z.Site(cfg, cls.store, api.nonces)
        cls.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Z.make_handler(cfg, api, cls.site))
        cls.httpd.daemon_threads = True
        threading.Thread(target=cls.httpd.serve_forever, daemon=True).start()
        cls.base = f"http://127.0.0.1:{cls.httpd.server_address[1]}"

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()
        cls.httpd.server_close()
        cls.store.db.close()
        cls.tmp.cleanup()

    def get(self, path: str, headers: dict | None = None) -> tuple[int, str, dict]:
        req = urllib.request.Request(self.base + path, headers=headers or {})
        try:
            with urllib.request.build_opener(NoRedirect).open(req, timeout=30) as r:
                return r.status, r.read().decode(), dict(r.headers)
        except urllib.error.HTTPError as e:
            return e.code, e.read().decode(), dict(e.headers)

    def test_languages(self):
        pages = ("/", "/download", "/songs", "/leaderboard", "/tables", "/skins", "/song/nothing-here", "/me/import")
        for code in I.LANGS:
            for path in pages:
                status, page, _ = self.get(path, {"Cookie": f"zdon_lang={code}"})
                self.assertIn(status, (200, 303, 404), (code, path))
                if status == 303:
                    continue
                self.assertIn(f'<html lang="{code}">', page)
                if code not in ("zh-Hant", "zh-Hans"):
                    text = re.sub(r"<[^>]+>", " ", page.split("<main>")[1].split("</main>")[0])
                    self.assertIsNone(re.search(r"[一-鿿]{2,}", text) if code in ("en", "ko") else None,
                                      (code, path, text[:300]))
        # the browser's language when no cookie says otherwise
        self.assertIn('<html lang="ja">', self.get("/", {"Accept-Language": "ja-JP"})[1])
        self.assertIn('<html lang="zh-Hant">', self.get("/", {"Accept-Language": "ja", "Cookie": "zdon_lang=zh-Hant"})[1])

    def test_picker(self):
        status, page, _ = self.get("/songs", {"Cookie": "zdon_lang=en"})
        self.assertIn('href="/lang/ja?next=%2Fsongs"', page)
        status, _, headers = self.get("/lang/ja?next=%2Fsongs%3Fq%3Dx")
        self.assertEqual((status, headers["Location"]), (303, "/songs?q=x"))
        self.assertIn("zdon_lang=ja", headers["Set-Cookie"])
        # only a path on this site; an unknown language sets nothing
        status, _, headers = self.get("/lang/en?next=https://evil.example/")
        self.assertEqual(headers["Location"], "/")
        status, _, headers = self.get("/lang/xx?next=/songs")
        self.assertNotIn("Set-Cookie", headers)


if __name__ == "__main__":
    unittest.main()
