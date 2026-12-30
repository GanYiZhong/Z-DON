#pragma once

// Z-DON: what the play screen needs whatever the song is, prepared while the players still choose a course: the skin's
// play scripts one a frame, the hit sounds on another thread. All of it stood in the one frame that opens the first
// song (about 10 ms). Without a course board before it (a replay, a dan course) finish() does everything at once.
namespace play_ahead {
    // a song was chosen
    void start();
    // each frame: runs one script, until none is left
    void step();
    // the play screen opens: whatever is left, and the hit sounds of the players as they are now
    void finish();
} // namespace play_ahead
