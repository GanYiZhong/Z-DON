#include "settings_box.h"

#include <chrono>
#include <cmath>
#include <iterator>
#include <stdexcept>
#include <utility>

#include "../../libs/audio/audio.h"
#include "../../libs/file/filesystem.h"
#include "../../libs/input/input.h"
#include "../../libs/input/zdon_mouse.h"
#include "../../platform/platform.h"

std::unique_ptr<BaseOptionBox> SettingsBox::make_option_box(const rapidjson::Value& opt) {
    if (!opt.HasMember("type") || !opt["type"].IsString() || !opt.HasMember("path") || !opt["path"].IsString()) {
        throw std::runtime_error("option missing 'type' or 'path'");
    }
    std::string type = opt["type"].GetString();
    std::string path = opt["path"].GetString();
    std::string lang = global_data.config->general.language;

    auto localise = [&](const rapidjson::Value& obj) -> std::string {
        if (obj.HasMember(lang.c_str())) {
            return obj[lang.c_str()].GetString();
        }
        if (obj.HasMember("en")) {
            return obj["en"].GetString();
        }
        return "";
    };

    std::string name = opt.HasMember("name") ? localise(opt["name"]) : "";
    std::string desc = opt.HasMember("description") ? localise(opt["description"]) : "";

    std::map<std::string, std::string> values_map;
    if (opt.HasMember("values") && opt["values"].IsObject()) {
        for (auto it = opt["values"].MemberBegin(); it != opt["values"].MemberEnd(); ++it) {
            if (platform_offers_setting(path, it->name.GetString())) {
                values_map[it->name.GetString()] = localise(it->value);
            }
        }
    }

    // Z-DON: the language can follow the system's (apply_language_choice); skins only list the languages
    if (path == "general/language" && !values_map.empty()) {
        static const std::map<std::string, std::string> auto_label = {
            {"en", "AUTO (system)"}, {"ja", "AUTO（システム）"}, {"zh", "AUTO（系統）"}, {"ko", "AUTO (시스템)"}};
        auto it = auto_label.find(lang);
        values_map["auto"] = it != auto_label.end() ? it->second : auto_label.at("en");
    }

    if (type == "songfiles") {
        return std::make_unique<ScreenOptionBox>(
            name, desc, path, values_map.contains("open") ? values_map["open"] : "Open", Screens::SONG_FILES);
    }
    if (type == "audiooffset") {
        return std::make_unique<AudioOffsetOptionBox>(name, desc, path);
    }
    if (type == "bool") {
        std::string true_label = values_map.contains("true") ? values_map["true"] : "Enabled";
        std::string false_label = values_map.contains("false") ? values_map["false"] : "Disabled";
        return std::make_unique<BoolOptionBox>(name, desc, path, true_label, false_label);
    }
    if (type == "int") {
        return std::make_unique<IntOptionBox>(name, desc, path, values_map);
    }
    if (type == "string") {
        return std::make_unique<StrOptionBox>(name, desc, path, values_map);
    }
    if (type == "account") {
        return std::make_unique<AccountOptionBox>(name, desc, path);
    }
    if (type == "skin") {
        // Skin choices come from what's actually installed, not the json
        // template -- it can't know that ahead of time.
        values_map.clear();
        for (const auto& skin : list_available_skins()) {
            values_map[skin] = skin;
        }
        return std::make_unique<StrOptionBox>(name, desc, path, values_map);
    }
    if (type == "audiodevice") {
        const int device_type = global_data.config->audio.device_type;
        for (const auto& device : enumerate_audio_devices(device_type)) {
            if (!device.empty()) {
                values_map[device] = device;
            }
        }
        return std::make_unique<StrOptionBox>(name, desc, path, values_map);
    }
    if (type == "keybind") {
        return std::make_unique<KeybindOptionBox>(name, desc, path);
    }
    if (type == "keybind_controller") {
        return std::make_unique<KeyBindControllerOptionBox>(name, desc, path);
    }
    if (type == "float") {
        return std::make_unique<FloatOptionBox>(name, desc, path);
    }
    // Z-DON: the MIDI box SettingsScreen adds
    if (type == "zdon_mididevice") {
        ensure_midi_listening();
        values_map.clear();
        values_map[""] = settings_builtin_text("midi_off");
        for (const std::string& port : midi_port_names()) {
            values_map[port] = port;
        }
        if (const std::string& cur = global_data.config->midi.device; !cur.empty() && !values_map.contains(cur)) {
            values_map[cur] = cur; // configured, not plugged in now
        }
        return std::make_unique<MidiDeviceOptionBox>(name, desc, path, values_map);
    }
    if (type == "zdon_midilearn") {
        return std::make_unique<MidiLearnOptionBox>(name, desc, path);
    }
    // Z-DON: the USIO box SettingsScreen adds while [usio] is on; its test is the input test screen's USIO panel
    if (type == "zdon_usiotest") {
        return std::make_unique<CalibrateOptionBox>(name, desc, path, Screens::INPUT_TEST, "usio_test_button");
    }
    throw std::runtime_error("unknown option type '" + type + "'");
}

// Laid out for the 1280x720 base canvas; scale with the skin so box
// movement and label size stay aligned with the (already-scaled) box art.
static constexpr float WRAP_TOP_BASE = -50.0f;
static constexpr float BOX_STEP_BASE = 100.0f;
static constexpr int LABEL_FONT_SIZE_BASE = 35;
static constexpr float LABEL_OUTLINE_BASE = 5.0f;
static constexpr float ARROW_TAP_PAD_BASE = 20.0f;

static float wrap_top() {
    return WRAP_TOP_BASE * tex.screen_scale;
}
static float box_step() {
    return BOX_STEP_BASE * tex.screen_scale;
}

SettingsBox::SettingsBox(std::string name, const std::string& label_text, const rapidjson::Value& options_json)
    : box_name(std::move(name)),
      label(std::make_unique<OutlinedText>(label_text, static_cast<int>(LABEL_FONT_SIZE_BASE * tex.screen_scale),
                                           Color::WHITE, Color{109, 68, 24, 255}, false, LABEL_OUTLINE_BASE)),
      x(10.0f * tex.screen_scale), y(wrap_top()), start_position(wrap_top()),
      wrap_bottom(wrap_top()) // corrected by set_box_count() once the manager knows the total
      ,
      target_position(std::numeric_limits<float>::infinity()) {
    move_anim = tex.get_animation(0, true);
    blue_arrow_fade = tex.require_animation<FadeAnimation>(1, true);
    blue_arrow_move = tex.require_animation<MoveAnimation>(2, true);

    t_box = tex.get_texture("box/box");
    t_box_highlight = tex.get_texture("box/box_highlight");
    t_blue_arrow = tex.get_texture("background/blue_arrow");

    std::vector<std::string> bind_paths; // Z-DON: rows the "Reset to defaults" row resets
    if (options_json.IsObject()) {
        for (auto it = options_json.MemberBegin(); it != options_json.MemberEnd(); ++it) {
            const auto& opt = it->value;
            if (opt.IsObject() && opt.HasMember("path") && opt["path"].IsString() &&
                !platform_offers_setting(opt["path"].GetString(), "")) {
                continue;
            }
#ifndef YATAIDON_HAS_DISCORD
            if (opt.IsObject() && opt.HasMember("path") && opt["path"] == "general/discord_rpc") {
                continue;
            }
#endif
            try {
                const auto t0 = std::chrono::steady_clock::now();
                options.push_back(make_option_box(it->value));
                // Z-DON: a row that is slow to build (a device list, a file scan) is named in the log
                if (const double ms =
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                    ms > 100.0) {
                    spdlog::warn("Settings: the row '{}' took {:.0f} ms to build", it->name.GetString(), ms);
                }
            } catch (const std::exception& e) {
                spdlog::warn("Skipping option '{}': {}", it->name.GetString(), e.what());
                continue;
            }
            // Z-DON: Calibrate is its own row right after the audio offset row.
            if (dynamic_cast<AudioOffsetOptionBox*>(options.back().get())) {
                options.push_back(std::make_unique<CalibrateOptionBox>(
                    settings_builtin_text("calibrate_name"), settings_builtin_text("calibrate_desc"),
                    it->value["path"].GetString(), Screens::INPUT_CALI));
            }
            if (dynamic_cast<KeybindOptionBox*>(options.back().get()) ||
                dynamic_cast<KeyBindControllerOptionBox*>(options.back().get())) {
                bind_paths.emplace_back(it->value["path"].GetString());
            }
        }
    }
    if (!bind_paths.empty()) {
        options.push_back(std::make_unique<ResetBindingsOptionBox>(
            settings_builtin_text("reset_name"), settings_builtin_text("reset_desc"), std::move(bind_paths)));
    }
}

SettingsBox::~SettingsBox() = default;

void SettingsBox::set_y(float new_y) {
    y = new_y;
    start_position = new_y;
    target_position = std::numeric_limits<float>::infinity();
}

void SettingsBox::set_box_count(int box_count) {
    if (box_count <= 0) {
        return;
    }
    wrap_bottom = wrap_top() + box_count * box_step();
}

bool SettingsBox::contains(Vec2 world) const {
    return t_box && world.x >= x + t_box->x[0] && world.x < right() && world.y >= y + t_box->y[0] &&
           world.y < y + t_box->y[0] + t_box->y2[0];
}

void SettingsBox::scroll_by(float dy) {
    const float ring = wrap_bottom - wrap_top();
    const float low = wrap_top() - box_step();
    y = low + std::fmod(std::fmod(y + dy - low, ring) + ring, ring);
    start_position = y;
    target_position = y;
}

bool SettingsBox::can_move() const {
    return y == target_position || std::isinf(target_position);
}

bool SettingsBox::move_left() {
    if (!can_move()) {
        return false;
    }
    move_anim->start();
    direction = 1;
    start_position = y;
    target_position = y + box_step() * direction;
    if (target_position >= wrap_bottom) {
        target_position = wrap_top() + (target_position - wrap_bottom);
    }
    return true;
}

bool SettingsBox::move_right() {
    if (!can_move()) {
        return false;
    }
    move_anim->start();
    direction = -1;
    start_position = y;
    target_position = y + box_step() * direction;
    if (target_position < wrap_top()) {
        target_position = wrap_bottom + (target_position - wrap_top());
    }
    return true;
}

bool SettingsBox::move_option_left() {
    if (!options.empty() && options[option_index]->is_highlighted) {
        options[option_index]->move_left();
        return true;
    }
    if (option_index == 0) {
        in_box = false;
        return false;
    }
    option_index--;
    return true;
}

void SettingsBox::move_option_right() {
    if (options.empty()) {
        return;
    }
    if (options[option_index]->is_highlighted) {
        options[option_index]->move_right();
    } else {
        option_index = std::min(option_index + 1, static_cast<int>(options.size()) - 1);
    }
}

void SettingsBox::select_option() {
    if (options.empty()) {
        return;
    }
    options[option_index]->is_highlighted = !options[option_index]->is_highlighted;
    if (options[option_index]->needs_text_input()) {
        set_keyboard_visible(options[option_index]->is_highlighted, options[option_index]->text_input_value());
    }
    options[option_index]->confirm();
    if (options[option_index]->reload_siblings) {
        options[option_index]->reload_siblings = false;
        for (auto& opt : options) {
            opt->reload();
        }
    }
}

bool SettingsBox::take_capture_done() {
    bool done = false;
    for (auto& opt : options) {
        done = done || opt->capture_done;
        opt->capture_done = false;
    }
    return done;
}

bool SettingsBox::adjusting_number() const {
    return !options.empty() && options[option_index]->is_highlighted && options[option_index]->repeats_on_hold();
}

BoxTap SettingsBox::tap(Vec2 world) {
    if (options.empty()) {
        return BoxTap::None;
    }
    BaseOptionBox& opt = *options[option_index];
    switch (opt.tap(world)) {
    case OptionTap::Select:
        select_option();
        return BoxTap::None;
    case OptionTap::Handled:
        return BoxTap::None;
    case OptionTap::None:
        break;
    }
    if (opt.is_highlighted) {
        world.x < opt.value_center_x() ? opt.move_left() : opt.move_right();
        return BoxTap::None;
    }
    const float pad = ARROW_TAP_PAD_BASE * tex.screen_scale;
    if (texture_hit(t_blue_arrow, 0, world, pad)) {
        return BoxTap::Left;
    }
    if (option_index != std::ssize(options) - 1 && texture_hit(t_blue_arrow, 1, world, pad)) {
        return BoxTap::Right;
    }
    return BoxTap::None;
}

bool SettingsBox::scroll_option(float dy) {
    return !options.empty() && options[option_index]->is_highlighted && options[option_index]->scroll(dy);
}

bool SettingsBox::editing_text() const {
    return !options.empty() && options[option_index]->is_highlighted && options[option_index]->needs_text_input();
}

// Any option capturing input (text, keybind, value list) owns the back key.
bool SettingsBox::editing() const {
    return !options.empty() && options[option_index]->is_highlighted;
}

void SettingsBox::select() {
    in_box = true;
}

std::optional<Screens> SettingsBox::pending_screen_change() {
    for (auto& opt : options) {
        if (auto screen = opt->take_screen_change()) {
            return screen;
        }
        if (opt->wants_screen_change) {
            opt->wants_screen_change = false;
            return opt->pending_screen;
        }
    }
    return std::nullopt;
}

void SettingsBox::update(double current_time_ms, bool selected) {
    is_selected = selected;
    blue_arrow_fade->update(current_time_ms);
    blue_arrow_move->update(current_time_ms);
    move_anim->update(current_time_ms);

    if (move_anim->is_finished) {
        y = target_position;
    } else {
        y = start_position + move_anim->attribute * direction;
    }
    for (auto& opt : options) {
        opt->update(current_time_ms);
    }
}

void SettingsBox::draw_text() const {
    if (!t_box) {
        return;
    }
    float text_x = x + t_box->x[0] + (t_box->x2[0] / 2.0f) - (label->width / 2.0f);
    float text_y = y + t_box->y[0] + (t_box->y2[0] / 2.0f) - (label->height / 2.0f);

    if (!is_selected && box_name == "exit") {
        label->draw({.color = Color::RED, .x = text_x, .y = text_y});
    } else {
        label->draw({.x = text_x, .y = text_y});
    }
}

void SettingsBox::add_click_areas(float selected_y, float pitch, int id) const {
    if (!t_box || t_box->x.empty() || t_box->x2.empty()) {
        return;
    }
    if (!in_box) {
        const int steps = pitch > 0 ? static_cast<int>(std::lround((y - selected_y) / pitch)) : 0;
        zdon_mouse::add_area(x + t_box->x[0], y + t_box->y[0], t_box->x2[0], t_box->y2[0], steps, id);
        return;
    }
    if (options.empty()) {
        return;
    }
    const BaseOptionBox& option = *options[option_index];
    if (option.is_highlighted) {
        // a value being changed: a click confirms it (as a don), but a binding capture or a text field takes no
        // click at all (it would bind the click's press, or end the typing)
        if (option.captures_input() || option.needs_text_input()) {
            zdon_mouse::add_area(0, 0, tex.screen_width, tex.screen_height, zdon_mouse::kSwallow);
        }
        return;
    }
    // an option shown: a click outside it leaves the box (kat left past the first option, as the drum leaves it;
    // the back key would leave the settings), on it opens it, on an arrow goes to the next option
    zdon_mouse::add_area(0, 0, tex.screen_width, tex.screen_height, -(option_index + 1));
    if (!t_blue_arrow || t_blue_arrow->x2.empty() || t_blue_arrow->x.size() < 2 || t_blue_arrow->y.empty()) {
        return;
    }
    // the arrows are small: a margin around each
    const float pad = 24.0f * tex.screen_scale;
    auto arrow = [&](size_t i, float dx, int steps) {
        if (i < t_blue_arrow->x.size() && i < t_blue_arrow->x2.size() && i < t_blue_arrow->y.size() &&
            i < t_blue_arrow->y2.size()) {
            zdon_mouse::add_area(t_blue_arrow->x[i] + dx - pad, t_blue_arrow->y[i] - pad, t_blue_arrow->x2[i] + 2 * pad,
                                 t_blue_arrow->y2[i] + 2 * pad, steps);
        }
    };
    const float move = blue_arrow_move ? static_cast<float>(blue_arrow_move->attribute) : 0.0f;
    // the option's panel: between the arrows, about their height and a little more
    const float panel_x = t_blue_arrow->x[0] + t_blue_arrow->x2[0];
    const float panel_w = t_blue_arrow->x[1] - panel_x;
    zdon_mouse::add_area(panel_x, t_blue_arrow->y[0] - 50 * tex.screen_scale, panel_w,
                         t_blue_arrow->y2[0] + 150 * tex.screen_scale, 0);
    arrow(0, -move, -1);
    if (option_index != std::ssize(options) - 1) {
        arrow(1, move, 1);
    }
}

void SettingsBox::draw() {
    tex.draw_texture(t_box, {.x = x, .y = y});
    if (is_selected) {
        tex.draw_texture(t_box_highlight, {.x = x, .y = y});
    }
    if (in_box && !options.empty()) {
        options[option_index]->draw();
        if (!options[option_index]->is_highlighted) {
            tex.draw_texture(
                t_blue_arrow,
                {.x = -static_cast<float>(blue_arrow_move->attribute), .fade = blue_arrow_fade->attribute, .index = 0});
            if (option_index != std::ssize(options) - 1) {
                tex.draw_texture(t_blue_arrow, {.mirror = Mirror::HORIZONTAL,
                                                .x = static_cast<float>(blue_arrow_move->attribute),
                                                .fade = blue_arrow_fade->attribute,
                                                .index = 1});
            }
        }
    }
    draw_text();
}

void SettingsBox::draw_overlay() {
    if (in_box && !options.empty()) {
        options[option_index]->draw_overlay();
    }
}
