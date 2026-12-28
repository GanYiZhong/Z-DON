#include "lua_ahead.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sol/sol.hpp>
#include <spdlog/spdlog.h>
#include <system_error>
#include <thread>
#include <unordered_map>

#include "../zdon_os.h"

namespace fs = std::filesystem;

namespace {
    struct Chunk {
        std::string code;     // lua_dump, with its debug names
        size_t source_at = 0; // where the chunk name ("@path") stands in it
        fs::file_time_type written;
    };

    std::mutex chunks_mutex;
    std::unordered_map<std::string, Chunk> chunks;       // by path, with '/' throughout
    std::vector<std::string> folders;                    // as start() got them
    std::unordered_map<std::string, std::string> listed; // every script in them, by path in small letters
    bool all_listed = false;                             // both under chunks_mutex
    std::thread worker;
    std::atomic<bool> stopping{false};

    std::string slashed(std::string path) {
        std::ranges::replace(path, '\\', '/');
        return path;
    }

    std::string small_letters(std::string path) {
        std::ranges::transform(path, path.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; });
        return path;
    }

    void list_all(const std::vector<std::string>& dirs) {
        std::unordered_map<std::string, std::string> found;
        for (const std::string& dir : dirs) {
            std::error_code ec;
            for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code link_ec;
                if (stopping || it->is_symlink(link_ec)) {
                    return; // what a link leads to is not listed
                }
                if (it->path().extension() == ".lua") {
                    std::string path = slashed(it->path().string());
                    found.emplace(small_letters(path), path);
                }
            }
            if (ec) {
                return;
            }
        }
        const std::scoped_lock lock(chunks_mutex);
        listed = std::move(found);
        all_listed = true;
    }

    int append(lua_State*, const void* data, size_t size, void* out) {
        static_cast<std::string*>(out)->append(static_cast<const char*>(data), size);
        return 0;
    }

    // Collab stages and exported movies: most of a skin's script bytes, and a song uses one of them
    bool stage_data(const fs::directory_entry& entry, const std::string& path) {
        constexpr uintmax_t kLarge = 1u << 20;
        std::error_code ec;
        return path.contains("/bg_collabs/") || path.contains("/bg_data/") || entry.file_size(ec) > kLarge || ec;
    }

    void compile_all(const std::vector<std::string>& dirs) {
        zdon_os::job_priority_background(true);
        list_all(dirs);
        const std::unique_ptr<lua_State, decltype(&lua_close)> lua(luaL_newstate(), lua_close);
        if (!lua) {
            return;
        }
        const auto compile = [&](const std::string& dir, bool stages) {
            std::error_code ec;
            for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                if (stopping) {
                    return;
                }
                const std::string path = slashed(it->path().string());
                if (it->path().extension() != ".lua" || stage_data(*it, path) != stages) {
                    continue;
                }
                std::error_code time_ec;
                Chunk chunk{.code = {}, .source_at = 0, .written = it->last_write_time(time_ec)};
                if (!time_ec && luaL_loadfile(lua.get(), path.c_str()) == LUA_OK &&
                    lua_dump(lua.get(), append, &chunk.code, 0) == 0) {
                    chunk.source_at = chunk.code.find("@" + path);
                    if (chunk.source_at != std::string::npos) {
                        const std::scoped_lock lock(chunks_mutex);
                        chunks.insert_or_assign(path, std::move(chunk));
                    }
                }
                lua_settop(lua.get(), 0);
            }
        };
        for (const std::string& dir : dirs) {
            compile(dir, false);
        }
        // The stages' after everything else: about 17 MB for Nijiiro, not on phones. A song's took up to 20 ms to
        // compile for each of its movies (b_014), 1 ms from here.
        if (zdon_os::mobile_cap_mb(1, 0) > 0) {
            for (const std::string& dir : dirs) {
                compile(dir, true);
            }
        }
        const std::scoped_lock lock(chunks_mutex);
        spdlog::debug("{} scripts compiled ahead", chunks.size());
    }
} // namespace

void lua_ahead::start([[maybe_unused]] const std::vector<std::string>& script_dirs) {
    stop();
    folders = script_dirs;
#ifndef __EMSCRIPTEN__
    worker = std::thread(compile_all, script_dirs);
#endif
}

void lua_ahead::stop() {
    stopping = true;
    if (worker.joinable()) {
        worker.join();
    }
    stopping = false;
    chunks.clear();
    listed.clear();
    all_listed = false;
}

std::string lua_ahead::find_module(const std::string& name, size_t first) {
    std::string file = name; // searchpath: every dot is a folder
    for (size_t at = 0; (at = file.find('.', at)) != std::string::npos; at += std::strlen(LUA_DIRSEP)) {
        file.replace(at, 1, LUA_DIRSEP);
    }
    const std::scoped_lock lock(chunks_mutex);
    if (!all_listed) {
        return {};
    }
    for (size_t i = first; i < folders.size(); ++i) {
        for (const char* end : {".lua", "/init.lua"}) {
            std::string path = folders[i];
            path.append("/").append(file).append(end);
            const std::string key = slashed(path);
            if (const auto it = listed.find(small_letters(key)); it != listed.end()) {
                return it->second == key ? path : std::string();
            }
        }
    }
    return {};
}

bool lua_ahead::push_chunk(lua_State* lua, const std::string& path) {
    Chunk chunk;
    {
        const std::scoped_lock lock(chunks_mutex);
        auto node = chunks.extract(slashed(path));
        if (!node) {
            return false;
        }
        chunk = std::move(node.mapped());
    }
    std::error_code ec;
    if (fs::last_write_time(path, ec) != chunk.written || ec) {
        return false;
    }
    // the name the caller uses, slashes included: the skins' require looks at it
    chunk.code.replace(chunk.source_at + 1, path.size(), path);
    if (luaL_loadbufferx(lua, chunk.code.data(), chunk.code.size(), path.c_str(), "b") != LUA_OK) {
        lua_pop(lua, 1);
        return false;
    }
    return true;
}
