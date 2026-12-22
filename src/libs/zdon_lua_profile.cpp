#include "zdon_lua_profile.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <format>
#include <functional>
#include <map>
#include <spdlog/spdlog.h>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

extern "C" {
#include <lua.h>
}

namespace zdon_lua_profile {
    namespace {
        std::unordered_map<std::string, long> lines;   // "source:line" of the running Lua code, per sample
        std::unordered_map<std::string, long> c_calls; // C function name -> calls
        std::unordered_map<std::string, long> l_calls; // Lua function "source:linedefined" -> calls
        long samples = 0;
        auto since = std::chrono::steady_clock::now();

        template<class M>
        std::string top(const M& m, size_t n, double scale, const char* unit) {
            std::vector<std::pair<std::string, long>> v(m.begin(), m.end());
            std::ranges::sort(v, [](const auto& a, const auto& b) { return a.second > b.second; });
            std::string out;
            for (size_t i = 0; i < v.size() && i < n; ++i) {
                out += std::format("\n    {:9.1f} {}  {}", static_cast<double>(v[i].second) * scale, unit, v[i].first);
            }
            return out;
        }

        double period_s() {
            static const double s = [] {
                const char* v = std::getenv("ZDON_LUA_PROFILE_S");
                const double p = v ? std::atof(v) : 0.0;
                return p > 0 ? p : 10.0;
            }();
            return s;
        }

        void dump_if_due(lua_State* L, bool now_due = false) {
            const auto now = std::chrono::steady_clock::now();
            const double s = std::chrono::duration<double>(now - since).count();
            if (s < period_s() && !now_due) {
                return;
            }
            long cc = 0;
            for (const auto& [k, v] : c_calls) {
                cc += v;
            }
            long lc = 0;
            for (const auto& [k, v] : l_calls) {
                lc += v;
            }
            spdlog::info("[luaprof] {:.1f} s: {} samples, {:.0f} C calls/s, {:.0f} Lua calls/s, Lua heap {} KB\n  "
                         "lines (samples):{}\n"
                         "  C functions (calls/s):{}\n  Lua functions (calls/s):{}",
                         s, samples, cc / s, lc / s, lua_gc(L, LUA_GCCOUNT, 0), top(lines, 25, 1.0, "smp"),
                         top(c_calls, 25, 1.0 / s, "/s"), top(l_calls, 25, 1.0 / s, "/s"));
            lines.clear();
            c_calls.clear();
            l_calls.clear();
            samples = 0;
            since = now;
        }

        // ZDON_LUA_PROFILE=2
        struct CallStats {
            double ms = 0, worst = 0;
            long calls = 0;
            size_t bytes = 0;
        };
        std::map<std::string, CallStats, std::less<>> timed;
        lua_State* timed_state = nullptr;
        lua_Alloc inner_alloc = nullptr;
        size_t alloc_bytes = 0;
        size_t alloc_reported = 0;
        long collections = 0;

        void* counting_alloc(void* ud, void* ptr, size_t osize, size_t nsize) {
            const size_t old = ptr ? osize : 0; // for a new block osize is the kind of object
            if (nsize > old) {
                alloc_bytes += nsize - old;
            }
            return inner_alloc(ud, ptr, osize, nsize);
        }

        // An unreachable table with a finalizer that leaves another one behind: one call per collection
        int count_collection(lua_State* L);
        void push_collection_probe(lua_State* L) {
            lua_newtable(L);
            lua_newtable(L);
            lua_pushcfunction(L, count_collection);
            lua_setfield(L, -2, "__gc");
            lua_setmetatable(L, -2);
            lua_pop(L, 1);
        }
        int count_collection(lua_State* L) {
            if (timed_state) { // lua_close runs the finalizers too
                ++collections;
                push_collection_probe(L);
            }
            return 0;
        }

        void dump_timed() {
            const auto now = std::chrono::steady_clock::now();
            const double s = std::chrono::duration<double>(now - since).count();
            std::vector<std::pair<std::string, CallStats>> v(timed.begin(), timed.end());
            std::ranges::sort(v, [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
            double total = 0;
            for (const auto& [k, c] : v) {
                total += c.ms;
            }
            std::string out;
            for (size_t i = 0; i < v.size() && i < 25; ++i) {
                const CallStats& c = v[i].second;
                out += std::format("\n    {:9.2f} ms {:7d} calls {:8.2f} us/call worst {:7.3f} ms {:7.0f} B/call  {}",
                                   c.ms, c.calls, 1000.0 * c.ms / c.calls, c.worst,
                                   static_cast<double>(c.bytes) / c.calls, v[i].first);
            }
            spdlog::info("[luatime] {:.1f} s: {:.1f} ms in timed calls, {} KB allocated, {} collections, heap {} KB{}",
                         s, total, (alloc_bytes - alloc_reported) / 1024, collections,
                         lua_gc(timed_state, LUA_GCCOUNT, 0), out);
            timed.clear();
            alloc_reported = alloc_bytes;
            collections = 0;
            since = now;
        }

        void hook(lua_State* L, lua_Debug* ar) {
            if (ar->event == LUA_HOOKCOUNT) {
                lua_Debug d;
                if (lua_getstack(L, 0, &d) && lua_getinfo(L, "Sl", &d)) {
                    ++lines[std::string(d.short_src) + ":" + std::to_string(d.currentline)];
                    ++samples;
                }
                dump_if_due(L);
                return;
            }
            if (ar->event == LUA_HOOKCALL || ar->event == LUA_HOOKTAILCALL) {
                if (!lua_getinfo(L, "Sn", ar)) {
                    return;
                }
                if (ar->what && ar->what[0] == 'C') {
                    ++c_calls[ar->name ? ar->name : "?"];
                } else {
                    ++l_calls[std::string(ar->short_src) + ":" + std::to_string(ar->linedefined) + " " +
                              (ar->name ? ar->name : "?")];
                }
            }
        }
    } // namespace

    bool timing = false;

    size_t allocated() {
        return alloc_bytes;
    }

    void add_call(std::string_view context, double ms, size_t bytes) {
        auto it = timed.find(context);
        if (it == timed.end()) {
            it = timed.try_emplace(std::string(context)).first;
        }
        CallStats& c = it->second;
        c.ms += ms;
        c.worst = std::max(c.worst, ms);
        c.bytes += bytes;
        ++c.calls;
        static const double slow_ms = [] {
            const char* v = std::getenv("ZDON_FRAME_SPIKE_MS");
            const double p = v ? std::atof(v) : 0.0;
            return p > 0 ? p : 1e9;
        }();
        if (ms > slow_ms) {
            spdlog::info("[luatime] {} took {:.2f} ms ({} KB allocated)", context, ms, bytes / 1024);
        }
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count() >= period_s()) {
            dump_timed();
        }
    }

    void shutdown(lua_State* L) {
        if (timing) {
            dump_timed();
            timing = false;
            timed_state = nullptr;
            void* ud = nullptr;
            if (lua_getallocf(L, &ud) == counting_alloc) {
                lua_setallocf(L, inner_alloc, ud);
            }
        } else if (lua_gethook(L) == hook) {
            dump_if_due(L, true);
        }
    }

    void install(lua_State* L) {
        const char* v = std::getenv("ZDON_LUA_PROFILE");
        if (!v || *v == '\0' || *v == '0') {
            return;
        }
        since = std::chrono::steady_clock::now();
        if (*v == '2') {
            void* ud = nullptr;
            inner_alloc = lua_getallocf(L, &ud);
            lua_setallocf(L, counting_alloc, ud);
            timed_state = L;
            timing = true;
            push_collection_probe(L);
            spdlog::info("[luatime] timing the engine's calls into Lua");
            return;
        }
        lua_sethook(L, hook, LUA_MASKCALL | LUA_MASKCOUNT, 1000);
        spdlog::info("[luaprof] Lua profiling on (every 1000 instructions, all calls)");
    }
} // namespace zdon_lua_profile
