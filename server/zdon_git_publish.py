"""Publish skins and songs to the Z-DON Gitea (git.taiko.ac, D:\\ZDonGit on this PC) for YataiDON players.

    python server/zdon_git_publish.py skin <name> [<name> ...]
        the skin as `publish-skin` last published it (server/zdon_data/skins/<name>/main, with checksums.sha256)
        -> https://git.taiko.ac/zdon/<name>, branch main. In the game: Skins/<name>/.skin-repo =
        "https://git.taiko.ac/zdon/<name>" and "main" (the skin updater asks <repo>/raw|media/branch/main/...).
    python server/zdon_git_publish.py songs <Songs folder>
        the folder -> https://git.taiko.ac/zdon/songs (audio / video in git LFS), then the song manifest
        (server/zdon_data/songs/song_manifest.json, served by zdon_server at /song_manifest). In the game's
        config.toml: tja_path = [ 'Songs', 'https://zdon.taiko.ac/song_manifest' ].
    python server/zdon_git_publish.py sync ESE https://ese.tjadataba.se/ESE/ESE
        a copy of another server's repo, fetched in pieces that survive a dropped connection (Gitea's own pull
        mirror restarts a 20 GB clone from zero), to git.taiko.ac/zdon/ESE; run again to update.
    python server/zdon_git_publish.py mirror ESE --extra ESE-Version-Sorting:"ESE Version Sorting"
        the song manifest from a song repo Gitea mirrors (git.taiko.ac/zdon/ESE, a pull mirror of
        ese.tjadataba.se/ESE/ESE, synced every 8 h) instead; --extra adds another mirror's text files (song lists,
        dan courses) as a folder of their own. Run it again after a sync.

Each repo keeps its git folder in D:\\ZDonGit\\work\\<repo>.git with the source folder as the work tree, so nothing
is copied. Pushes go to http://127.0.0.1:3000 as the `zdon` account with the token in D:\\ZDonGit\\publisher.token.
The manifest's chart hashes come from the game itself (`YataiDON --song-hashes`), so they match what it computes."""
from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
GIT_HOME = Path(os.environ.get("ZDON_GIT_HOME", r"D:\ZDonGit"))
LOCAL = os.environ.get("ZDON_GIT_LOCAL", "http://127.0.0.1:3000")
PUBLIC = os.environ.get("ZDON_GIT_PUBLIC", "https://git.taiko.ac")
OWNER = "zdon"
DATA = HERE / "zdon_data"
GAME = Path(os.environ.get("ZDON_GAME", HERE.parent / "build" / "bin" / "YataiDON.exe"))   # any copy (its log goes beside it)

# stored in LFS (Gitea's /media/ endpoint serves the real file); charts, box.def and images stay plain git
LFS_PATTERNS = ["*.ogg", "*.OGG", "*.mp3", "*.MP3", "*.wav", "*.WAV", "*.opus", "*.flac", "*.m4a",
                "*.mp4", "*.MP4", "*.webm", "*.avi", "*.mkv", "*.wmv", "*.mov"]
# never published from a Songs folder: other tools' caches and leftovers
SONG_EXCLUDES = [".omc/", ".claude/", ".manifest*", ".downloaded*", "*.bak", "Thumbs.db", "desktop.ini", ".DS_Store",
                 "*.db", "*.tmp", ".git/", "*.zip", "*.py", "*.vbs", "*.bat", "*.exe",
                 # this machine's own: online battle downloads, the player's favourites / recently played lists
                 "/Z-DON Online/", "/14 Favorites/song_list.txt", "/15 Recently Played/song_list.txt"]


def token() -> str:
    return (GIT_HOME / "publisher.token").read_text(encoding="utf-8").strip()


def api(method: str, path: str, body: dict | None = None):
    req = urllib.request.Request(LOCAL + "/api/v1" + path, method=method,
                                 data=json.dumps(body).encode() if body is not None else None,
                                 headers={"Authorization": "token " + token(), "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        return e.code, None


def ensure_repo(name: str, description: str) -> None:
    status, _ = api("GET", f"/repos/{OWNER}/{name}")
    if status == 200:
        return
    status, _ = api("POST", "/user/repos", {"name": name, "description": description, "private": False,
                                            "default_branch": "main", "auto_init": False})
    if status not in (200, 201):
        sys.exit(f"could not create {OWNER}/{name} (HTTP {status})")
    print(f"created {PUBLIC}/{OWNER}/{name}")


def git(gitdir: Path, worktree: Path, *args: str, capture=False, env_extra: dict | None = None) -> str:
    env = dict(os.environ, GIT_DIR=str(gitdir), GIT_WORK_TREE=str(worktree))
    # the token as the password of a credential helper for this run only (never written to a config file or a
    # remote URL); git-lfs asks the same helper (it ignores an http.extraHeader given this way)
    env.update({"GIT_CONFIG_COUNT": "2",
                "GIT_CONFIG_KEY_0": "credential.helper", "GIT_CONFIG_VALUE_0": "",
                "GIT_CONFIG_KEY_1": "credential.helper",
                "GIT_CONFIG_VALUE_1": f"!f() {{ echo username={OWNER}; echo \"password=$ZDON_GIT_TOKEN\"; }}; f",
                "ZDON_GIT_TOKEN": token(), "GIT_TERMINAL_PROMPT": "0"})
    env.update(env_extra or {})
    r = subprocess.run(["git", *args], cwd=worktree, env=env, check=True,
                       stdout=subprocess.PIPE if capture else None)
    return r.stdout.decode("utf-8") if capture else ""


def init_gitdir(name: str, worktree: Path, lfs: bool, excludes: list[str]) -> Path:
    gitdir = GIT_HOME / "work" / f"{name}.git"
    if not gitdir.exists():
        gitdir.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "init", "-q", "--bare", "-b", "main", str(gitdir)], check=True)
        g = lambda *a: subprocess.run(["git", f"--git-dir={gitdir}", *a], check=True)  # noqa: E731
        g("config", "core.bare", "false")
        g("config", "core.quotepath", "false")
        g("config", "core.autocrlf", "false")
        g("config", "core.precomposeunicode", "true")
        g("config", "core.longpaths", "true")
        g("config", "user.name", "Z-DON")
        g("config", "user.email", "zdon@git.taiko.ac")
        g("remote", "add", "origin", f"{LOCAL}/{OWNER}/{name}.git")
        if lfs:
            g("config", "lfs.url", f"{LOCAL}/{OWNER}/{name}.git/info/lfs")
            g("config", "filter.lfs.clean", "git-lfs clean -- %f")
            g("config", "filter.lfs.smudge", "git-lfs smudge -- %f")
            g("config", "filter.lfs.process", "git-lfs filter-process")
            g("config", "filter.lfs.required", "true")
    info = gitdir / "info"
    info.mkdir(exist_ok=True)
    (info / "exclude").write_text("\n".join(excludes) + "\n", encoding="utf-8")
    # the LFS rules live in the git folder, not in the published folder
    (info / "attributes").write_text(
        "".join(f"{p} filter=lfs diff=lfs merge=lfs -text\n" for p in LFS_PATTERNS) if lfs else "", encoding="utf-8")
    return gitdir


def commit_and_push(name: str, gitdir: Path, worktree: Path, message: str, lfs: bool) -> str:
    git(gitdir, worktree, "add", "-A")
    changed = git(gitdir, worktree, "status", "--porcelain", capture=True).strip()
    has_head = subprocess.run(["git", f"--git-dir={gitdir}", "rev-parse", "-q", "--verify", "HEAD"],
                              stdout=subprocess.DEVNULL).returncode == 0
    if changed or not has_head:
        git(gitdir, worktree, "commit", "-q", "-m", message)
    if lfs:
        git(gitdir, worktree, "lfs", "push", "origin", "main")
    git(gitdir, worktree, "push", "-q", "origin", "main")
    head = git(gitdir, worktree, "rev-parse", "HEAD", capture=True).strip()
    print(f"{PUBLIC}/{OWNER}/{name}: main = {head[:12]}" + ("" if changed or not has_head else " (no changes)"))
    return head


# ------------------------------------------------------------------------------------------------------------ skins
def cmd_skin(args) -> None:
    for name in args.names:
        src = DATA / "skins" / name / "main"
        if not (src / "checksums.sha256").is_file():
            sys.exit(f"{src}: not published (run zdon_server.py publish-skin first)")
        ensure_repo(name, f"YataiDON skin {name} (Z-DON)")
        gitdir = init_gitdir(name, src, lfs=False, excludes=[])
        commit_and_push(name, gitdir, src, f"{name}: publish", lfs=False)
        print(f"  .skin-repo: {PUBLIC}/{OWNER}/{name}\n              main")


# ------------------------------------------------------------------------------------------------------------ songs
def glob_escape(rel: str) -> str:
    """A path as a literal gitignore pattern."""
    return "".join("\\" + c if c in "*?[]!# " else c for c in rel)


def read_text(p: Path) -> str:
    b = p.read_bytes()
    if b.startswith(b"\xef\xbb\xbf"):
        return b[3:].decode("utf-8", "replace")
    if b.startswith((b"\xff\xfe", b"\xfe\xff")):
        return b.decode("utf-16", "replace")
    try:
        return b.decode("utf-8")
    except UnicodeDecodeError:
        return b.decode("cp932", "replace")


def chart_stub(text: str) -> str:
    """The chart without its notes: every line outside #START .. #END, each block as an empty #START / #END pair
    (song select lists it; the whole chart is fetched when the song is chosen)."""
    out, inside = [], False
    for line in text.replace("\r\n", "\n").replace("\r", "\n").split("\n"):
        s = line.strip()
        up = s.upper()
        if not inside:
            if up.startswith("#START"):
                inside = True
                out.append(s)
            elif s:
                out.append(line.rstrip())
        elif up.startswith("#END"):
            inside = False
            out.append("#END")
    return "\n".join(out) + "\n"


def cmd_songs(args) -> None:
    root = Path(args.folder).resolve()
    if not root.is_dir():
        sys.exit(f"{root}: not a folder")
    ensure_repo("songs", "YataiDON songs (Z-DON)")
    # audio that is itself an LFS pointer (a git download that never fetched the file): left out, it has no sound
    pointers = []
    for p in root.rglob("*"):
        if p.is_file() and any(p.match(pat) for pat in LFS_PATTERNS) and p.stat().st_size < 1024:
            if p.read_bytes().startswith(b"version https://git-lfs"):
                pointers.append("/" + p.relative_to(root).as_posix())
    for rel in pointers:
        print(f"  left out (an LFS pointer, not audio): {rel[1:]}")
    gitdir = init_gitdir("songs", root, lfs=True, excludes=SONG_EXCLUDES + [glob_escape(r) for r in pointers])
    if pointers:
        git(gitdir, root, "rm", "-q", "--cached", "--ignore-unmatch", "--", *[r[1:] for r in pointers])
    commit = commit_and_push("songs", gitdir, root, "songs: publish", lfs=True)

    files = {}
    listing = git(gitdir, root, "ls-tree", "-r", "-z", "HEAD", capture=True)
    for entry in listing.split("\0"):
        if not entry:
            continue
        meta, rel = entry.split("\t", 1)
        files[rel] = meta.split()[2]

    hashes = {k: v for k, v in chart_hashes(root).items() if k in files}

    stubs = {}
    for rel in files:
        low = rel.lower()
        if low.endswith(".tja") and rel in hashes:
            stubs[rel] = chart_stub(read_text(root / rel))
        elif low.endswith(".def"):
            stubs[rel] = read_text(root / rel)

    write_song_manifest({"commit": commit, "repo": f"{PUBLIC}/{OWNER}/songs", "files": files, "stubs": stubs,
                         "hashes": hashes})


def chart_hashes(root: Path) -> dict:
    """{chart path under root: its 5 course hashes}, computed by the game itself."""
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "hashes.json"
        r = subprocess.run([str(GAME), "--song-hashes", str(root), str(out)], cwd=GAME.parent,
                           stderr=subprocess.PIPE)
        sys.stderr.write(r.stderr.decode("utf-8", "replace")[-2000:])
        if r.returncode != 0 or not out.is_file():
            sys.exit(f"{GAME} --song-hashes failed ({r.returncode})")
        return json.loads(out.read_text(encoding="utf-8"))


def write_song_manifest(body: dict) -> None:
    """server/zdon_data/songs/song_manifest.json (+ version.txt), served by zdon_server at /song_manifest."""
    version = hashlib.sha1(json.dumps(body, ensure_ascii=False, sort_keys=True).encode()).hexdigest()
    dest = DATA / "songs"
    dest.mkdir(parents=True, exist_ok=True)
    if (dest / "version.txt").is_file() and (dest / "version.txt").read_text(encoding="utf-8").strip() == version:
        print(f"song manifest {version[:12]}: unchanged")   # left alone: its ETag stays, nobody downloads it again
        return
    tmp = dest / "song_manifest.json.new"
    tmp.write_text(json.dumps({"version": version, **body}, ensure_ascii=False, separators=(",", ":")),
                   encoding="utf-8")
    os.replace(tmp, dest / "song_manifest.json")
    (dest / "version.txt").write_text(version + "\n", encoding="utf-8")
    print(f"song manifest {version[:12]}: {len(body['files'])} files, {len(body['stubs'])} stubs, "
          f"{len(body['hashes'])} charts hashed")
    print("  config.toml tja_path: 'https://zdon.taiko.ac/song_manifest'")


# ------------------------------------------------------------------------------------------------- mirrored repos
# git servers the game downloads each mirrored repo from at once (all hold the manifest's commit)
DEFAULT_MIRRORS = {"ESE": ["https://git.taiko.ac/zdon/ESE", "https://git2.taiko.ac/zdon/ESE",
                           "https://ese.tjadataba.se/ESE/ESE"]}
# Z-DON's own folders at the root of the song list (not in ESE): path -> box.def text. ESE only has such folders inside
# each version of "ESE Version Sorting"; without the Recently Played and Favorites ones the game keeps no such lists.
ROOT_DEFS = {f"{folder}/box.def": text for folder, text in {
    "13 Recommended": "#TITLE:Recommended\n#TITLEJA:おすすめ曲\n#TITLEZH_TW:推薦歌曲\n"
                      "#COLLECTION:RECOMMENDED\n#FORECOLOR:#8c275c\n",
    "14 Favorites": "#TITLE:Favorites\n#TITLEJA:お気に入り\n#TITLEZH_TW:我的最愛\n"
                    "#COLLECTION:FAVORITE\n#FORECOLOR:#97391e\n",
    "15 Recently Played": "#TITLE:Recently Played\n#TITLEJA:最近あそんだ曲\n#TITLEZH_TW:最近遊玩\n"
                          "#COLLECTION:RECENT\n#FORECOLOR:#237b67\n#BOXCOLOR:#6BEFB0\n",
    "16 Difficulty Sort": "#TITLE:Diff Sort\n#TITLEJA:むずかしさからえらぶ\n#TITLEZH_TW:依難度選擇\n"
                          "#COLLECTION:DIFFICULTY\n#BACKCOLOR:#ff555f\n#FORECOLOR:#9d0d1f\n",
    "17 New": "#TITLE:New Songs\n#TITLEJA:新曲\n#TITLEZH_TW:新曲\n#FORECOLOR:#630052\n"
              "#BOXCOLOR:#F79242,#F79242,#F7A860,#FFC17E,#FFD999,#FFEDAD,#FFECAF,#FFE0A7,#FFD19C,#FFC494,#FFB68C,"
              "#F79C84,#E9777B,#DE5673,#D0356B,#C61863,#C61863\n#COLLECTION:NEW\n",
    "18 Search": "#TITLE:Search Song\n#TITLEJA:曲検索\n#TITLEZH_TW:搜尋歌曲\n#COLLECTION:SEARCH\n"
                 "#BACKCOLOR:#800000\n",
}.items()}
TEXT_STUBS = (".def", ".txt", ".json", ".csv")   # small text files the game gets whole from the manifest


def bare(repo: str) -> Path:
    return GIT_HOME / "repos" / OWNER / f"{repo.lower()}.git"


def tree(repo: str) -> tuple[str, dict]:
    """(HEAD commit, {path: blob}) of a repo on this Gitea."""
    g = ["git", f"--git-dir={bare(repo)}", "-c", "core.quotepath=false"]
    head = subprocess.run(g + ["rev-parse", "HEAD"], check=True, capture_output=True).stdout.decode().strip()
    out = subprocess.run(g + ["ls-tree", "-r", "-z", "HEAD"], check=True, capture_output=True).stdout.decode("utf-8")
    files = {}
    for entry in out.split("\0"):
        if entry:
            meta, rel = entry.split("\t", 1)
            if meta.split()[1] == "blob":
                files[rel] = meta.split()[2]
    return head, files


def extract(repo: str, files: dict, wanted, dest: Path) -> None:
    """The blobs of the wanted paths, written under dest (one `git cat-file --batch`)."""
    rels = [r for r in files if wanted(r)]
    p = subprocess.Popen(["git", f"--git-dir={bare(repo)}", "cat-file", "--batch"], stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE)
    # written from another thread: a pipe holds only so much before git waits for us to read
    feeder = threading.Thread(target=lambda: (p.stdin.write("".join(files[r] + "\n" for r in rels).encode()),
                                              p.stdin.close()))
    feeder.start()
    for rel in rels:
        header = p.stdout.readline().split()
        data = p.stdout.read(int(header[2]))
        p.stdout.read(1)
        target = dest / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    feeder.join()
    p.wait()


def lfs_pointer(blob: bytes) -> tuple[str, int] | None:
    if not blob.startswith(b"version https://git-lfs"):
        return None
    oid = size = None
    for line in blob.decode("utf-8", "replace").splitlines():
        if line.startswith("oid sha256:"):
            oid = line[len("oid sha256:"):].strip()
        elif line.startswith("size "):
            size = int(line[5:])
    return (oid, size) if oid and size is not None else None


def lfs_store(oid: str) -> Path:
    return GIT_HOME / "data" / "lfs" / oid[:2] / oid[2:4] / oid[4:]


def run_retry(cmd: list[str], env=None, tries: int = 5) -> None:
    for i in range(tries):
        if subprocess.run(cmd, env=env).returncode == 0:
            return
        print(f"  failed ({i + 1}/{tries}), again in 60 s: {' '.join(cmd[:4])} ...", flush=True)
        time.sleep(60)
    sys.exit(f"gave up: {' '.join(cmd)}")


def cmd_sync(args) -> None:
    """A repo from another git server, brought here in steps that survive a dropped connection (the history 25
    commits at a time, then each LFS file on its own), pushed to git.taiko.ac/zdon/<name>. Run again to update."""
    name, url = args.name, args.url.removesuffix(".git")
    local = GIT_HOME / "work" / "upstream" / f"{name}.git"
    g = ["git", f"--git-dir={local}"]
    if not local.exists():
        local.parent.mkdir(parents=True, exist_ok=True)
        run_retry(["git", "clone", "--bare", "--depth", "1", "--no-single-branch", url + ".git", str(local)])
    run_retry(g + ["config", "remote.origin.fetch", "+refs/heads/*:refs/heads/*"])
    while (local / "shallow").exists():
        run_retry(g + ["fetch", "--deepen", str(args.step), "origin"])
        print(f"  history: {subprocess.run(g + ['rev-list', '--all', '--count'], capture_output=True).stdout.decode().strip()} commits", flush=True)
    run_retry(g + ["fetch", "--prune", "origin"])
    branch = subprocess.run(g + ["symbolic-ref", "--short", "HEAD"], capture_output=True).stdout.decode().strip()

    # the LFS files of the branch's current tree that this Gitea's store lacks, one at a time from <url>/media
    listing = subprocess.run(g + ["-c", "core.quotepath=false", "ls-tree", "-r", "-z", "-l", branch],
                             check=True, capture_output=True).stdout.decode("utf-8")
    small = {}
    for entry in listing.split("\0"):
        if entry:
            meta, rel = entry.split("\t", 1)
            kind, blob, size = meta.split()[1:4]
            if kind == "blob" and size != "-" and int(size) < 1024:
                small[blob] = rel
    p = subprocess.run(g + ["cat-file", "--batch"], input="".join(b + "\n" for b in small).encode(),
                       capture_output=True, check=True).stdout
    pointers, i = {}, 0
    for blob in small:
        nl = p.index(b"\n", i)
        n = int(p[i:nl].split()[2])
        ptr = lfs_pointer(p[nl + 1:nl + 1 + n])
        i = nl + 1 + n + 1
        if ptr:
            pointers[small[blob]] = ptr
    missing = {rel: ptr for rel, ptr in pointers.items() if not lfs_store(ptr[0]).is_file()}
    print(f"  LFS: {len(pointers)} files in {branch}, {len(missing)} not here yet", flush=True)
    for k, (rel, (oid, size)) in enumerate(sorted(missing.items())):
        src = f"{url}/media/branch/{urllib.parse.quote(branch)}/{urllib.parse.quote(rel)}"
        for attempt in range(5):
            try:
                with urllib.request.urlopen(src, timeout=600) as r:
                    data = r.read()
                if hashlib.sha256(data).hexdigest() != oid:
                    raise OSError("sha256 differs")
                t = lfs_store(oid)
                t.parent.mkdir(parents=True, exist_ok=True)
                t.with_suffix(".part").write_bytes(data)
                os.replace(t.with_suffix(".part"), t)
                break
            except OSError as e:
                print(f"  {rel}: {e} ({attempt + 1}/5)", flush=True)
                time.sleep(30)
        print(f"  LFS {k + 1}/{len(missing)} {size // 1024} KB {rel}", flush=True)

    # here: the refs, then the LFS objects registered for the repo (Gitea serves /media only for its own objects;
    # an upload batch for an object already in the store just records it)
    ensure_repo(name, f"Copy of {url} (synced by server/zdon_git_publish.py sync)")
    env = dict(os.environ, GIT_CONFIG_COUNT="2", GIT_CONFIG_KEY_0="credential.helper", GIT_CONFIG_VALUE_0="",
               GIT_CONFIG_KEY_1="credential.helper",
               GIT_CONFIG_VALUE_1=f"!f() {{ echo username={OWNER}; echo \"password=$ZDON_GIT_TOKEN\"; }}; f",
               ZDON_GIT_TOKEN=token(), GIT_TERMINAL_PROMPT="0")
    run_retry(g + ["push", "--mirror", f"{LOCAL}/{OWNER}/{name}.git"], env=env)
    objs = [{"oid": oid, "size": size} for oid, size in set(pointers.values()) if lfs_store(oid).is_file()]
    uploaded = 0
    for k in range(0, len(objs), 100):
        req = urllib.request.Request(f"{LOCAL}/{OWNER}/{name}.git/info/lfs/objects/batch", method="POST",
                                     data=json.dumps({"operation": "upload", "transfers": ["basic"],
                                                      "objects": objs[k:k + 100]}).encode(),
                                     headers={"Authorization": "Basic " + base64.b64encode(
                                                  f"{OWNER}:{token()}".encode()).decode(),
                                              "Accept": "application/vnd.git-lfs+json",
                                              "Content-Type": "application/vnd.git-lfs+json"})
        with urllib.request.urlopen(req, timeout=300) as r:
            reply = json.loads(r.read())
        for o in reply.get("objects", []):
            up = (o.get("actions") or {}).get("upload")
            if o.get("error") or not up:
                if o.get("error"):
                    print(f"  LFS {o['oid']}: {o['error']}")
                continue
            # this Gitea registers an object only through its upload, even one already in its store
            with open(lfs_store(o["oid"]), "rb") as f:
                href = up["href"].replace(PUBLIC.rstrip("/"), LOCAL, 1)   # Gitea names its public URL: stay local
                put = urllib.request.Request(href, method="PUT", data=f,
                                             headers={**{k: v for k, v in up.get("header", {}).items()
                                                         if k.lower() != "transfer-encoding"},
                                                      "Content-Length": str(o["size"]),
                                                      "Content-Type": "application/octet-stream"})
                urllib.request.urlopen(put, timeout=600).close()
            uploaded += 1
    print(f"{PUBLIC}/{OWNER}/{name}: {branch} = "
          f"{subprocess.run(g + ['rev-parse', branch], capture_output=True).stdout.decode().strip()[:12]}, "
          f"{len(objs)} LFS files ({uploaded} registered now)")


def cmd_mirror(args) -> None:
    """The song list from a mirrored song repo (git.taiko.ac/zdon/<repo>, e.g. ESE), with other mirrored repos'
    files (folders of song lists, dan courses: text only) under a folder of their own."""
    commit, files = tree(args.repo)
    if not args.mirror_urls:
        args.mirror_urls = DEFAULT_MIRRORS.get(args.repo, [])
    stubs, hashes = {}, {}
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "songs"
        extract(args.repo, files, lambda r: r.lower().endswith((".tja",) + TEXT_STUBS), root)
        hashes = {k: v for k, v in chart_hashes(root).items() if k in files}
        for rel in files:
            low = rel.lower()
            if low.endswith(".tja") and rel in hashes:
                stubs[rel] = chart_stub(read_text(root / rel))
            elif low.endswith(".def"):
                stubs[rel] = read_text(root / rel)
        for spec in args.extra:
            repo, _, folder = spec.partition(":")
            folder = folder or repo
            _, extra_files = tree(repo)
            sub = Path(tmp) / "extra" / repo
            extract(repo, extra_files, lambda r: r.lower().endswith(TEXT_STUBS), sub)
            n = 0
            for rel, blob in extra_files.items():
                if rel.lower().endswith(TEXT_STUBS):   # images etc. are left out: the game fetches no such file
                    files[f"{folder}/{rel}"] = blob
                    stubs[f"{folder}/{rel}"] = read_text(sub / rel)
                    n += 1
            print(f"  {repo}: {n} text files under {folder}/ (of {len(extra_files)})")
    if args.repo in DEFAULT_MIRRORS:   # the song list proper, not a folder of text
        for rel, text in ROOT_DEFS.items():
            if rel not in files:
                data = text.encode("utf-8")
                files[rel] = hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()
                stubs[rel] = text
    write_song_manifest({"commit": commit, "repo": f"{PUBLIC}/{OWNER}/{args.repo}", "mirrors": args.mirror_urls,
                         "files": files, "stubs": stubs, "hashes": hashes})


def main(argv=None) -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("skin", help="push published skins to git.taiko.ac/zdon/<name>")
    s.add_argument("names", nargs="+")
    s.set_defaults(func=cmd_skin)
    s = sub.add_parser("songs", help="push a Songs folder to git.taiko.ac/zdon/songs and write the song manifest")
    s.add_argument("folder")
    s.set_defaults(func=cmd_songs)
    s = sub.add_parser("sync", help="copy a repo from another git server (resumable, LFS included) to zdon/<name>")
    s.add_argument("name")
    s.add_argument("url", help="e.g. https://ese.tjadataba.se/ESE/ESE")
    s.add_argument("--step", type=int, default=25, help="commits fetched at a time (default 25)")
    s.set_defaults(func=cmd_sync)
    s = sub.add_parser("mirror", help="write the song manifest from a song repo mirrored on git.taiko.ac (ESE)")
    s.add_argument("repo", help="the song repo under zdon/, e.g. ESE")
    s.add_argument("--extra", action="append", default=[], metavar="REPO[:FOLDER]",
                   help="another mirrored repo's text files (song lists, dan courses) under FOLDER/")
    s.add_argument("--mirror-url", dest="mirror_urls", action="append", default=[], metavar="URL",
                   help="a git server holding the same commit (repeat); the game downloads from all of them at once. "
                        "Default: git.taiko.ac, git2.taiko.ac and the repo's own origin")
    s.set_defaults(func=cmd_mirror)
    a = ap.parse_args(argv)
    a.func(a)


if __name__ == "__main__":
    main()
