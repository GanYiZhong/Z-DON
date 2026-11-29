"""Tests for the Donder Hiroba sync bookmarklet (zdon_site_import.py: /me/import/hiroba-push, /me/import/hiroba,
/me/import/hiroba-key, /me/import/hiroba.js).

    cd server && python -m unittest test_zdon_hiroba_sync -v

A whole server on a random local port with a temporary data folder and a small song manifest; never touches
zdon_data or zdon_server.toml.
"""
from __future__ import annotations

import html
import json
import re
import sys
import unittest
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import test_zdon_hiroba_import as hb  # noqa: E402
from test_zdon_score_import import CODE_A  # noqa: E402

# what site_data/hiroba_sync.js posts: hiroba_scrape.js's scores with the profile
SCRAPE = {"taikoProfile": {"nickname": "どん", "taikoNo": "123456789012"},
          "scores": {"1": {"title": "Foo‐Bar", "levels": {"4": {"crown": 2, "score": 955000, "good": 800, "ok": 10,
                                                                 "bad": 0, "maxCombo": 810, "roll": 30}}},
                     "4": {"title": "Nothing Here", "levels": {"4": {"crown": 1, "score": 5}}}}}


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *a, **k):
        return None


class HirobaSyncTest(hb.HirobaImportTest):
    test_hiroba = None  # runs in HirobaImportTest

    def key(self) -> str:
        status, page = self.request(f"/me/import?code={CODE_A}", "uid-a")
        self.assertEqual(status, 200)
        href = html.unescape(re.search(r'href="(javascript:[^"]+)"', page).group(1))
        return json.loads(re.search(r"window\.ZDON_HB=(\{.*?\});", href).group(1))["key"]

    def push(self, key: str, data: str) -> tuple[int, str, str]:
        body = urllib.parse.urlencode({"key": key, "data": data}).encode()
        req = urllib.request.Request(self.base + "/me/import/hiroba-push", data=body, method="POST", headers={
            "Content-Type": "application/x-www-form-urlencoded", "Origin": "https://donderhiroba.jp"})
        try:
            with urllib.request.build_opener(NoRedirect).open(req, timeout=30) as r:
                return r.status, r.read().decode(), ""
        except urllib.error.HTTPError as e:
            return e.code, e.read().decode(), e.headers.get("Location", "")

    def test_sync(self):
        key = self.key()
        before = len(self.uploads_left())
        status, _, loc = self.push(key, json.dumps(SCRAPE, ensure_ascii=False))
        self.assertEqual(status, 303)
        self.assertTrue(loc.startswith(f"/me/import/hiroba?code={CODE_A}&token="), loc)
        self.assertEqual(len(self.uploads_left()), before + 1)
        # not logged in here: to the login, coming back to the same page
        req = urllib.request.Request(self.base + loc)
        try:
            urllib.request.build_opener(NoRedirect).open(req, timeout=30)
        except urllib.error.HTTPError as e:
            self.assertEqual(e.code, 303)
            nxt = urllib.parse.parse_qs(urllib.parse.urlsplit(e.headers["Location"]).query)["next"][0]
            self.assertEqual(nxt, loc)
        # another member: not theirs
        status, page = self.request(loc, "uid-z")
        self.assertIn("找不到這個遊戲帳號", page)
        status, page = self.request(loc, "uid-a")
        self.assertEqual(status, 200, page)
        text = html.unescape(re.sub(r"<[^>]+>", " ", page))
        self.assertIn("Donder Hiroba 同步", text)
        self.assertRegex(text, r"可匯入的譜面\s+1\b")
        self.assertIn("Nothing Here", text)
        status, page = self.run_hiroba(self.token(page))
        self.assertEqual(status, 200, page)
        self.assertRegex(html.unescape(re.sub(r"<[^>]+>", " ", page)), r"匯入\s+1\b")
        self.assertEqual(len(self.uploads_left()), before)
        r = self.store.one("SELECT crown, score FROM scores WHERE access_code=? AND hash=?", (CODE_A, hb.FOO_ONI))
        self.assertEqual((r["crown"], r["score"]), (2, 955000))
        # used up
        status, page = self.request(loc, "uid-a")
        self.assertIn("已經過期或已匯入", page)

    def test_key_refusals(self):
        key = self.key()
        self.assertEqual(self.push("", "{}")[0], 403)
        self.assertEqual(self.push(key[:-1] + ("0" if key[-1] != "0" else "1"), "{}")[0], 403)
        status, page, _ = self.push(key, "not json")
        self.assertEqual(status, 400)
        self.assertEqual(self.push(key, json.dumps({"scores": {}}))[0], 400)
        # a new key turns the old one off
        body = urllib.parse.urlencode({"csrf": self.csrf("uid-a"), "code": CODE_A}).encode()
        status, page = self.request("/me/import/hiroba-key", "uid-a", body, "application/x-www-form-urlencoded")
        self.assertEqual(status, 200)
        self.assertIn("已重新產生", page)
        self.assertEqual(self.push(key, json.dumps(SCRAPE))[0], 403)
        new = self.key()
        self.assertNotEqual(new, key)
        self.assertEqual(self.push(new, json.dumps(SCRAPE))[0], 303)
        # without the page's CSRF the key is not changed
        body = urllib.parse.urlencode({"csrf": "bad", "code": CODE_A}).encode()
        self.assertEqual(self.request("/me/import/hiroba-key", "uid-a", body, "application/x-www-form-urlencoded")[0], 403)
        self.assertEqual(self.key(), new)

    def test_script(self):
        with urllib.request.urlopen(self.base + "/me/import/hiroba.js", timeout=30) as r:
            self.assertIn("javascript", r.headers["Content-Type"])
            self.assertIn(b"/me/import/hiroba-push", r.read())


if __name__ == "__main__":
    unittest.main()
