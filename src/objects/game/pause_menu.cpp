#include "pause_menu.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "../../libs/audio/audio.h"
#include "../../libs/gfx/texture.h"
#include "../../libs/global_data.h"
#include "../../libs/input/input.h"

namespace {

    // built-in texts, for skins without pause_menu_* (or practice menu) keys
    const std::map<std::string, std::map<std::string, std::string>>& builtin_texts() {
        static const std::map<std::string, std::map<std::string, std::string>> t = {
            {"pause_menu_title", {{"en", "Paused"}, {"ja", "一時停止中"}, {"zh", "暫停中"}, {"ko", "일시 정지"}}},
            {"pause_menu_resume", {{"en", "Resume"}, {"ja", "演奏にもどる"}, {"zh", "繼續演奏"}, {"ko", "계속 연주"}}},
            {"pause_menu_restart",
             {{"en", "From the Top"}, {"ja", "最初から演奏"}, {"zh", "從頭演奏"}, {"ko", "처음부터 연주"}}},
            {"pause_menu_back",
             {{"en", "Another Song"}, {"ja", "ほかの曲を演奏"}, {"zh", "選其他歌曲"}, {"ko", "다른 곡 연주"}}},
            {"pause_menu_modes",
             {{"en", "Switch Mode"}, {"ja", "モード変更"}, {"zh", "切換模式"}, {"ko", "모드 변경"}}},
            {"pause_menu_return", {{"en", "Return"}, {"ja", "もどる"}, {"zh", "返回"}, {"ko", "돌아가기"}}},
        };
        return t;
    }

    // the skin's own text for key, else the practice menu's text for the same action, else built in
    std::string menu_text(const std::string& key, const char* practice_key, const std::string& lang) {
        std::string s = tex.skin_text(key, lang);
        if (s.empty() && practice_key) {
            s = tex.skin_text(practice_key, lang);
        }
        if (!s.empty()) {
            return s;
        }
        const auto& t = builtin_texts().at(key);
        auto it = t.find(lang);
        return it != t.end() ? it->second : t.at("en");
    }

    TextureObject* sprite(const char* name) {
        return tex.has_texture(name) ? tex.get_texture(name) : nullptr;
    }

    // draws t with its top left at (x, y) (texture.json positions are offsets the draw adds)
    void draw_at(TextureObject* t, float x, float y) {
        tex.draw_texture(t, {.x = x - static_cast<float>(t->x[0]), .y = y - static_cast<float>(t->y[0])});
    }

} // namespace

void PauseMenu::init_textures() {
    fn_draw = {};
    if (load("PauseMenu", "pause_menu")) {
        fn_draw = lua_object["draw"];
    }
}

void PauseMenu::unload() {
    fn_draw = {};
    lua_object = sol::table();
}

void PauseMenu::reopen(double now_ms) {
    // Z-DON: drum presses still buffered are not meant for the menu. With auto play no player reads the drum keys,
    // so a press made during the song waited here and moved or confirmed the menu the moment it opened.
    clear_input_buffers();
    if (!pause_start) {
        pause_start = now_ms;
    }
    open = true;
    in_modes = false;
    opened_ms = now_ms;
    countdown_start.reset();
    index = 0;
    texts_dirty = true;
}

void PauseMenu::open_menu(double now_ms, std::vector<Mode> available_modes) {
    modes = std::move(available_modes);
    reopen(now_ms);
}

void PauseMenu::reset() {
    open = false;
    in_modes = false;
    countdown_start.reset();
    pause_start.reset();
    index = 0;
    texts_dirty = true;
}

bool PauseMenu::has_enabled_mode() const {
    return std::ranges::any_of(modes, [](const Mode& m) { return m.enabled; });
}

int PauseMenu::row_count() const {
    if (in_modes) {
        return static_cast<int>(modes.size()) + 1; // + the back row
    }
    return has_enabled_mode() ? 4 : 3;
}

PauseMenu::Row PauseMenu::row_at(int i) const {
    switch (i) {
    case 0:
        return Row::RESUME;
    case 1:
        return Row::RESTART;
    case 2:
        return has_enabled_mode() ? Row::MODES : Row::BACK;
    default:
        return Row::BACK;
    }
}

void PauseMenu::step(bool down) {
    const int count = row_count();
    index = ((index + (down ? 1 : -1)) % count + count) % count;
}

// leaves the mode list; false when already on the main rows
bool PauseMenu::back() {
    if (!in_modes) {
        return false;
    }
    in_modes = false;
    index = 2;
    texts_dirty = true;
    return true;
}

PauseMenu::Action PauseMenu::confirm() {
    if (in_modes) {
        if (index == static_cast<int>(modes.size())) {
            back();
            return Action::NONE;
        }
        if (!modes[index].enabled) {
            return Action::NONE;
        }
        chosen_mode = modes[index].screen;
        return Action::SWITCH_MODE;
    }
    switch (row_at(index)) {
    case Row::RESTART:
        return Action::RESTART;
    case Row::MODES:
        in_modes = true;
        index = 0;
        texts_dirty = true;
        return Action::NONE;
    case Row::BACK:
        return Action::BACK;
    default:
        return Action::RESUME;
    }
}

PauseMenu::Action PauseMenu::update(double now_ms) {
    const auto& keys = global_data.config->keys;
    if (counting()) {
        if (check_key_pressed(keys.back_key) || check_key_pressed(keys.pause_key)) {
            reopen(now_ms); // pause again
            return Action::NONE;
        }
        if (now_ms - *countdown_start >= kCountdownMs) {
            countdown_start.reset(); // the caller reads paused_ms, then resets
            return Action::RESUME;
        }
        return Action::NONE;
    }
    if (!open) {
        return Action::NONE;
    }
    if (check_key_pressed(keys.back_key) || check_key_pressed(keys.pause_key)) {
        if (!back()) {
            countdown_start = now_ms;
        }
        return Action::NONE;
    }
    const bool left = menu_left_pressed();
    const bool right = menu_right_pressed();
    if (left != right) {
        audio.play_sound("kat", VolumePreset::HITSOUND);
        step(right);
    }
    if (menu_confirm_pressed()) {
        audio.play_sound("don", VolumePreset::HITSOUND);
        switch (confirm()) {
        case Action::RESUME:
            countdown_start = now_ms;
            break;
        case Action::RESTART:
            reset();
            return Action::RESTART;
        case Action::BACK:
            reset();
            return Action::BACK;
        case Action::SWITCH_MODE:
            return Action::SWITCH_MODE; // the caller resets after reading chosen_mode
        default:
            break;
        }
    }
    return Action::NONE;
}

void PauseMenu::make_texts() {
    const std::string& l = global_data.config->general.language;
    if (title && lang == l && !texts_dirty) {
        return;
    }
    const bool new_lang = lang != l;
    lang = l;
    texts_dirty = false;
    const float s = tex.screen_scale;
    if (!title || !digits[0] || new_lang) {
        title = std::make_unique<OutlinedText>(menu_text("pause_menu_title", nullptr, lang), static_cast<int>(44 * s),
                                               Color::WHITE, Color::BLACK, false);
        for (int i = 0; i < 3; ++i) {
            digits[i] = std::make_unique<OutlinedText>(std::to_string(i + 1), static_cast<int>(160 * s), Color::WHITE,
                                                       Color::BLACK, false, 8.0f);
        }
    }
    std::vector<std::string> labels;
    if (in_modes) {
        for (const Mode& m : modes) {
            labels.push_back(font_manager.get_text_label(m.label_key));
        }
        labels.push_back(menu_text("pause_menu_return", nullptr, lang));
    } else {
        const int n = row_count();
        for (int i = 0; i < n; ++i) {
            switch (row_at(i)) {
            case Row::RESUME:
                labels.push_back(menu_text("pause_menu_resume", nullptr, lang));
                break;
            case Row::RESTART:
                labels.push_back(menu_text("pause_menu_restart", "practice_menu_restart", lang));
                break;
            case Row::MODES:
                labels.push_back(menu_text("pause_menu_modes", nullptr, lang));
                break;
            case Row::BACK:
                labels.push_back(menu_text("pause_menu_back", "practice_menu_another_song", lang));
                break;
            }
        }
    }
    const int count = static_cast<int>(labels.size());
    TextureObject* button = sprite("practice/menu_button");
    // the buttons shrink their gaps to fit a row of four; a label too long for its button shrinks to fit
    const float max_w = (button ? static_cast<float>(button->x2[0]) : 212 * s) - 16 * s;
    rows.clear();
    for (int i = 0; i < count; ++i) {
        int fs = static_cast<int>(32 * s);
        auto t = std::make_unique<OutlinedText>(labels[i], fs, Color::WHITE, Color::BLACK, false);
        if (t->width > max_w) {
            fs = std::max(1, static_cast<int>(std::floor(fs * max_w / t->width)));
            t = std::make_unique<OutlinedText>(labels[i], fs, Color::WHITE, Color::BLACK, false);
        }
        rows.push_back(std::move(t));
    }
}

void PauseMenu::draw(double now_ms) {
    if (!active()) {
        return;
    }
    if (menu_open() && fn_draw.valid()) { // the skin draws the menu (upstream pause_menu.lua); the countdown stays ours
        std::vector<std::string> keys;
        std::vector<int> enabled;
        for (const Mode& m : modes) {
            keys.emplace_back(m.label_key);
            enabled.push_back(m.enabled);
        }
        call(fn_draw, "PauseMenu:draw", index, now_ms - opened_ms, in_modes, has_enabled_mode(), sol::as_table(keys),
             sol::as_table(enabled));
        return;
    }
    make_texts();
    const float w = static_cast<float>(tex.screen_width);
    const float h = static_cast<float>(tex.screen_height);
    const float s = tex.screen_scale;
    draw_rectangle(0, 0, tex.screen_width, tex.screen_height, fade(Color::BLACK, counting() ? 0.35f : 0.55f));

    if (counting()) {
        const double left = kCountdownMs - (now_ms - *countdown_start);
        const int n = std::clamp(static_cast<int>(std::ceil(left / (kCountdownMs / 3.0))), 1, 3);
        // each number pops in and fades over its third of the countdown
        const double phase = 1.0 - (left - (n - 1) * (kCountdownMs / 3.0)) / (kCountdownMs / 3.0);
        const float scale = 1.0f + 0.25f * static_cast<float>(std::max(0.0, 1.0 - phase * 4.0));
        const OutlinedText& d = *digits[n - 1];
        digits[n - 1]->draw({.scale = scale,
                             .x = (w - d.width * scale) / 2.0f,
                             .y = (h - d.height * scale) / 2.0f,
                             .fade = 1.0 - 0.6 * phase});
        return;
    }

    TextureObject* panel = sprite("practice/menu_panel");
    TextureObject* button = sprite("practice/menu_button");
    TextureObject* button_sel = sprite("practice/menu_button_selected");
    if (!button || !button_sel) {
        button = button_sel = nullptr;
    }
    const float pw = panel ? static_cast<float>(panel->x2[0]) : 940 * s;
    const float ph = panel ? static_cast<float>(panel->y2[0]) : 460 * s;
    const float px = (w - pw) / 2.0f;
    const float py = (h - ph) / 2.0f;
    if (panel) {
        draw_at(panel, px, py);
    } else {
        const Rect r{px, py, pw, ph};
        draw_rectangle(r, Color{24, 24, 32, 235});
        draw_rectangle_lines_ex(r, 4 * s, Color::WHITE);
    }
    title->draw({.x = px + (pw - title->width) / 2.0f, .y = py + ph * 0.2f});

    const int count = static_cast<int>(rows.size());
    const float bw = button ? static_cast<float>(button->x2[0]) : 212 * s;
    const float bh = button ? static_cast<float>(button->y2[0]) : 102 * s;
    float gap = 36 * s;
    if (count > 1) {
        gap = std::min(gap, (pw - 24 * s - static_cast<float>(count) * bw) / static_cast<float>(count - 1));
    }
    const float bx0 = px + (pw - (static_cast<float>(count) * bw + static_cast<float>(count - 1) * gap)) / 2.0f;
    const float by = py + ph * 0.55f;
    for (int i = 0; i < count; ++i) {
        const float bx = bx0 + static_cast<float>(i) * (bw + gap);
        const bool sel = i == index;
        const bool usable = !in_modes || i >= static_cast<int>(modes.size()) || modes[i].enabled;
        if (button) {
            draw_at(sel ? button_sel : button, bx, by);
        } else {
            const Rect r{bx, by, bw, bh};
            draw_rectangle(r, sel ? Color{232, 96, 40, 255} : Color{72, 72, 84, 255});
            draw_rectangle_lines_ex(r, 3 * s, sel ? Color::WHITE : Color::GRAY);
        }
        rows[i]->draw({.x = bx + (bw - rows[i]->width) / 2.0f,
                       .y = by + (bh - rows[i]->height) / 2.0f,
                       .fade = usable ? 1.0 : 0.4});
    }
}
