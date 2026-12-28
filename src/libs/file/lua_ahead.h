#pragma once

#include <sol/forward.hpp>
#include <string>
#include <vector>

// Z-DON: the skin's scripts compiled ahead on a background thread, kept in memory until they are asked for. A script
// used to be read and compiled at its first use: 25 ms of every run's first song for the background's, 44 ms more for
// the play effects', with the song's curtain standing still.
namespace lua_ahead {
    // Script folders, nearest skin first (paths as ScriptManager writes them). Replaces what an earlier call left.
    void start(const std::vector<std::string>& script_dirs);
    void stop();
    // What package.searchpath finds in the script folders from the `first`-th on (0 = the skin's own), without opening
    // the files it tries; "" when only searchpath can tell (not listed yet, not there, or other capitals).
    std::string find_module(const std::string& name, size_t first);
    // The compiled chunk of `path` pushed as a function (true), or nothing pushed (false: not compiled yet, changed
    // since, or it does not compile): the caller then loads the file itself. A chunk is handed out once.
    bool push_chunk(lua_State* lua, const std::string& path);
} // namespace lua_ahead
