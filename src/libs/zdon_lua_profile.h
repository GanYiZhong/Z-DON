#pragma once

#include <chrono>
#include <cstddef>
#include <string_view>

struct lua_State;

// Z-DON dev hook: ZDON_LUA_PROFILE=1 samples the skin's Lua (every 1000 VM instructions: the running line) and counts
// calls into C functions (engine bindings) by name; every 10 s it logs the top lines, the top C functions and the
// calls per second. ZDON_LUA_PROFILE=2 leaves the VM alone (no hook, so times are real) and logs, per script method
// the engine calls ("Nameplate:draw"), the time, the calls, the slowest call and the bytes allocated, plus the number
// of garbage collections. With ZDON_FRAME_SPIKE_MS every call slower than that is logged as well.
// ZDON_LUA_PROFILE_S=<s> changes the 10 s; the rest is logged when the scripts shut down.
// Off (nothing installed) unless the variable is set.
namespace zdon_lua_profile {
    void install(lua_State* L);
    void shutdown(lua_State* L); // before the state closes: logs what is left

    extern bool timing; // ZDON_LUA_PROFILE=2 and a state is running
    void add_call(std::string_view context, double ms, size_t bytes);
    size_t allocated();

    // Times one call into a script
    class Scope {
        std::string_view context;
        std::chrono::steady_clock::time_point start;
        size_t bytes = 0;

    public:
        explicit Scope(std::string_view context) : context(context) {
            if (timing) {
                bytes = allocated();
                start = std::chrono::steady_clock::now();
            }
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        ~Scope() {
            if (timing) {
                const auto d = std::chrono::steady_clock::now() - start;
                add_call(context, std::chrono::duration<double, std::milli>(d).count(), allocated() - bytes);
            }
        }
    };
} // namespace zdon_lua_profile
