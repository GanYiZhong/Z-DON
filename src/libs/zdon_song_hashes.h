#pragma once

// Z-DON: `YataiDON --song-hashes <songs folder> <out.json>` (no window): every .tja under the folder with its five
// course hashes, computed exactly as the loading screen does, as {"<path relative to the folder>": [5 hashes]}.
// server/zdon_git_publish.py puts them in the song manifest (online songs: a stub chart has no notes to hash).
namespace zdon_song_hashes {

    // -1 when the arguments are not --song-hashes; else the process exit code (0 = written)
    int run(int argc, char* argv[]);

} // namespace zdon_song_hashes
