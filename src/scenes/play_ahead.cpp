#include "play_ahead.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <regex>
#include <spdlog/spdlog.h>
#include <string>
#include <vector>

#include "../libs/audio/audio.h"
#include "../libs/file/filesystem.h"
#include "../libs/file/scores.h"
#include "../libs/file/script.h"
#include "../libs/fixed_step.h"
#include "../libs/global_data.h"
#include "../libs/jobs.h"
#include "../libs/spare_thread.h"

namespace fs = std::filesystem;

namespace {
    struct HitSound {
        fs::path path; // empty: neiro -1 (muon), nothing plays
        const char* name;
    };

    std::vector<HitSound> hit_sounds() {
        std::vector<HitSound> sounds;
        const auto add = [&](PlayerNum player, const char* don, const char* kat) {
            const int neiro = scores_manager.get_player_data(get_player_id(player)).value_or(PlayerData{}).neiro_index;
            for (const auto& [file, name] : {std::pair{"don.ogg", don}, std::pair{"ka.ogg", kat}}) {
                sounds.push_back({neiro < 0
                                      ? fs::path()
                                      : resolve_skin_path(fs::path("Sounds/hit_sounds") / std::to_string(neiro) / file),
                                  name});
            }
        };
        add(PlayerNum::P1, "hitsound_don_1p", "hitsound_kat_1p");
        add(PlayerNum::P2, "hitsound_don_2p", "hitsound_kat_2p");
        return sounds;
    }

    // Resident across screens: a later load with the same neiros reuses them undecoded. Returns how many it reused.
    // The decodes run at once (audio.load_sound is thread-safe; the song loads the same way).
    int load_hit_sounds(const std::vector<HitSound>& sounds, jobs::Priority priority) {
        std::atomic<int> reused{0};
        jobs::parallel_for(sounds.size(), priority, [&](size_t i) {
            const HitSound& s = sounds[i];
            if (!s.path.empty()) {
                bool r = false;
                audio.load_resident_sound(s.path, s.name, &r);
                reused += r ? 1 : 0;
            } else if (audio.has_sound(s.name)) {
                audio.unload_sound(s.name);
            }
        });
        return reused;
    }

    std::future<void> sounds_ahead;

    // The effects a song shows later on (arcs, roll and combo popups, the endings): read from disk on their first use,
    // they held up the frame of the first hit. Each script runs once per skin load, as LuaScript::load would run it.
    constexpr const char* kPlayScripts[] = {"note_arc", "drumroll_counter", "kusudama_counter", "combo_announce",
                                            "papamama", "clear_animation",  "fail_animation",   "fc_animation"};

    bool run_play_script(const char* name) {
        if (script_manager.script_executed(name) || !script_manager.has_lua_script(name)) {
            return false;
        }
        if (script_manager.run_script(name).valid()) {
            script_manager.mark_script_executed(name);
        } // else reported by LuaScript::load when the effect is first wanted
        return true;
    }

    std::deque<std::string> modules; // what background.lua requires first of all, still to be run
    size_t next_script = std::size(kPlayScripts);

    void list_background_modules() {
        modules.clear();
        if (!script_manager.lua || (*script_manager.lua)["Background"].valid() ||
            !script_manager.has_lua_script("background")) {
            return; // the script ran already: so did its modules
        }
        std::ifstream file(script_manager.get_lua_script_path("background"));
        static const std::regex require(R"re(^local\s+\w+\s*=\s*require\(["']([^"']+)["']\))re");
        std::smatch m;
        for (std::string line; std::getline(file, line);) {
            if (line.starts_with("local") && std::regex_search(line, m, require)) {
                modules.push_back(m[1]);
            }
        }
    }
} // namespace

void play_ahead::start() {
    if (fixed_step::on()) {
        return;
    }
    next_script = 0;
    list_background_modules();
    if (sounds_ahead.valid()) {
        sounds_ahead.wait();
    }
    sounds_ahead =
        spare_thread::async([sounds = hit_sounds()] { load_hit_sounds(sounds, jobs::Priority::Background); });
}

void play_ahead::step() {
    if (!script_manager.lua) {
        return;
    }
    while (next_script < std::size(kPlayScripts)) {
        if (run_play_script(kPlayScripts[next_script++])) {
            return;
        }
    }
    if (modules.empty()) {
        return;
    }
    const std::string name = std::move(modules.front());
    modules.pop_front();
    const sol::protected_function require = (*script_manager.lua)["require"];
    if (auto result = require(name); !result.valid()) {
        modules.clear(); // background.lua itself reports it
    }
}

void play_ahead::finish() {
    if (sounds_ahead.valid()) {
        sounds_ahead.get();
    }
    const std::vector<HitSound> sounds = hit_sounds();
    const int reused = load_hit_sounds(sounds, jobs::Priority::Critical);
    spdlog::info("Loaded ogg hit sounds for 1P and 2P ({} of {} resident, not decoded again)", reused, sounds.size());

    modules.clear();
    next_script = std::size(kPlayScripts);
    if (!script_manager.lua) {
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    if (const auto ran = std::ranges::count_if(kPlayScripts, run_play_script); ran > 0) {
        spdlog::info("{} play scripts run ahead in {:.1f} ms", ran,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
}
