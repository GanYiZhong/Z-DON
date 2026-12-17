#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../../libs/file/script.h"
#include "../../libs/gfx/text.h"
#include "../../libs/screen.h"

// Z-DON: the pause menu of a normal song (GameScreen, Game2PScreen). Escape (back_key) or Space
// (pause_key) opens it; the screen freezes the song clock, the audio, the video and the notes while it
// is up. The rims move between Resume / Restart / [Switch mode] / Back to song select, a centre hit
// confirms, Escape or Space again resumes. Resume counts down 3-2-1 (kCountdownMs) before the song goes on;
// whatever was pressed while paused or counting down is dropped then (clear_input_buffers), so a pause never
// judges a note. [general] pause_menu = false keeps the old behaviour (Escape leaves the song at once).
//
// The look reuses the practice menu's skin sprites when the skin has them (practice/menu_panel,
// practice/menu_button, practice/menu_button_selected) and draws a plain panel
// otherwise; the texts come from the skin's text_config when it has pause_menu_* (or the practice
// menu's) keys, else from a small built-in table. No skin file is needed or changed.
//
// merge 1cd3844: upstream 5f369cc added its own pause menu, drawn by the skin's pause_menu.lua (PauseMenu:draw(index,
// elapsed_ms), rows Resume / Restart / Quit like Z-DON's). This one class does both: Z-DON's behaviour (countdown,
// [general] pause_menu, focus loss), and the menu drawn by that script when the skin has it, else by the code below.
// merge 4b83f067: upstream's mode switcher. The screen hands open_menu() the modes it can switch to; with one of them
// enabled a row "Switch mode" sits before Back (index 2, Back moves to 3) and opens the list of modes (+ a back row).
// The script gets the same extra arguments as upstream's (in_modes, has_modes, label keys, enabled flags).
class PauseMenu : public LuaScript {
public:
    enum class Action {
        NONE,
        RESUME, // the countdown has finished: play on
        RESTART,
        BACK,
        SWITCH_MODE // chosen_mode is the screen to go to
    };

    struct Mode {
        Screens screen;
        const char* label_key;
        bool enabled;
    };

    static constexpr double kCountdownMs = 1800.0; // 3, 2, 1: 600 ms each

    // true while the menu or its countdown is up (the song is held); upstream's screens test this
    bool open = false;
    int index = 0;
    Screens chosen_mode = Screens::GAME;

    bool active() const { return open; }
    bool menu_open() const { return open && !counting(); }
    bool counting() const { return countdown_start.has_value(); }
    // wall time the menu (and countdown) has held the song so far
    double paused_ms(double now_ms) const { return pause_start ? now_ms - *pause_start : 0.0; }

    // the skin's pause_menu.lua, when it has one (upstream skins)
    void init_textures();
    void unload();

    void open_menu(double now_ms, std::vector<Mode> available_modes = {});
    // one frame while active(): reads the drums / keys, runs the countdown
    Action update(double now_ms);
    void draw(double now_ms);
    void reset();
    void close() { reset(); } // upstream's name
    // leaves the mode list; false when already on the main rows
    bool back();

private:
    enum class Row {
        RESUME,
        RESTART,
        MODES,
        BACK
    };

    int row_count() const;
    bool has_enabled_mode() const;
    Row row_at(int i) const; // the main rows only
    void reopen(double now_ms);
    void make_texts();
    void step(bool down);
    Action confirm();

    std::vector<Mode> modes;
    bool in_modes = false;
    std::optional<double> pause_start;
    std::optional<double> countdown_start;
    std::string lang;
    bool texts_dirty = true;
    std::unique_ptr<OutlinedText> title;
    std::vector<std::unique_ptr<OutlinedText>> rows;
    std::array<std::unique_ptr<OutlinedText>, 3> digits;
    sol::protected_function fn_draw;
    double opened_ms = 0.0; // for the script: when the menu last opened
};
