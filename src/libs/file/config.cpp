#include "config.h"

#include <algorithm>
#include <cctype>
#include <spdlog/spdlog.h>
#include <string_view>

#include "../../platform/platform.h"
#include "../gfx.h"
#include "../gfx/sdl_compat.h"
#include "../global_data.h"
#include "config_fields.h"

// Key codes are SDL_Scancode values. Letters and digits are handled separately in both directions.
static const std::vector<std::pair<std::string_view, int>> key_names = {{"space", SDL_SCANCODE_SPACE},
                                                                        {"escape", SDL_SCANCODE_ESCAPE},
                                                                        {"enter", SDL_SCANCODE_RETURN},
                                                                        {"tab", SDL_SCANCODE_TAB},
                                                                        {"backspace", SDL_SCANCODE_BACKSPACE},
                                                                        {"insert", SDL_SCANCODE_INSERT},
                                                                        {"delete", SDL_SCANCODE_DELETE},
                                                                        {"right", SDL_SCANCODE_RIGHT},
                                                                        {"left", SDL_SCANCODE_LEFT},
                                                                        {"down", SDL_SCANCODE_DOWN},
                                                                        {"up", SDL_SCANCODE_UP},
                                                                        {"page_up", SDL_SCANCODE_PAGEUP},
                                                                        {"page_down", SDL_SCANCODE_PAGEDOWN},
                                                                        {"home", SDL_SCANCODE_HOME},
                                                                        {"end", SDL_SCANCODE_END},
                                                                        {"caps_lock", SDL_SCANCODE_CAPSLOCK},
                                                                        {"scroll_lock", SDL_SCANCODE_SCROLLLOCK},
                                                                        {"num_lock", SDL_SCANCODE_NUMLOCKCLEAR},
                                                                        {"print_screen", SDL_SCANCODE_PRINTSCREEN},
                                                                        {"pause", SDL_SCANCODE_PAUSE},
                                                                        {"f1", SDL_SCANCODE_F1},
                                                                        {"f2", SDL_SCANCODE_F2},
                                                                        {"f3", SDL_SCANCODE_F3},
                                                                        {"f4", SDL_SCANCODE_F4},
                                                                        {"f5", SDL_SCANCODE_F5},
                                                                        {"f6", SDL_SCANCODE_F6},
                                                                        {"f7", SDL_SCANCODE_F7},
                                                                        {"f8", SDL_SCANCODE_F8},
                                                                        {"f9", SDL_SCANCODE_F9},
                                                                        {"f10", SDL_SCANCODE_F10},
                                                                        {"f11", SDL_SCANCODE_F11},
                                                                        {"f12", SDL_SCANCODE_F12},
                                                                        {"left_shift", SDL_SCANCODE_LSHIFT},
                                                                        {"left_control", SDL_SCANCODE_LCTRL},
                                                                        {"left_alt", SDL_SCANCODE_LALT},
                                                                        {"left_super", SDL_SCANCODE_LGUI},
                                                                        {"right_shift", SDL_SCANCODE_RSHIFT},
                                                                        {"right_control", SDL_SCANCODE_RCTRL},
                                                                        {"right_alt", SDL_SCANCODE_RALT},
                                                                        {"right_super", SDL_SCANCODE_RGUI},
                                                                        {"kb_menu", SDL_SCANCODE_APPLICATION},
                                                                        {"kp_0", SDL_SCANCODE_KP_0},
                                                                        {"kp_1", SDL_SCANCODE_KP_1},
                                                                        {"kp_2", SDL_SCANCODE_KP_2},
                                                                        {"kp_3", SDL_SCANCODE_KP_3},
                                                                        {"kp_4", SDL_SCANCODE_KP_4},
                                                                        {"kp_5", SDL_SCANCODE_KP_5},
                                                                        {"kp_6", SDL_SCANCODE_KP_6},
                                                                        {"kp_7", SDL_SCANCODE_KP_7},
                                                                        {"kp_8", SDL_SCANCODE_KP_8},
                                                                        {"kp_9", SDL_SCANCODE_KP_9},
                                                                        {"kp_decimal", SDL_SCANCODE_KP_PERIOD},
                                                                        {"kp_divide", SDL_SCANCODE_KP_DIVIDE},
                                                                        {"kp_multiply", SDL_SCANCODE_KP_MULTIPLY},
                                                                        {"kp_subtract", SDL_SCANCODE_KP_MINUS},
                                                                        {"kp_add", SDL_SCANCODE_KP_PLUS},
                                                                        {"kp_enter", SDL_SCANCODE_KP_ENTER},
                                                                        {"kp_equal", SDL_SCANCODE_KP_EQUALS},
                                                                        {"apostrophe", SDL_SCANCODE_APOSTROPHE},
                                                                        {"comma", SDL_SCANCODE_COMMA},
                                                                        {"minus", SDL_SCANCODE_MINUS},
                                                                        {"period", SDL_SCANCODE_PERIOD},
                                                                        {"slash", SDL_SCANCODE_SLASH},
                                                                        {"semicolon", SDL_SCANCODE_SEMICOLON},
                                                                        {"equal", SDL_SCANCODE_EQUALS},
                                                                        {"left_bracket", SDL_SCANCODE_LEFTBRACKET},
                                                                        {"backslash", SDL_SCANCODE_BACKSLASH},
                                                                        {"right_bracket", SDL_SCANCODE_RIGHTBRACKET},
                                                                        {"grave", SDL_SCANCODE_GRAVE}};

std::string getKeyString(int key_code) {
    if (key_code >= SDL_SCANCODE_A && key_code <= SDL_SCANCODE_Z) {
        return std::string(1, static_cast<char>('A' + key_code - SDL_SCANCODE_A));
    }
    if (key_code >= SDL_SCANCODE_1 && key_code <= SDL_SCANCODE_9) {
        return std::string(1, static_cast<char>('1' + key_code - SDL_SCANCODE_1));
    }
    if (key_code == SDL_SCANCODE_0) {
        return "0";
    }

    for (const auto& [name, code] : key_names) {
        if (code == key_code) {
            return std::string(name);
        }
    }

    throw std::runtime_error("Unknown key code: " + std::to_string(key_code));
}

static int getKeyCode(const std::string& key) {
    // Unambiguous escaped form for round-tripping key codes that have no
    // known string representation (see getKeyStringSafe).
    if (key.starts_with("code:")) {
        std::string num = key.substr(5);
        try {
            std::size_t pos = 0;
            int code = std::stoi(num, &pos);
            if (pos != num.size()) {
                throw std::invalid_argument("trailing characters");
            }
            return code;
        } catch (...) {
            throw std::runtime_error("Invalid key: " + key);
        }
    }

    // Handle single alphanumeric characters
    if (key.length() == 1 && std::isalnum(static_cast<unsigned char>(key[0]))) {
        const int c = std::toupper(static_cast<unsigned char>(key[0]));
        if (c >= 'A' && c <= 'Z') {
            return SDL_SCANCODE_A + (c - 'A');
        }
        return c == '0' ? SDL_SCANCODE_0 : SDL_SCANCODE_1 + (c - '1');
    }

    std::string lower_key = key;
    std::ranges::transform(lower_key, lower_key.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    for (const auto& [name, code] : key_names) {
        if (name == lower_key) {
            return code;
        }
    }

    throw std::runtime_error("Invalid key: " + key);
}

static int getKeyCodeOrDefault(const std::string& v, const char* def) {
    try {
        return getKeyCode(v);
    } catch (const std::runtime_error& e) {
        spdlog::warn("{} -- using {}", e.what(), def);
        try {
            return getKeyCode(def);
        } catch (const std::runtime_error& e2) {
            spdlog::error("Invalid default key '{}': {} -- using escape", def, e2.what());
            return SDL_SCANCODE_ESCAPE;
        }
    }
}

static std::vector<int> parseKeyArray(const toml::array& arr) {
    std::vector<int> result;
    for (const auto& elem : arr) {
        if (elem.is_string()) {
            try {
                result.push_back(getKeyCode(elem.as_string()->get()));
            } catch (const std::runtime_error& e) {
                spdlog::warn("Skipping invalid key binding: {}", e.what());
            }
        } else {
            spdlog::warn("Skipping non-string key binding entry");
        }
    }
    return result;
}

std::vector<int> parseIntArray(const toml::array& arr) {
    std::vector<int> result;
    for (const auto& elem : arr) {
        if (auto val = elem.as_integer()) {
            result.push_back(static_cast<int>(val->get()));
        } else {
            spdlog::warn("Skipping non-integer gamepad binding element");
        }
    }
    return result;
}

static std::vector<fs::path> parsePathArray(const toml::array& arr) {
    std::vector<fs::path> result;
    for (const auto& elem : arr) {
        if (elem.is_string()) {
            result.emplace_back(elem.as_string()->get());
        }
    }
    return result;
}

static fs::path config_file_path() {
    return fs::path("config.toml");
}

struct BindingField {
    const char* name;
    std::vector<int> DrumBindings::* member;
};

static constexpr BindingField binding_fields[] = {
    {"left_kat", &DrumBindings::left_kat},
    {"left_don", &DrumBindings::left_don},
    {"right_don", &DrumBindings::right_don},
    {"right_kat", &DrumBindings::right_kat},
};

static DrumBindings load_bindings(const toml::table* section, DrumBindings defaults, auto parse) {
    if (section) {
        for (const auto& [name, member] : binding_fields) {
            if (const auto* array = (*section)[name].as_array()) {
                defaults.*member = parse(*array);
            }
        }
    }
    return defaults;
}

static toml::table save_bindings(const DrumBindings& bindings, auto convert) {
    toml::table section;
    for (const auto& [name, member] : binding_fields) {
        toml::array array;
        for (int value : bindings.*member) {
            array.push_back(convert(value));
        }
        section.insert(name, std::move(array));
    }
    return section;
}

static std::vector<fs::path> parsePathArrayOrDefault(const toml::table& t, const char* section, const char* key,
                                                     std::vector<fs::path> def) {
    if (auto arr = t[section][key].as_array()) {
        return parsePathArray(*arr);
    }
    return def;
}

static std::vector<int> parseIntArrayOrDefault(const toml::table* section, const char* key, std::vector<int> def) {
    if (section) {
        if (auto arr = (*section)[key].as_array()) {
            return parseIntArray(*arr);
        }
    }
    return def;
}

std::string detect_system_language() {
    static constexpr std::string_view kLanguages[] = {"en", "ja", "zh", "ko"};
    std::vector<std::string> preferred;
#ifdef YATAIDON_USE_SDL2
    if (SDL_Locale* locales = SDL_GetPreferredLocales()) {
        for (SDL_Locale* l = locales; l->language; ++l) {
            preferred.emplace_back(l->language);
        }
        SDL_free(locales);
    }
#else
    int count = 0;
    if (SDL_Locale** locales = SDL_GetPreferredLocales(&count)) {
        for (int i = 0; i < count; ++i) {
            if (locales[i] && locales[i]->language) {
                preferred.emplace_back(locales[i]->language);
            }
        }
        SDL_free(locales);
    }
#endif
    for (std::string lang : preferred) {
        std::ranges::transform(lang, lang.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (std::ranges::find(kLanguages, lang) != std::end(kLanguages)) {
            spdlog::info("Language: {} (the system's {})", lang, preferred.front());
            return lang;
        }
    }
    spdlog::info("Language: ja (none of the system's {} languages is one the game has)", preferred.size());
    return "ja";
}

void apply_language_choice(Config& config) {
    auto& g = config.general;
    if (g.zdon_language_choice == "auto") {
        g.zdon_language_auto = true;
        g.language = detect_system_language();
    } else if (!g.zdon_language_choice.empty()) {
        g.zdon_language_auto = false;
        g.language = g.zdon_language_choice;
    }
}

Config get_config() {
    fs::path config_path = config_file_path();

    toml::table config_file;
    try {
        std::vector<unsigned char> bytes;
        if (platform_read_file(config_path.string().c_str(), bytes)) {
            config_file = toml::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
                                      config_path.string());
        } else {
            config_file = toml::parse_file(config_path.string());
        }
    } catch (const toml::parse_error& err) {
        std::error_code ec;
        if (!fs::exists(config_path, ec)) {
            spdlog::info("{} not found -- using defaults", config_path.string());
        } else {
            spdlog::error("Failed to parse {}: {} -- using defaults", config_path.string(), err.what());
            // Back up the unparsable file before defaults get written over it by
            // the next save_config(), so the user's real settings aren't lost.
            fs::path backup_path = config_path;
            backup_path += ".bak";
            fs::copy_file(config_path, backup_path, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                spdlog::error("Failed to back up {}: {}", config_path.string(), ec.message());
                fs::path aside_path = config_path;
                aside_path += ".unparsable";
                fs::rename(config_path, aside_path, ec);
                if (ec) {
                    spdlog::error("Failed to preserve unparsable {}: {}", config_path.string(), ec.message());
                }
            } else {
                spdlog::warn("Backed up unparsable config to {}", backup_path.string());
            }
        }
    }

    Config config{};

    platform_config_defaults(config);

    // Z-DON: a build with a compiled-in server (NETWORK_URL) plays online out of the box
#if defined(NETWORK_URL)
    constexpr bool kCompiledServer = sizeof(NETWORK_URL) > 1;
#else
    constexpr bool kCompiledServer = false;
#endif
    config.network.online_play = kCompiledServer; // the legacy [general] key below and [network] override it

    // Seed legacy values first so valid modern keys take precedence.
    config.limits.timer_frozen = config_file["general"]["timer_frozen"].value_or(config.limits.timer_frozen);
    config.limits.song_limit = config_file["general"]["song_limit"].value_or(config.limits.song_limit);
    config.network.online_play = config_file["general"]["online_play"].value_or(config.network.online_play);
    config.network.sync_scores = config_file["general"]["sync_scores_on_launch"].value_or(config.network.sync_scores);

    visit_config_fields(config, [&](std::string_view section, std::string_view key, auto& value, bool) {
        value = config_file[section][key].value_or(value);
    });

    // Z-DON: a file without a language (a new install) follows the system's
    const auto file_language = config_file["general"]["language"].value<std::string>();
    config.general.zdon_language_auto =
        config_file["general"]["zdon_language_auto"].value_or(!file_language.has_value());
    config.general.language =
        config.general.zdon_language_auto ? detect_system_language() : file_language.value_or("en");
    config.general.zdon_language_choice = config.general.zdon_language_auto ? "auto" : config.general.language;
    config.general.zdon_target_score = std::clamp(config.general.zdon_target_score, 0, 9999999);
    config.general.zdon_lane3d_preset = std::clamp(config.general.zdon_lane3d_preset, 0, 3);
    config.general.zdon_coin_credits = std::clamp(config.general.zdon_coin_credits, 0, 99);
    config.general.zdon_ai_level = std::clamp(config.general.zdon_ai_level, 1, 10);
    config.general.zdon_ai_wins = std::max(0, config.general.zdon_ai_wins);

    // Migrate old config: access_code -> access_code_1, player_1_id -> access_code_1, player_2_id -> access_code_2
    std::string old_access_code =
        config_file["network"]["access_code"].value_or(config_file["general"]["access_code"].value_or(""));
    int old_player_1_id = config_file["general"]["player_1_id"].value_or(-1);
    int old_player_2_id = config_file["general"]["player_2_id"].value_or(-1);

    // access_code_1: prefer new field, then old access_code, then convert old player_1_id, else default "0"
    if (auto ac1 = config_file["network"]["access_code_1"].value<std::string>()) {
        config.network.access_code_1 = *ac1;
    } else if (!old_access_code.empty()) {
        config.network.access_code_1 = old_access_code;
    } else if (old_player_1_id > 0) {
        // Map old integer IDs to new string access codes (matching DB migration: 1->"0", 2->"1")
        if (old_player_1_id == 1) {
            config.network.access_code_1 = "0";
        } else if (old_player_1_id == 2) {
            config.network.access_code_1 = "1";
        } else {
            config.network.access_code_1 = std::to_string(old_player_1_id);
        }
    } else {
        // Completely new config: use "0" as default (matches default player "0" in DB)
        config.network.access_code_1 = "0";
    }

    // access_code_2: prefer new field, then convert old player_2_id, else default "1"
    if (auto ac2 = config_file["network"]["access_code_2"].value<std::string>()) {
        config.network.access_code_2 = *ac2;
    } else if (old_player_2_id > 0) {
        // Map old player_2_id to new string access code (old default was 2, maps to "1")
        if (old_player_2_id == 2) {
            config.network.access_code_2 = "1";
        } else {
            config.network.access_code_2 = std::to_string(old_player_2_id);
        }
    } else {
        // Completely new config: use "1" as default (matches default player "1" in DB)
        config.network.access_code_2 = "1";
    }

    // Access codes were 24 digits; the server now uses the last 20.
    for (std::string* code : {&config.network.access_code_1, &config.network.access_code_2}) {
        if (code->size() == 24 && std::ranges::all_of(*code, ::isdigit)) {
            code->erase(0, 4);
        }
    }

    if (config.card_reader.baudrate != 38400 && config.card_reader.baudrate != 115200) {
        config.card_reader.baudrate = CardReaderConfig{}.baudrate;
    }

    // Parse paths
    config.paths.tja_path = parsePathArrayOrDefault(config_file, "paths", "tja_path", {fs::path("Songs")});
    for (fs::path& path : config.paths.tja_path) {
        if (!online_songs::is_manifest_url(path.string())) {
            config.paths.listed_plain.push_back(path);
        }
        if (online_songs::is_manifest_url(path.string())) {
            config.paths.song_manifests.emplace_back(path.string(), online_songs::mirror_dir(path.string()));
            path = config.paths.song_manifests.back().second;
        }
    }
    // Z-DON: the online songs live in Songs, which may also be listed by itself
    {
        std::vector<fs::path> unique;
        for (const fs::path& path : config.paths.tja_path) {
            if (!std::ranges::contains(unique, path)) {
                unique.push_back(path);
            }
        }
        config.paths.tja_path = std::move(unique);
    }
    // Z-DON: an existing config.toml gets the build's own song list once (not for a new install: its first-run
    // screen asks); the folder is Songs, so nothing the player has there is touched
#if defined(NETWORK_URL)
    if (kCompiledServer && !config_file.empty() && !config.network.zdon_manifest_offered) {
        std::string base = NETWORK_URL;
        while (!base.empty() && base.back() == '/') {
            base.pop_back();
        }
        const std::string url = base + "/song_manifest";
        if (!std::ranges::contains(config.paths.song_manifests, url, &online_songs::Manifests::value_type::first)) {
            const fs::path dir = online_songs::mirror_dir(url);
            config.paths.song_manifests.emplace_back(url, dir);
            if (!std::ranges::contains(config.paths.tja_path, dir)) {
                config.paths.tja_path.push_back(dir);
            }
        }
        config.network.zdon_manifest_offered = true;
    }
#endif
    // Z-DON (Windows): -1 paces the frames on the monitor's refresh. A fixed target that does not fit it (165 on 180
    // Hz) repeats pictures many times a second, so a target set earlier goes back to -1 once; one set after that stays.
#ifdef _WIN32
    if (!config.video.zdon_fps_auto_applied) {
        if (!config_file.empty() && config.video.target_fps > 0) {
            spdlog::info("target_fps {} set to -1 once: frames follow the monitor's refresh", config.video.target_fps);
            config.video.target_fps = -1;
        }
        config.video.zdon_fps_auto_applied = true;
    }
#endif
    config.paths.start_path = fs::path(config_file["paths"]["start_path"].value_or(""));
    config.paths.skin = fs::path(config_file["paths"]["skin"].value_or(""));

    // Parse keys (converting from strings to key codes)
    config.keys.exit_key = getKeyCodeOrDefault(config_file["keys"]["exit_key"].value_or("Q"), "Q");
    config.keys.fullscreen_key = getKeyCodeOrDefault(config_file["keys"]["fullscreen_key"].value_or("f11"), "f11");
    config.keys.borderless_key = getKeyCodeOrDefault(config_file["keys"]["borderless_key"].value_or("f10"), "f10");
    config.keys.pause_key = getKeyCodeOrDefault(config_file["keys"]["pause_key"].value_or("space"), "space");
    config.keys.back_key = getKeyCodeOrDefault(config_file["keys"]["back_key"].value_or("escape"), "escape");
    config.keys.uncleared_song_key = 0;
    if (auto v = config_file["keys"]["uncleared_song_key"].value<std::string>(); v && !v->empty()) {
        try {
            config.keys.uncleared_song_key = getKeyCode(*v);
        } catch (const std::runtime_error& e) {
            spdlog::warn("[keys] uncleared_song_key: {}", e.what());
        }
    }
    config.keys.random_song_key = 0;
    if (auto v = config_file["keys"]["random_song_key"].value<std::string>(); v && !v->empty()) {
        try {
            config.keys.random_song_key = getKeyCode(*v);
        } catch (const std::runtime_error& e) {
            spdlog::warn("[keys] random_song_key: {}", e.what());
        }
    }
    config.keys.restart_key = getKeyCodeOrDefault(config_file["keys"]["restart_key"].value_or("f1"), "f1");

    config.keys_1p =
        load_bindings(config_file["keys_1p"].as_table(),
                      {{SDL_SCANCODE_D}, {SDL_SCANCODE_F}, {SDL_SCANCODE_J}, {SDL_SCANCODE_K}}, parseKeyArray);
    config.keys_2p = load_bindings(config_file["keys_2p"].as_table(), {}, parseKeyArray);

    // Parse gamepad_1p (fallback to legacy [gamepad] if missing)
    const toml::table* gamepad_1p_node = config_file["gamepad_1p"].as_table();
    if (!gamepad_1p_node) {
        gamepad_1p_node = config_file["gamepad"].as_table();
    }
    config.gamepad_1p = load_bindings(gamepad_1p_node, {{10}, {16}, {17}, {12}}, parseIntArray);
    config.gamepad_2p = load_bindings(config_file["gamepad_2p"].as_table(), {}, parseIntArray);

    const toml::table* midi_node = config_file["midi"].as_table();
    config.midi.notes = parseIntArrayOrDefault(midi_node, "notes", {});
    config.midi.buttons = parseIntArrayOrDefault(midi_node, "buttons", {});
    if (config.midi.channel < 0 || config.midi.channel > 16) {
        spdlog::warn("MIDI channel must be 0 (any) or 1-16; using any channel");
        config.midi.channel = 0;
    }

    config.usio.enabled = config_file["usio"]["enabled"].value_or(false);
    config.usio.dll = config_file["usio"]["dll"].value_or(std::string("bnusio.dll"));
    config.usio.threshold = std::clamp(config_file["usio"]["threshold"].value_or(2000), 1, 65535);
    // the former single holdoff_ms: 25 was its default, another value was chosen and still applies to both
    const std::optional<double> old_lock = config_file["usio"]["holdoff_ms"].value<double>();
    const bool chosen = old_lock.has_value() && *old_lock != 25.0;
    config.usio.don_lock_ms =
        std::clamp(config_file["usio"]["don_lock_ms"].value_or(chosen ? *old_lock : 8.33), 0.0, 500.0);
    config.usio.kat_lock_ms =
        std::clamp(config_file["usio"]["kat_lock_ms"].value_or(chosen ? *old_lock : 16.67), 0.0, 500.0);
    config.usio.poll_us = std::clamp(config_file["usio"]["poll_us"].value_or(1000), 0, 20000);
    config.usio.thresholds = parseIntArrayOrDefault(config_file["usio"].as_table(), "thresholds", {});
    if (!config.usio.thresholds.empty() && config.usio.thresholds.size() != 8) {
        spdlog::warn("[usio] thresholds needs 8 values (P1 left kat, left don, right don, right kat, then P2); "
                     "using threshold for every sensor");
        config.usio.thresholds.clear();
    }
    for (int& t : config.usio.thresholds) {
        t = std::clamp(t, 1, 65535);
    }

    // Parse audio
    if (auto asio_channel = config_file["audio"]["asio_channel"].as_array()) {
        config.audio.asio_channel = parseIntArray(*asio_channel);
    }
    if (config.audio.asio_channel.empty()) {
        config.audio.asio_channel.push_back(0);
    }

    platform_load_config(config, config_file);

    return config;
}

static std::string getKeyStringSafe(int key_code) {
    try {
        return getKeyString(key_code);
    } catch (const std::runtime_error& e) {
        spdlog::warn("{} -- saving escaped key code {}", e.what(), key_code);
        return "code:" + std::to_string(key_code);
    }
}

static toml::array int_array(const std::vector<int>& values) {
    toml::array arr;
    for (int v : values) {
        arr.push_back(v);
    }
    return arr;
}

void save_config(const Config& config) {
    if (zdon_config_read_only) {
        return;
    }
    fs::path config_path = config_file_path();

    toml::table config_table;

    visit_config_fields(config, [&](std::string_view section, std::string_view key, const auto& value, bool) {
        if (!config_table.contains(section)) {
            config_table.insert(section, toml::table{});
        }

        config_table[section].as_table()->insert(key, value);
    });

    config_table["general"].as_table()->insert_or_assign("language", instance_language());
    config_table["general"].as_table()->insert_or_assign("zdon_language_auto", config.general.zdon_language_auto);

    auto& network = *config_table["network"].as_table();

    network.insert("access_code_1",
                   global_data.card.overridden[0] ? global_data.card.prev_code[0] : config.network.access_code_1);

    network.insert("access_code_2",
                   global_data.card.overridden[1] ? global_data.card.prev_code[1] : config.network.access_code_2);

    // Paths
    toml::array tja_path_array;
    {
        // Z-DON: a folder written by itself stays in the file even when a manifest URL stores its songs there
        std::vector<std::string> entries;
        auto add = [&](const std::string& e) {
            if (!std::ranges::contains(entries, e)) {
                entries.push_back(e);
            }
        };
        for (const auto& path : config.paths.tja_path) {
            const bool is_manifest_dir =
                std::ranges::contains(config.paths.song_manifests, path, &online_songs::Manifests::value_type::second);
            if (!is_manifest_dir || std::ranges::contains(config.paths.listed_plain, path)) {
                add(path.string());
            }
            for (const auto& [url, dir] : config.paths.song_manifests) {
                if (dir == path) {
                    add(url);
                }
            }
        }
        for (const auto& m : config.paths.song_manifests) {
            add(m.first);
        }
        for (const std::string& e : entries) {
            tja_path_array.push_back(e);
        }
    }

    config_table.insert("paths", toml::table{{"tja_path", tja_path_array},
                                             {"start_path", config.paths.start_path.string()},
                                             {"skin", instance_skin()}});

    // Keys
    auto& keys = *config_table["keys"].as_table();
    keys.insert("exit_key", getKeyStringSafe(config.keys.exit_key));
    keys.insert("fullscreen_key", getKeyStringSafe(config.keys.fullscreen_key));
    keys.insert("borderless_key", getKeyStringSafe(config.keys.borderless_key));
    keys.insert("back_key", getKeyStringSafe(config.keys.back_key));
    keys.insert("restart_key", getKeyStringSafe(config.keys.restart_key));
    keys.insert("pause_key", getKeyStringSafe(config.keys.pause_key));
    keys.insert("uncleared_song_key",
                config.keys.uncleared_song_key != 0 ? getKeyStringSafe(config.keys.uncleared_song_key) : std::string());
    keys.insert("random_song_key",
                config.keys.random_song_key != 0 ? getKeyStringSafe(config.keys.random_song_key) : std::string());

    config_table.insert("keys_1p", save_bindings(config.keys_1p, getKeyStringSafe));
    config_table.insert("keys_2p", save_bindings(config.keys_2p, getKeyStringSafe));
    config_table.insert("gamepad_1p", save_bindings(config.gamepad_1p, [](int value) { return value; }));
    config_table.insert("gamepad_2p", save_bindings(config.gamepad_2p, [](int value) { return value; }));

    toml::array midi_notes, midi_buttons;
    for (int note : config.midi.notes) {
        midi_notes.push_back(note);
    }
    for (int button : config.midi.buttons) {
        midi_buttons.push_back(button);
    }
    auto& midi = *config_table["midi"].as_table();
    midi.insert("notes", midi_notes);
    midi.insert("buttons", midi_buttons);

    // Z-DON: the USIO board
    toml::table usio_table{{"enabled", config.usio.enabled},         {"dll", config.usio.dll},
                           {"threshold", config.usio.threshold},     {"don_lock_ms", config.usio.don_lock_ms},
                           {"kat_lock_ms", config.usio.kat_lock_ms}, {"poll_us", config.usio.poll_us}};
    if (!config.usio.thresholds.empty()) { // only when set: unset, every sensor follows `threshold`
        usio_table.insert("thresholds", int_array(config.usio.thresholds));
    }
    config_table.insert("usio", std::move(usio_table));

    // Audio
    toml::array asio_channel;
    for (int ch : config.audio.asio_channel) {
        asio_channel.push_back(ch);
    }

    config_table["audio"].as_table()->insert("asio_channel", asio_channel);

    // main saves at every start (for migrated fields): a file that already holds the same text is
    // left alone (the same text mode read as it is written)
    {
        std::ostringstream rendered;
        rendered << config_table;
        std::ifstream current(config_path);
        if (current) {
            std::ostringstream existing;
            existing << current.rdbuf();
            if (current && existing.str() == rendered.str()) {
                return;
            }
        }
    }

    platform_save_config(config, config_table);
    fs::path tmp_path = config_path;
    tmp_path += ".tmp";
    {
        std::error_code rm_ec;
        std::ofstream ofs(tmp_path, std::ios::trunc);
        if (!ofs.is_open()) {
            spdlog::error("Failed to open {} for writing", tmp_path.string());
            return;
        }
        ofs << config_table;
        ofs.close();
        if (!ofs) {
            spdlog::error("Failed to write {}", tmp_path.string());
            fs::remove(tmp_path, rm_ec);
            return;
        }
    }
    if (!platform_sync_file(tmp_path)) {
        spdlog::warn("Could not flush {} to disk", tmp_path.string());
    }

    std::error_code ec;
    // The rename replaces the old file (MinGW: MoveFileEx with MOVEFILE_REPLACE_EXISTING). Never remove the old
    // one first: a rename that then failed (a scanner holding the .tmp) left no config at all.
    fs::rename(tmp_path, config_path, ec);
    if (ec) {
        ec.clear();
        fs::copy_file(tmp_path, config_path, fs::copy_options::overwrite_existing, ec);
        std::error_code rm_ec;
        fs::remove(tmp_path, rm_ec);
    }
    if (ec) {
        spdlog::error("Failed to save config.toml: {}", ec.message());
        std::error_code rm_ec;
        fs::remove(tmp_path, rm_ec);
    }
}

void ensure_config_file(const Config& config) {
    std::error_code ec;
    if (fs::exists("config.toml", ec)) {
        return;
    }
    spdlog::info("No config file found -- writing defaults to {}", config_file_path().string());
    save_config(config);
}
