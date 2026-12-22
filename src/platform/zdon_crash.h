#pragma once

// Z-DON: what a crash or a freeze leaves in latest.log. The crash handler wrote to the console only, so a player's
// log just stopped; a freeze left nothing at all.
namespace zdon_crash {
#ifdef _WIN32
    // gets the logger's buffered lines into latest.log first (waits half a second at most)
    void flush_log();
    // appends to latest.log (and the console) without allocating or taking the logger's lock
    void write(const char* text);
    // the stack of a CONTEXT, one "module+0xoffset" per line (the exe is linked at 0x140000000)
    void write_stack(const void* context);
    // The main thread calls beat() every frame; when it stops for several seconds a watcher logs its stack, once
    // per freeze. `what` (a string literal) names what is going on.
    void start_watch();
    void beat(const char* what);
    void stop_watch();
#else
    inline void start_watch() {}
    inline void beat(const char*) {}
    inline void stop_watch() {}
#endif
} // namespace zdon_crash
