#include "onboarding.h"

#include <algorithm>
#include <cctype>
#include <rapidjson/document.h>
#include <spdlog/spdlog.h>
#include <string>
#include <vector>

#include "../libs/file/filesystem.h"
#include "../libs/gfx/text.h"
#include "../libs/global_data.h"
#include "../libs/input/input.h"
#include "../libs/network/online_songs.h"
#include "../libs/network/updater.h"
#include "../libs/network/zdon_update.h"

namespace {
    struct SkinEntry {
        std::string name;
        std::string url;
        std::string parent; // "" for none
        std::string branch = "main";
    };
    // upstream's list, used when no Z-DON server is set (or it can't be reached)
    struct DefaultSkin {
        const char* name;
        const char* url;
        const char* parent;
    };
    constexpr DefaultSkin kDefaultSkins[] = {
        {"PyTaikoGreen", "https://ese.tjadataba.se/Yonokid/PyTaikoGreen", ""},
        {"YataiDON14", "https://ese.tjadataba.se/GanYiZhong/YataiDON14", "PyTaikoGreen"},
        {"YataiDON8", "https://ese.tjadataba.se/GanYiZhong/YataiDON8", "YataiDON14"},
        {"YataiDON12Asia", "https://ese.tjadataba.se/GanYiZhong/YataiDON12Asia", "YataiDON14"},
        {"YataiDONNijiiro", "https://ese.tjadataba.se/Yonokid/YataiDONNijiiro", "PyTaikoGreen"},
        {"YataiDONRed", "https://ese.tjadataba.se/Yonokid/YataiDONRed", "PyTaikoGreen"},
    };

    bool safe_skin_name(const std::string& name) {
        return !name.empty() && name.size() <= 64 && std::ranges::all_of(name, [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-';
        });
    }

    // the parent an installed skin names in its skin_config.json ("" for none), "-" when it isn't installed
    std::string local_skin_parent(const std::string& name) {
        const fs::path cfg = fs::path("Skins") / name / "Graphics" / "skin_config.json";
        std::error_code ec;
        if (!fs::is_regular_file(cfg, ec)) {
            return "-";
        }
        try {
            const rapidjson::Document doc = read_json_file(cfg);
            if (doc.IsObject() && doc.HasMember("screen") && doc["screen"].IsObject() &&
                doc["screen"].HasMember("parent") && doc["screen"]["parent"].IsString()) {
                return doc["screen"]["parent"].GetString();
            }
        } catch (const std::exception& e) {
            spdlog::warn("Onboarding: {}: {}", cfg.string(), e.what());
            return "-";
        }
        return "";
    }

    // Z-DON: the skins the Z-DON server publishes (<server>/skins/index.json), so a player gets every skin,
    // and its later updates, from that server; upstream's list when there is no server or no answer
    std::vector<SkinEntry> load_skins() {
        std::vector<SkinEntry> out;
        if (const std::string base = zdon_update::server_base(); !base.empty()) {
            int status = 0;
            const std::optional<std::string> body = zdon_update::http_get(base + "/skins/index.json", 4000, &status);
            rapidjson::Document doc;
            if (body && !doc.Parse(body->c_str()).HasParseError() && doc.IsArray()) {
                for (const auto& v : doc.GetArray()) {
                    const auto text = [&v](const char* key) -> std::string {
                        return v.IsObject() && v.HasMember(key) && v[key].IsString() ? v[key].GetString() : "";
                    };
                    SkinEntry e{text("name"), text("url"), text("parent"), text("branch")};
                    if (e.branch.empty()) {
                        e.branch = "main";
                    }
                    if (safe_skin_name(e.name) && e.url.starts_with("http") &&
                        (e.parent.empty() || safe_skin_name(e.parent))) {
                        out.push_back(std::move(e));
                    }
                }
            }
            // a skin installed as a standalone copy (the install zip's: its parents nested in it, or none)
            // needs none of the parents the server lists for it
            for (SkinEntry& e : out) {
                const std::string local = local_skin_parent(e.name);
                if (!e.parent.empty() && local != "-" && (local.empty() || local.starts_with(e.name + "/"))) {
                    spdlog::info("Onboarding: {} is installed standalone; its parent {} isn't needed", e.name,
                                 e.parent);
                    e.parent.clear();
                }
            }
            if (!out.empty()) {
                spdlog::info("Onboarding: {} skins from {}", out.size(), base);
                return out;
            }
            spdlog::warn("Onboarding: no skin list from {} (HTTP {})", base, status);
            return out; // a Z-DON install takes its skins from its own server only
        }
        for (const DefaultSkin& d : kDefaultSkins) {
            out.push_back({d.name, d.url, d.parent});
        }
        return out;
    }

    std::vector<SkinEntry>& skins() {
        static std::vector<SkinEntry> list = load_skins();
        return list;
    }

    int skin_total() {
        return static_cast<int>(skins().size());
    }

    // Z-DON: the song list of our own server (the compiled-in one), upstream's when the build has none
    const std::string& song_manifest_url() {
        static const std::string url = [] {
#if defined(NETWORK_URL)
            std::string base = NETWORK_URL;
            while (!base.empty() && base.back() == '/') {
                base.pop_back();
            }
            if (!base.empty()) {
                return base + "/song_manifest";
            }
#endif
            return std::string("https://yataidon-hiroba.tjadataba.se/song_manifest");
        }();
        return url;
    }

    bool has_song_manifest(const Config& cfg) {
        return std::ranges::contains(cfg.paths.song_manifests, song_manifest_url(),
                                     &online_songs::Manifests::value_type::first);
    }

    // true when the root was added
    bool set_song_manifest(Config& cfg, bool on) {
        if (on == has_song_manifest(cfg)) {
            return false;
        }
        const fs::path dir = online_songs::mirror_dir(song_manifest_url());
        if (on) {
            cfg.paths.song_manifests.emplace_back(song_manifest_url(), dir);
            if (!std::ranges::contains(cfg.paths.tja_path, dir)) {
                cfg.paths.tja_path.push_back(dir);
            }
        } else {
            std::erase_if(cfg.paths.song_manifests, [](const auto& m) { return m.first == song_manifest_url(); });
            // the folder stays listed: it is Songs, which holds the player's own songs too
        }
        return on;
    }

    struct LanguageEntry {
        const char* code;
        const char* label;
    };
    constexpr LanguageEntry kLanguages[] = {{"en", "English"}, {"ja", "日本語"}, {"zh", "中文"}, {"ko", "한국어"}};

    int index_of(const std::string& name) {
        for (int i = 0; i < skin_total(); i++) {
            if (name == skins()[i].name) {
                return i;
            }
        }
        return -1;
    }

    int parent_of(int skin) {
        return index_of(skins()[skin].parent);
    }

    bool has_ancestor(int skin, int ancestor) {
        for (int p = parent_of(skin); p >= 0; p = parent_of(p)) {
            if (p == ancestor) {
                return true;
            }
        }
        return false;
    }
} // namespace

int OnboardingScreen::skin_count() const {
    return skin_total();
}

int OnboardingScreen::required_by(int skin) const {
    for (int i = 0; i < skin_total(); i++) {
        if (selected[i] && has_ancestor(i, skin)) {
            return i;
        }
    }
    return -1;
}

void OnboardingScreen::on_screen_start() {
    // no Screen::on_screen_start(): there are no textures/sounds for this screen
    list_skins();
    online = global_data.config->network.online_play;
    online_songs = has_song_manifest(*global_data.config);
    language = global_data.config->general.language;
    row = 0;
    downloading = download_started = false;
    skinless_start = global_data.skinless;
    // no skin means no drum on screen, so phones pick rows by tapping them instead
    screen_init = true;
}

void OnboardingScreen::list_skins() {
    selected.assign(skin_total(), false);
    installed.assign(skin_total(), false);
    for (int i = 0; i < skin_total(); i++) {
        installed[i] = fs::exists(fs::path("Skins") / skins()[i].name / "Graphics");
    }
    const int current = index_of(global_data.config->paths.skin.string());
    if (current >= 0) {
        toggle_skin(current);
    }
    error.clear();
    if (skin_total() == 0) {
        error = "Cannot reach the server. Check your connection, then press Continue to try again.";
    }
}

void OnboardingScreen::toggle_skin(int skin) {
    error.clear();
    if (selected[skin]) {
        const int child = required_by(skin);
        if (child >= 0) {
            error = std::string(skins()[skin].name) + " is required by " + skins()[child].name;
            return;
        }
        selected[skin] = false;
        return;
    }
    for (int s = skin; s >= 0; s = parent_of(s)) {
        selected[s] = true;
    }
}

void OnboardingScreen::cycle_language() {
    size_t i = 0;
    while (i < std::size(kLanguages) && language != kLanguages[i].code) {
        i++;
    }
    language = kLanguages[(i + 1) % std::size(kLanguages)].code; // unknown code starts at the first entry
}

void OnboardingScreen::begin_download() {
    error.clear();
    if (skin_total() == 0) { // the list did not come at the start: ask again
        skins() = load_skins();
        list_skins();
        return;
    }
    if (std::ranges::none_of(selected, [](bool b) { return b; })) {
        error = "Select at least one skin";
        return;
    }
    if (!Updater::available()) {
        for (int i = 0; i < skin_total(); ++i) {
            if (selected[i] && !installed[i]) {
                error = "Install selected skins in " + fs::absolute("Skins").string() + " first";
                return;
            }
        }
    }
    downloading = true;
    download_started = false;
}

// Every selected skin is on disk: apply the choices and load the skin. False (with `error` set)
// if the skin would not load, so the player is never left without one.
bool OnboardingScreen::apply() {
    Config& cfg = *global_data.config;
    const std::string before = cfg.paths.skin.string();
    const bool before_online = cfg.network.online_play;
    const std::string before_language = cfg.general.language;
    const bool before_auto = cfg.general.zdon_language_auto;
    const std::string before_choice = cfg.general.zdon_language_choice;

    // active skin: the one already configured if it is a leaf, else the first leaf
    auto usable = [&](int i) {
        return selected[i] && required_by(i) < 0 && fs::exists(fs::path("Skins") / skins()[i].name / "Graphics");
    };
    int active = -1;
    for (int i = 0; i < skin_total() && active < 0; i++) {
        if (usable(i)) {
            active = i;
        }
    }
    const int current = index_of(before);
    if (current >= 0 && usable(current)) {
        active = current;
    }
    cfg.network.online_play = online;
    cfg.general.language = language;
    if (language != before_language) { // picked here: the next start keeps it instead of the system's
        cfg.general.zdon_language_auto = false;
        cfg.general.zdon_language_choice = language;
    }
    cfg.network.zdon_manifest_offered = true; // asked on this screen, whatever the answer
    songs_added = set_song_manifest(cfg, online && online_songs);
    if (active >= 0) {
        cfg.paths.skin = skins()[active].name;
    }

    if (global_data.skinless || cfg.paths.skin.string() != before || language != before_language) {
        drop_other_screens_for_skin_reload();
        try {
            load_skin();
        } catch (const std::exception& e) {
            spdlog::error("Onboarding: skin {} failed to load: {}", cfg.paths.skin.string(), e.what());
            cfg.paths.skin = before;
            cfg.network.online_play = before_online;
            cfg.general.language = before_language;
            cfg.general.zdon_language_auto = before_auto;
            cfg.general.zdon_language_choice = before_choice;
            error = "Could not load the skin. Try again.";
            return false;
        }
        reload_skin_screens();
    }
    global_data.skinless = false;
    global_data.needs_onboarding = false;
    save_config(cfg);
    return true;
}

void OnboardingScreen::handle_tap(Vec2 tap) {
    const float y = touch_to_world(tap).y * 720.0f / tex.screen_height; // draw()'s coordinates

    if (y >= 165 && y < 165 + skin_total() * 42) {
        row = static_cast<int>((y - 165) / 42);
        toggle_skin(row);
    } else if (y >= 415 && y < 460) {
        row = language_row();
        toggle_row(row);
    } else if (y >= 460 && y < 505) {
        row = online_row();
        toggle_row(row);
    } else if (y >= 505 && y < 550 && online) {
        row = songs_row();
        toggle_row(row);
    } else if (y >= 550 && y < 600) {
        row = continue_row();
        begin_download();
    }
}

void OnboardingScreen::toggle_row(int r) {
    if (r < skin_total()) {
        toggle_skin(r);
    } else if (r == language_row()) {
        cycle_language();
    } else if (r == online_row()) {
        online = !online;
    } else if (r == songs_row()) {
        online_songs = !online_songs;
    }
}

Screens OnboardingScreen::on_screen_end(Screens next_screen) {
    return Screen::on_screen_end(next_screen);
}

std::optional<Screens> OnboardingScreen::update() {
    if (auto result = Screen::update()) {
        return result;
    }
    if (!screen_init) {
        return std::nullopt;
    }

    if (downloading) { // no way out until the download is done
        if (!download_started) {
            // an updater pass from the loading screen may still be running
            if (skin_updater.in_progress()) {
                return std::nullopt;
            }
            std::vector<Updater::Request> requests;
            for (int i = 0; i < skin_total(); i++) {
                if (selected[i] && !installed[i]) {
                    requests.push_back({skins()[i].name, skins()[i].url, skins()[i].branch});
                }
            }
            skin_updater.download(std::move(requests));
            download_started = true;
            return std::nullopt;
        }
        const Updater::Status st = skin_updater.snapshot();
        if (st.running) {
            return std::nullopt;
        }
        downloading = false;
        if (!st.failed.empty()) {
            error = "Download failed: " + st.failed.front() + (st.failed.size() > 1 ? " and more" : "") +
                    ". Check your connection and try again.";
            return std::nullopt;
        }
        if (!apply()) {
            return std::nullopt;
        }
        // started without a skin the loading screen has not run yet; a new song root needs it again
        return on_screen_end(skinless_start || songs_added ? Screens::LOADING : Screens::ZDON_LOGIN);
    }

    if (const auto tap = take_touch_tap()) {
        handle_tap(*tap);
        return std::nullopt;
    }

    // Up/Down (arrows or D-pad) move between rows; the drum-only scheme below still works
    const int rows = continue_row() + 1;
    if (key_pressed(SDL_SCANCODE_UP) || check_key_pressed(10000 + 1)) {
        row = (row + rows - 1) % rows;
        return std::nullopt;
    }
    if (key_pressed(SDL_SCANCODE_DOWN) || check_key_pressed(10000 + 3)) {
        row = (row + 1) % rows;
        return std::nullopt;
    }
    if (global_data.config->keys.gamepad_menu_layout) {
        if (check_key_pressed(global_data.config->keys.back_key)) {
            if (!skinless_start) {
                return on_screen_end(Screens::TITLE);
            }
        } else if (menu_confirm_pressed()) {
            if (row == continue_row()) {
                begin_download();
            } else {
                toggle_row(row);
            }
        }
        return std::nullopt;
    }
    // drum-only: don moves down (starts the download on Continue), kat toggles the current row
    if (menu_confirm_pressed()) {
        if (row == continue_row()) {
            begin_download();
        } else {
            row++;
        }
    } else if (menu_left_pressed() || menu_right_pressed()) {
        if (row == continue_row()) {
            row = 0; // kat on Continue: back to the top
        } else {
            toggle_row(row);
        }
    }
    return std::nullopt;
}

void OnboardingScreen::draw_line(const std::string& text, float y, int size, Color color) {
    Font font = font_manager.get_font(text, size);
    Vec2 dim = measure_text_ex(font, text.c_str(), static_cast<float>(size), 1.0f);
    draw_text_ex(font, text.c_str(), Vec2{(tex.screen_width - dim.x) / 2.0f, y}, static_cast<float>(size), 1.0f, color);
}

void OnboardingScreen::draw() {
    draw_rectangle(0, 0, tex.screen_width, tex.screen_height, Color(30, 30, 30, 255));
    const float s = tex.screen_height / 720.0f;
    draw_line("Welcome to YataiDON", 50 * s, static_cast<int>(52 * s), Color::WHITE);

    if (downloading) {
        const Updater::Status st = skin_updater.snapshot();
        if (!download_started) {
            draw_line("Waiting for the skin updater...", 300 * s, static_cast<int>(34 * s), Color::LIGHTGRAY);
        } else {
            draw_line("Downloading " + (st.current_skin.empty() ? std::string("skins") : st.current_skin) + "...",
                      280 * s, static_cast<int>(34 * s), Color::YELLOW);
            draw_line(st.current_file, 340 * s, static_cast<int>(22 * s), Color::GRAY);
            draw_line(std::to_string(st.files_updated) + " files downloaded", 380 * s, static_cast<int>(22 * s),
                      Color::GRAY);
        }
        draw_line("Please wait", 600 * s, static_cast<int>(22 * s), Color::GRAY);
        return;
    }

    draw_line("Pick your skins", 125 * s, static_cast<int>(26 * s), Color::GRAY);
    for (int i = 0; i < skin_total(); i++) {
        std::string line = std::string(selected[i] ? "[x] " : "[ ] ") + skins()[i].name;
        if (installed[i]) {
            line += "  (installed)";
        }
        const int child = selected[i] ? required_by(i) : -1;
        if (child >= 0) {
            line += "  (needed by " + std::string(skins()[child].name) + ")";
        }
        Color c = i == row ? Color::YELLOW : (selected[i] ? Color::WHITE : Color::LIGHTGRAY);
        draw_line(line, (165 + i * 42) * s, static_cast<int>(28 * s), c);
    }
    const auto* lang = std::ranges::find(kLanguages, language, &LanguageEntry::code);
    draw_line(std::string("Language: ") + (lang != std::end(kLanguages) ? lang->label : language.c_str()), 420 * s,
              static_cast<int>(30 * s), row == language_row() ? Color::YELLOW : Color::LIGHTGRAY);
    draw_line(std::string("Online mode: ") + (online ? "ON" : "OFF"), 465 * s, static_cast<int>(30 * s),
              row == online_row() ? Color::YELLOW : Color::LIGHTGRAY);
    if (online) {
        draw_line(std::string("Fetch songs online: ") + (online_songs ? "ON" : "OFF"), 510 * s,
                  static_cast<int>(30 * s), row == songs_row() ? Color::YELLOW : Color::LIGHTGRAY);
    }
    draw_line("Continue", 560 * s, static_cast<int>(32 * s), row == continue_row() ? Color::YELLOW : Color::LIGHTGRAY);
    if (!error.empty()) {
        draw_line(error, 612 * s, static_cast<int>(22 * s), Color::RED);
    }
    const char* hint = global_data.config->general.touch_input ? "Tap a skin to select it, then tap Continue"
                       : global_data.config->keys.gamepad_menu_layout
                           ? "D-pad: move    Confirm: toggle / continue"
                           : "Don: next / continue    Ka: toggle    Up/Down: move";
    draw_line(hint, 650 * s, static_cast<int>(20 * s), Color::GRAY);
}
