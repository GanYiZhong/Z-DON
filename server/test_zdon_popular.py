"""The title screen's popular songs (GET /most_played_songs).

    cd server && python -m unittest test_zdon_popular -v

Temporary data folder only; never zdon_data or zdon_server.toml.
"""
from __future__ import annotations

import json
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import zdon_server as Z  # noqa: E402

CODE = "11111111111111111111"


class PopularSongsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        toml = root / "zdon_server.toml"
        toml.write_text(f'data_dir = "{(root / "data").as_posix()}"\n', encoding="utf-8")
        cfg = Z.load_config(toml)
        self.data = Path(cfg["data_dir"])
        self.store = Z.Store(self.data / "zdon.db")
        self.api = Z.Api(cfg, self.store)
        Z.Site(cfg, self.store, self.api.nonces)  # makes the songs table

    def tearDown(self):
        self.store.db.close()
        self.tmp.cleanup()

    def song(self, h: str, title: str, subtitle: str = ""):
        self.store.run("INSERT INTO songs(hash, title, subtitle, updated_at) VALUES (?,?,?,?)", (h, title, subtitle, 0))

    def play(self, h: str, n: int = 1, input_log: str = "[[1,2]]", days_ago: float = 0):
        at = int(time.time() - days_ago * 86400)
        for _ in range(n):
            self.store.run("""INSERT INTO scores(access_code, hash, difficulty, input_log, received_at)
                              VALUES (?,?,?,?,?)""", (CODE, h, 3, input_log, at))

    def popular(self) -> list[dict]:
        status, out = self.api.most_played_songs({})
        self.assertEqual(status, 200)
        return out["songs"]

    def test_counts_game_plays_and_joins_a_songs_difficulties(self):
        for h, t in (("easy", "Alpha"), ("oni", "Alpha"), ("b", "Beta"), ("c", "Gamma")):
            self.song(h, t)
        self.play("easy", 2)
        self.play("oni", 2)
        self.play("b", 3)
        self.play("c", 9, input_log="[]")  # imported: not plays
        self.play("c", 9, days_ago=200)    # long ago
        top = self.popular()
        self.assertEqual([s["title"] for s in top], ["Alpha", "Beta"])
        self.assertEqual(sorted(top[0]["hashes"]), ["easy", "oni"])

    def test_genre_from_the_manifest_and_ten_at_most(self):
        for i in range(12):
            self.song(f"h{i}", f"Song {i:02}")
            self.play(f"h{i}", 12 - i)
        (self.data / "songs").mkdir(parents=True, exist_ok=True)
        (self.data / "songs" / "song_manifest.json").write_text(
            json.dumps({"hashes": {"02 Anime/x/x.tja": ["h0", ""], "Loose/y.tja": ["h1"]}}), encoding="utf-8")
        top = self.popular()
        self.assertEqual(len(top), 10)
        self.assertEqual((top[0]["genre"], top[1]["genre"], top[2]["genre"]), ("Anime", "Loose", ""))

    def test_nothing_yet(self):
        self.assertEqual(self.popular(), [])


if __name__ == "__main__":
    unittest.main()
