#include "settings.h"

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <thread>
#include <vector>

#include "../libs/audio/audio.h"
#include "../libs/file/filesystem.h"
#include "../libs/file/scores.h"
#include "../libs/global_data.h"
#include "../libs/input/input.h"
#include "../libs/network/network.h"
#include "../libs/notify.h"
#include "../objects/settings/option_box.h"
#include "../objects/song_select/file_navigator/navigator.h"

// Z-DON: engine boxes skins' templates do not know (MIDI, USIO), added before "exit" unless the template already
// has a box of that key
namespace {
    struct ZdonBoxBuilder {
        rapidjson::Document& tmpl;
        rapidjson::Document::AllocatorType& a;

        rapidjson::Value text(const std::string& key) const {
            rapidjson::Value v(rapidjson::kObjectType);
            v.AddMember("en", rapidjson::Value(settings_builtin_text(key).c_str(), a), a);
            return v;
        }
        rapidjson::Value option(const char* path, const char* type, const std::string& name, const std::string& desc,
                                std::initializer_list<std::pair<const char*, const char*>> values = {}) const {
            rapidjson::Value o(rapidjson::kObjectType);
            o.AddMember("path", rapidjson::Value(path, a), a);
            o.AddMember("type", rapidjson::Value(type, a), a);
            o.AddMember("name", text(name), a);
            o.AddMember("description", text(desc), a);
            if (values.size() > 0) { // value -> its label's builtin text key
                rapidjson::Value v(rapidjson::kObjectType);
                for (const auto& [value, label] : values) {
                    v.AddMember(rapidjson::Value(value, a), text(label), a);
                }
                o.AddMember("values", v, a);
            }
            return o;
        }
        void insert(const char* key, const std::string& name_key, rapidjson::Value& options) const {
            if (!tmpl.IsObject() || tmpl.HasMember(key)) {
                return;
            }
            rapidjson::Value box(rapidjson::kObjectType);
            box.AddMember("name", text(name_key), a);
            box.AddMember("options", options, a);

            rapidjson::Value rebuilt(rapidjson::kObjectType);
            bool added = false;
            for (auto it = tmpl.MemberBegin(); it != tmpl.MemberEnd(); ++it) {
                if (!added && std::string_view(it->name.GetString()) == "exit") {
                    rebuilt.AddMember(rapidjson::Value(key, a), box, a);
                    added = true;
                }
                rebuilt.AddMember(rapidjson::Value(it->name, a), rapidjson::Value(it->value, a), a);
            }
            if (!added) {
                rebuilt.AddMember(rapidjson::Value(key, a), box, a);
            }
            tmpl.SetObject();
            for (auto it = rebuilt.MemberBegin(); it != rebuilt.MemberEnd(); ++it) {
                tmpl.AddMember(rapidjson::Value(it->name, a), rapidjson::Value(it->value, a), a);
            }
        }
    };

#if defined(YATAIDON_HAS_MIDI)
    void zdon_add_midi_box(rapidjson::Document& tmpl) {
        if (!tmpl.IsObject()) {
            return;
        }
        ZdonBoxBuilder b{tmpl, tmpl.GetAllocator()};
        rapidjson::Value options(rapidjson::kObjectType);
        options.AddMember("device", b.option("midi/device", "zdon_mididevice", "midi_device", "midi_device_desc"), b.a);
        options.AddMember("learn", b.option("midi/notes", "zdon_midilearn", "midi_learn", "midi_learn_desc"), b.a);
        b.insert("midi", "midi_box", options);
    }
#endif

    // the 3D view: on / off and the view each song starts in
    void zdon_add_lane3d_box(rapidjson::Document& tmpl) {
        if (!tmpl.IsObject()) {
            return;
        }
        ZdonBoxBuilder b{tmpl, tmpl.GetAllocator()};
        rapidjson::Value options(rapidjson::kObjectType);
        options.AddMember("enabled",
                          b.option("general/zdon_lane3d", "bool", "lane3d_enabled", "lane3d_enabled_desc",
                                   {{"true", "lane3d_on"}, {"false", "lane3d_off"}}),
                          b.a);
        options.AddMember(
            "preset",
            b.option("general/zdon_lane3d_preset", "int", "lane3d_preset", "lane3d_preset_desc",
                     {{"0", "lane3d_flat"}, {"1", "lane3d_tilt"}, {"2", "lane3d_highway"}, {"3", "lane3d_angle"}}),
            b.a);
        b.insert("lane3d", "lane3d_box", options);
    }

    // play aids the engine draws: the hit error bar
    void zdon_add_play_aid_box(rapidjson::Document& tmpl) {
        if (!tmpl.IsObject()) {
            return;
        }
        ZdonBoxBuilder b{tmpl, tmpl.GetAllocator()};
        rapidjson::Value options(rapidjson::kObjectType);
        options.AddMember("hit_error_bar",
                          b.option("general/zdon_hit_error_bar", "bool", "hit_error_bar", "hit_error_bar_desc",
                                   {{"true", "lane3d_on"}, {"false", "lane3d_off"}}),
                          b.a);
        options.AddMember("ka_mark",
                          b.option("general/zdon_ka_mark", "bool", "ka_mark", "ka_mark_desc",
                                   {{"true", "lane3d_on"}, {"false", "lane3d_off"}}),
                          b.a);
        options.AddMember("new_best_chip",
                          b.option("general/zdon_new_best_chip", "bool", "new_best_chip", "new_best_chip_desc",
                                   {{"true", "lane3d_on"}, {"false", "lane3d_off"}}),
                          b.a);
        {
            // 0 (off), then 500,000-1,000,000 by 10,000, and the config's own value if it is none of those
            std::vector<int> steps{0};
            for (int v = 500000; v <= 1000000; v += 10000) {
                steps.push_back(v);
            }
            const int now = global_data.config->general.zdon_target_score;
            if (!std::ranges::contains(steps, now)) {
                steps.push_back(now);
            }
            rapidjson::Value o = b.option("general/zdon_target_score", "int", "target_score", "target_score_desc");
            rapidjson::Value v(rapidjson::kObjectType);
            for (const int s : steps) {
                std::string label = s == 0 ? settings_builtin_text("lane3d_off") : std::to_string(s);
                for (int i = static_cast<int>(label.size()) - 3; s != 0 && i > 0; i -= 3) {
                    label.insert(static_cast<size_t>(i), ",");
                }
                rapidjson::Value t(rapidjson::kObjectType);
                t.AddMember("en", rapidjson::Value(label.c_str(), b.a), b.a);
                v.AddMember(rapidjson::Value(std::to_string(s).c_str(), b.a), t, b.a);
            }
            o.AddMember("values", v, b.a);
            options.AddMember("target_score", o, b.a);
        }
        options.AddMember("practice_metronome",
                          b.option("general/zdon_practice_metronome", "bool", "practice_metronome",
                                   "practice_metronome_desc", {{"true", "lane3d_on"}, {"false", "lane3d_off"}}),
                          b.a);
        options.AddMember("hist_auto_open",
                          b.option("general/zdon_hist_auto_open", "bool", "hist_auto_open", "hist_auto_open_desc",
                                   {{"true", "lane3d_on"}, {"false", "lane3d_off"}}),
                          b.a);
        options.AddMember("remember_difficulty",
                          b.option("general/zdon_remember_difficulty", "bool", "remember_difficulty",
                                   "remember_difficulty_desc", {{"true", "lane3d_on"}, {"false", "lane3d_off"}}),
                          b.a);
        options.AddMember("random_song_key",
                          b.option("keys/random_song_key", "keybind", "random_song_key", "random_song_key_desc"), b.a);
        options.AddMember(
            "uncleared_song_key",
            b.option("keys/uncleared_song_key", "keybind", "uncleared_song_key", "uncleared_song_key_desc"), b.a);
        b.insert("play_aid", "play_aid_box", options);
    }

    // only while [usio] is on: a cabinet without the board has nothing to test
    void zdon_add_usio_box(rapidjson::Document& tmpl) {
        if (!tmpl.IsObject() || !global_data.config->usio.enabled) {
            return;
        }
        ZdonBoxBuilder b{tmpl, tmpl.GetAllocator()};
        rapidjson::Value options(rapidjson::kObjectType);
        options.AddMember("test", b.option("usio/enabled", "zdon_usiotest", "usio_test", "usio_test_desc"), b.a);
        b.insert("usio", "usio_box", options);
    }
} // namespace

void SettingsScreen::on_screen_start() {
    Screen::on_screen_start();

    if (!global_data.config) {
        spdlog::error("SettingsScreen entered without initialized config");
        screen_init = false;
        throw std::runtime_error("SettingsScreen: global_data.config is null");
    }

    // Z-DON: the language row shows "auto" or the language (config_ref general/language)
    global_data.config->general.zdon_language_choice =
        global_data.config->general.zdon_language_auto ? "auto" : global_data.config->general.language;

    fs::path skin_dir = fs::path("Skins") / global_data.config->paths.skin / "Graphics";
    fs::path tmpl_path = skin_dir / "settings_template.json";
    if (!fs::exists(tmpl_path)) {
        for (const fs::path& root : tex.all_graphics_roots()) {
            if (fs::exists(root / "settings_template.json")) {
                tmpl_path = root / "settings_template.json";
                break;
            }
        }
    }

    // Z-DON: a step that is slow (over 100 ms) is named in the log, to find what makes entering settings hang
    auto step_start = std::chrono::steady_clock::now();
    auto step = [&step_start](const char* what) {
        const auto now = std::chrono::steady_clock::now();
        if (const double ms = std::chrono::duration<double, std::milli>(now - step_start).count(); ms > 100.0) {
            spdlog::warn("Settings: {} took {:.0f} ms", what, ms);
        }
        step_start = now;
    };
    try {
        rapidjson::Document tmpl = read_json_file(tmpl_path);
#if defined(YATAIDON_HAS_MIDI)
        zdon_add_midi_box(tmpl); // Z-DON: a MIDI box before Exit, whatever the skin's template has
#endif
        zdon_add_play_aid_box(tmpl); // Z-DON: play aids (the hit error bar) before Exit
        zdon_add_lane3d_box(tmpl);   // Z-DON: the 3D view's box before Exit
        zdon_add_usio_box(tmpl);     // Z-DON: a USIO box before Exit while [usio] is on
        step("the template and Z-DON's boxes");
        box_manager = std::make_unique<SettingsBoxManager>(tmpl);
        step("building the boxes");
    } catch (const std::exception& e) {
        spdlog::error("Failed to load settings template: {}", e.what());
        screen_init = false;
        throw;
    }
    indicator = Indicator(Indicator::State::SELECT);
    step("the indicator");
    coin_overlay = CoinOverlay();
    step("the coin overlay");
    allnet_indicator = AllNetIcon();
    step("the network icon");
    accounts_on_entry = {
        AccountOnEntry{global_data.config->network.access_code_1, scores_manager.player_1_data.username},
        AccountOnEntry{global_data.config->network.access_code_2, scores_manager.player_2_data.username}};
    show_cursor(); // the access code boxes reveal on mouse hover
    assets_on_entry.emplace(*global_data.config);

    t_background = tex.get_texture("background/background");
    t_footer = tex.get_texture("background/footer");

    audio.play_sound("bgm", VolumePreset::MUSIC);
    step("the rest");
    screen_init = true;
}

Screens SettingsScreen::on_screen_end(Screens next_screen) {
    apply_language_choice(*global_data.config); // Z-DON
    save_config(*global_data.config);
    scores_manager.save_player_data(scores_manager.player_1_data);
    scores_manager.save_player_data(scores_manager.player_2_data);
    spdlog::info("Settings saved");

    hide_cursor();

    // A switched account's name is not an edit; pushing it could overwrite the server's newer one.
    const std::array<std::pair<const std::string*, const PlayerData*>, 2> accounts{
        std::pair{&global_data.config->network.access_code_1, &scores_manager.player_1_data},
        std::pair{&global_data.config->network.access_code_2, &scores_manager.player_2_data}};
    for (size_t i = 0; i < accounts.size(); i++) {
        const auto& [code, data] = accounts[i];
        if (!code->empty() && *code == accounts_on_entry[i].code && data->username != accounts_on_entry[i].username) {
            // Z-DON: in the background, as on the entry screen (it waited for the server here)
            std::thread([code = *code, name = data->username] { network.update_username(code, name); }).detach();
        }
    }

    box_manager.reset();

    indicator.reset();
    coin_overlay.reset();
    allnet_indicator.reset();
    t_background = nullptr;
    t_footer = nullptr;
    if (assets_on_entry && !assets_on_entry->needs_reload(*global_data.config)) {
        return Screen::on_screen_end(next_screen);
    }
    drop_other_screens_for_skin_reload();
    // navigator is a global, not a Screen -- the rebuild above never
    // touches it, so it needs its own reset.
    navigator.reset_for_skin_reload();

    unload_skin();
    try {
        load_skin();
    } catch (const std::exception& e) {
        // Z-DON: the chosen skin cannot be loaded (it ended the game, and again at every start: it was saved)
        spdlog::error("Skin {} cannot be loaded ({}); back to {}", global_data.config->paths.skin.string(), e.what(),
                      assets_on_entry ? assets_on_entry->skin.string() : "");
        if (!assets_on_entry) {
            throw;
        }
        global_data.config->paths.skin = assets_on_entry->skin;
        save_config(*global_data.config);
        load_skin();
        notify("This skin cannot be loaded");
    }

    reload_skin_screens();

    return Screen::on_screen_end(next_screen);
}

std::optional<Screens> SettingsScreen::handle_input() {
    const double now = get_current_ms();
    if (box_manager->take_capture_done()) {
        // The press was bound by the option's update() this frame; the drum
        // path may report it now or a frame later, so flush for a moment.
        // Z-DON: before the screen keys: binding F1 or Escape also left the screen
        input_guard_until = now + 200.0;
    }
    if (now < input_guard_until) {
        clear_input_buffers();
        hold_dir = 0;
        return std::nullopt;
    }
    if (!box_manager->editing() && check_key_pressed(global_data.config->keys.back_key)) {
        return on_screen_end(Screens::ENTRY);
    }
    if (key_pressed(SDL_SCANCODE_F1)) {
        return on_screen_end(Screens::INPUT_CALI);
    }
    if (key_pressed(SDL_SCANCODE_F3)) {
        return on_screen_end(Screens::INPUT_TEST);
    }
    if (key_pressed(SDL_SCANCODE_F4)) {
        return on_screen_end(Screens::SONG_FILES);
    }
    const bool typing = box_manager->editing_text();
    if (const auto touch = take_touch_pointer_world(); touch && !typing) {
        if (box_manager->touch(touch->start, touch->pos, touch->down)) {
            return on_screen_end(Screens::ENTRY);
        }
    }
    const bool numeric = box_manager->adjusting_number();
    if (numeric && hold_dir != 0) {
        // Single-kat hold repeats the step: 400 ms delay, then 100 ms,
        // 50 ms after 1.5 s and 20 ms after 3 s of holding.
        bool held = hold_dir < 0 ? (is_kat_held(true) || key_down(SDL_SCANCODE_LEFT))
                                 : (is_kat_held(false) || key_down(SDL_SCANCODE_RIGHT));
        if (!held) {
            hold_dir = 0;
        } else if (now >= next_repeat) {
            double held_ms = now - hold_start;
            next_repeat = now + (held_ms < 1500.0 ? 100.0 : held_ms < 3000.0 ? 50.0 : 20.0);
            if (hold_dir < 0) {
                box_manager->move_left();
            } else {
                box_manager->move_right();
            }
        }
    } else {
        hold_dir = 0;
    }
    if (is_l_kat_pressed() || (!typing && menu_left_pressed())) {
        box_manager->use_keys();
        audio.play_sound("kat", VolumePreset::HITSOUND);
        box_manager->move_left();
        if (numeric) {
            hold_dir = -1;
            hold_start = now;
            next_repeat = now + 400.0;
        }
    } else if (is_r_kat_pressed() || (!typing && menu_right_pressed())) {
        box_manager->use_keys();
        audio.play_sound("kat", VolumePreset::HITSOUND);
        box_manager->move_right();
        if (numeric) {
            hold_dir = 1;
            hold_start = now;
            next_repeat = now + 400.0;
        }
    } else if (is_l_don_pressed() || is_r_don_pressed() || (!typing && menu_confirm_pressed())) {
        box_manager->use_keys();
        audio.play_sound("don", VolumePreset::HITSOUND);
        bool result = box_manager->select_box();
        if (result) {
            return on_screen_end(Screens::ENTRY);
        }
    }
    return std::nullopt;
}

std::optional<Screens> SettingsScreen::update() {
    if (auto result = Screen::update()) {
        return result;
    }
    if (!screen_init) {
        return std::nullopt;
    }
    double current_time = get_current_ms();
    allnet_indicator->update(current_time);
    indicator->update(current_time);
    const bool was_editing_text = box_manager->editing_text();
    box_manager->update(current_time);
    if (auto screen = box_manager->pending_screen_change()) {
        return on_screen_end(*screen);
    }
    // The field consumes Return/Escape during update(). Keep that entire frame
    // in text-edit mode so the same key cannot reopen it or leave settings.
    if (was_editing_text || box_manager->editing_text()) {
        clear_input_buffers();
        return std::nullopt;
    }
    return handle_input();
}

void SettingsScreen::draw() {
    tex.draw_texture(t_background);
    box_manager->draw();
    tex.draw_texture(t_footer);
    indicator->draw_on("song_select");
    coin_overlay->draw();
    allnet_indicator->draw();
}
