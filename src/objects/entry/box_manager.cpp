#include "box_manager.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include "../../libs/gfx/text.h"
#include "../../libs/global_data.h"
#include "../../libs/network/online_socket.h"
#include "../../libs/network/zdon_update.h"
#include "../game/zdon_ai.h"
#include "../global/zdon_hud.h"
#include "zdon_outfit_menu.h"

static constexpr int ENTRY_FADE_OUT_ANIM_ID = 9;

BoxManager::BoxManager(bool two_player) : is_2p(two_player) {
    if (!global_data.config) {
        throw std::runtime_error("BoxManager: global_data.config not initialized");
    }

    fade_out = tex.require_animation<FadeAnimation>(ENTRY_FADE_OUT_ANIM_ID);

    if (!tex.options[SCO::DISABLE_WAIWAI]) {
        waiwai_label = font_manager.get_text_label("entry_waiwai");
    }
    build_board_list();
}

bool BoxManager::waiwai_replaces_game() const {
    const auto is_guest = [](const std::string& code) {
        return code.empty() || code == "0" || code == "1" || is_guest_id(code);
    };
    const auto& network = global_data.config->network;
    return is_2p && !waiwai_label.empty() && is_guest(network.access_code_1) && is_guest(network.access_code_2);
}

void BoxManager::build_board_list() {
    int font_size = tex.get_skin_config(SC::ENTRY_BOX_TEXT)->font_size;

    if (script_manager.lua) {
        (*script_manager.lua)["__hss_entry_reset"] = true;
    }

    boxes.clear();
    box_locations.clear();
    access_code_board = false;

    guest_board = guests_only(is_2p);
    online_board = OnlineSocket::available();
    dan_box_index = (dan_available && !is_2p && !guest_board) ? 1 : -1;

    waiwai_board = waiwai_replaces_game();
    // Z-DON: beside the normal game, not in its place (upstream's way back to it, the Waiwai Normal folder, comes
    // from a song loader Z-DON does not use: two players without accounts could not play normally)
    box_locations = {Screens::SONG_SELECT};
    boxes.push_back(std::make_unique<Box>(font_manager.get_text_label("entry_game"), font_size, Screens::SONG_SELECT));
    if (waiwai_board) {
        box_locations.push_back(Screens::WAIWAI_SONG_SELECT);
        boxes.push_back(std::make_unique<Box>(waiwai_label, font_size, Screens::WAIWAI_SONG_SELECT));
    }
    if (dan_box_index >= 0) {
        box_locations.push_back(Screens::DAN_SELECT);
        boxes.push_back(std::make_unique<Box>(dan_text, font_size, Screens::DAN_SELECT));
    }
    for (auto [screen, sc] :
         {std::pair{Screens::PRACTICE_SELECT, "entry_practice"},
          std::pair{Screens::AI_SELECT, "entry_ai_battle"},       // AI battle (no label in the skin: no board)
          std::pair{Screens::BATTLE_SELECT, "entry_enso_battle"}, // upstream enso battle (skin script needed)
          std::pair{Screens::RECORD_SELECT, "entry_record"},      // Z-DON recording mode (same)
          std::pair{Screens::ONLINE_SELECT, "entry_online"},      // Z-DON online battle (built-in label without one)
          std::pair{Screens::ENTRY, "entry_costume"}, std::pair{Screens::REWARD_SHOP, "entry_shop"},
          std::pair{Screens::SETTINGS, "entry_settings"}}) {
        // guests only get the normal game and costumes
        if (guest_board && screen != Screens::ENTRY) {
            continue;
        }
        // no script, no shop board
        if (screen == Screens::REWARD_SHOP &&
            (tex.options[SCO::DISABLE_REWARD_SHOP] || !script_manager.has_lua_script("reward_shop"))) {
            continue;
        }
        // merge 0ed42ec: upstream shows the AI board only when the skin has its ai_support_menu script. Without it
        // (or with an inherited one, zdon_ai_upstream) the board opens Z-DON's AI battle (the screen factory in
        // YataiDON.cpp picks ZdonAiSongSelectScreen), so the label alone decides, as before.
        // Z-DON keeps its own board order (practice first).
        // like the dan board: a skin that blanks the board's text leaves the board out
        // Z-DON online battle: needs a server; a skin without the label gets the built-in one
        // (upstream's online battle board, OnlineSocket, shows the board too when the skin has ai_section_result)
        if (screen == Screens::ONLINE_SELECT && zdon_update::server_base().empty() &&
            !(online_board && script_manager.has_lua_script("ai_section_result"))) {
            continue;
        }
        if (screen == Screens::BATTLE_SELECT &&
            (tex.options[SCO::DISABLE_ENSO_BATTLE] || !script_manager.has_lua_script("enso_battle"))) {
            continue;
        }
        std::string label = screen == Screens::ONLINE_SELECT && font_manager.get_text_info(sc) == nullptr
                                ? zhud::text("online_mode")
                                : font_manager.get_text_label(sc);
        if (label.empty()) {
            continue;
        }
        // no 3D characters: nothing to dress up, so no costume board (Z-DON: unless the skin has 2D outfits)
        if (screen == Screens::ENTRY && tex.options[SCO::DISABLE_CHARA_3D] && zdon_outfit_count() == 0) {
            continue;
        }
        box_locations.push_back(screen);
        if (screen == Screens::SETTINGS && global_data.config->network.guest_mode) {
            access_code_board = true;
            boxes.push_back(std::make_unique<Box>("Access Code", font_size, screen, "entry_access_code"));
            continue;
        }
        boxes.push_back(std::make_unique<Box>(label, font_size, screen));
    }

    num_boxes = boxes.size();

    // Z-DON: a skin that lays the list out itself (its EntryBox takes the reset above) shows every board: paging
    // left out the seventh and gave the boards another order than the skin's
    const bool own_list =
        script_manager.lua && !(*script_manager.lua)["__hss_entry_reset"].get<sol::optional<bool>>().value_or(true);
    page_size = own_list ? std::max(num_boxes, 1) : MAX_VISIBLE;

    // Settings never goes past the first page
    const auto settings = std::ranges::find(box_locations, Screens::SETTINGS) - box_locations.begin();
    if (settings < num_boxes && settings >= page_size) {
        std::rotate(box_locations.begin() + page_size - 1, box_locations.begin() + settings,
                    box_locations.begin() + settings + 1);
        std::rotate(boxes.begin() + page_size - 1, boxes.begin() + settings, boxes.begin() + settings + 1);
    }
    first_visible = 0;
    scroll_x = 0;

    if (is_2p) {
        for (int i = 0; i < num_boxes; i++) {
            if (box_locations[i] == Screens::SONG_SELECT) {
                boxes[i]->location = Screens::SONG_SELECT_2P;
            }
        }
    }

    float spacing_x = tex.get_skin_config(SC::ENTRY_BOX_SPACING)->x;
    float spacing_y = tex.get_skin_config(SC::ENTRY_BOX_SPACING)->y;
    is_vertical = spacing_y > 0;

    if (is_vertical) {
        float step = spacing_y;
        float total_height = (num_boxes - 1) * step;
        float start_y = tex.screen_height / 2.0f - total_height / 2.0f;
        float center_x = tex.screen_width / 2.0f - tex.textures["mode_select/box_highlight_center"]->width / 2.0f;

        for (int i = 0; i < num_boxes; i++) {
            boxes[i]->set_positions(center_x, start_y + i * step);
            if (i > 0) {
                boxes[i]->move_down();
            }
        }
    } else {
        float box_width = boxes[0]->width;
        box_pitch = box_width + spacing_x;
        const int shown = std::min(num_boxes, page_size);
        float total_width = shown * box_width + (shown - 1) * spacing_x;
        float start_x = tex.screen_width / 2.0f - total_width / 2.0f;

        for (int i = 0; i < num_boxes; i++) {
            boxes[i]->set_positions(start_x + i * (box_width + spacing_x));
            if (i > 0) {
                boxes[i]->move_right();
            }
        }
    }
}

bool BoxManager::check_board_list_change() const {
    return (dan_available && !is_2p && !guests_only(is_2p)) != (dan_box_index >= 0) ||
           waiwai_replaces_game() != waiwai_board || guests_only(is_2p) != guest_board ||
           OnlineSocket::available() != online_board ||
           (global_data.config->network.guest_mode != access_code_board &&
            std::ranges::contains(box_locations, Screens::SETTINGS));
}

void BoxManager::change_board_list() {
    build_board_list();
    selected_box_index = 0;
    target_box_index = -1;
}

std::optional<int> BoxManager::box_at(Vec2 world) {
    for (int i = 0; i < num_boxes; i++) {
        if (is_visible(i) && boxes[i]->contains(world, is_vertical)) {
            return i;
        }
    }
    return std::nullopt;
}

// practice, the AI battle, the enso battle and recording have no 2P mode: with two players in, their boards are
// greyed out
bool BoxManager::is_disabled(int index) const {
    const Screens l = boxes[index]->location;
    return is_2p && (l == Screens::PRACTICE_SELECT || l == Screens::AI_SELECT || l == Screens::BATTLE_SELECT ||
                     l == Screens::RECORD_SELECT || l == Screens::ONLINE_SELECT);
}

bool BoxManager::selection_allowed() const {
    return !is_disabled(selected_box_index) && !(is_2p && boxes[selected_box_index]->location == Screens::DAN_SELECT);
}

void BoxManager::select_box() {
    const Screens location = boxes[selected_box_index]->location;
    if (location == Screens::PRACTICE_SELECT) {
        bncoin_request = true;
        return;
    }
    if (location == Screens::REWARD_SHOP) {
        shop_request = true;
        return;
    }
    if (location == Screens::SETTINGS && access_code_board) {
        access_code_request = true;
        return;
    }
    if (!selection_allowed()) {
        audio.play_sound("kat", VolumePreset::HITSOUND);
        return;
    }
    if (location == Screens::SONG_SELECT) {
        audio.play_sound("mode_game", VolumePreset::VOICE);
    } else if (location == Screens::AI_SELECT && zdon_ai_upstream()) {
        // upstream's mode voice (Green's Sounds/entry/mode_ai.ogg); a child skin inherits the file, but Z-DON's AI
        // battle has its own voice timing, so it stays silent there as before
        audio.play_sound("mode_ai", VolumePreset::VOICE);
    } else if (location == Screens::BATTLE_SELECT) {
        audio.play_sound("mode_battle", VolumePreset::VOICE);
    }
    fade_out->start();
}

void BoxManager::start_selected() {
    fade_out->start();
}

bool BoxManager::is_box_selected() const {
    return fade_out->is_started;
}

bool BoxManager::is_finished() const {
    return fade_out->is_finished;
}

bool BoxManager::is_costume_box() const {
    return boxes[selected_box_index]->location == Screens::ENTRY;
}

void BoxManager::open_costume_menu(PlayerNum player_num) {
    costume_menu_open = true;
    opening_player = player_num;
}

Screens BoxManager::selected_box() const {
    return boxes[selected_box_index]->location;
}

void BoxManager::scroll_to_selection() {
    if (is_vertical) {
        return;
    }
    if (selected_box_index < first_visible) {
        first_visible = selected_box_index;
    } else if (selected_box_index >= first_visible + page_size) {
        first_visible = selected_box_index - page_size + 1;
    }
}

bool BoxManager::is_visible(int index) const {
    if (is_vertical || box_pitch <= 0) {
        return true;
    }
    const float pos = scroll_x / box_pitch;
    return index > pos - 1 && index < pos + page_size;
}

void BoxManager::move_left() {
    int prev_selection = selected_box_index;
    if (boxes[prev_selection]->move->is_started && !boxes[prev_selection]->move->is_finished) {
        return;
    }
    selected_box_index = std::max(0, selected_box_index - 1);
    if (prev_selection == selected_box_index) {
        return;
    }
    scroll_to_selection();
    if (is_vertical) {
        boxes[selected_box_index + 1]->move_down();
        boxes[selected_box_index]->move_down();
    } else {
        boxes[selected_box_index + 1]->move_right();
        boxes[selected_box_index]->move_right();
    }
}

void BoxManager::move_right() {
    int prev_selection = selected_box_index;
    if (boxes[prev_selection]->move->is_started && !boxes[prev_selection]->move->is_finished) {
        return;
    }
    selected_box_index = std::min(num_boxes - 1, selected_box_index + 1);
    if (prev_selection == selected_box_index) {
        return;
    }
    scroll_to_selection();
    if (is_vertical) {
        boxes[selected_box_index - 1]->move_up();
        boxes[selected_box_index]->move_up();
    } else {
        if (selected_box_index != 0) {
            boxes[selected_box_index - 1]->move_left();
        }
        boxes[selected_box_index]->move_left();
    }
}

void BoxManager::update(double current_time_ms, bool two_player) {
    this->is_2p = two_player;
    if (!fade_out->is_started && check_board_list_change()) {
        change_board_list();
    }
    for (int i = 0; i < num_boxes; i++) {
        if (box_locations[i] == Screens::SONG_SELECT) {
            boxes[i]->location = this->is_2p ? Screens::SONG_SELECT_2P : Screens::SONG_SELECT;
        }
    }
    fade_out->update(current_time_ms);
    if (target_box_index == selected_box_index || fade_out->is_started) {
        target_box_index = -1;
    } else if (target_box_index >= 0) {
        target_box_index > selected_box_index ? move_right() : move_left();
    }
    const float dt = static_cast<float>(std::clamp(current_time_ms - last_update_ms, 0.0, 100.0));
    last_update_ms = current_time_ms;
    const float target_scroll = first_visible * box_pitch;
    scroll_x += (target_scroll - scroll_x) * (1.0f - std::exp(-dt / 60.0f));
    if (std::abs(target_scroll - scroll_x) < 0.5f) {
        scroll_x = target_scroll;
    }
    for (int i = 0; i < num_boxes; i++) {
        boxes[i]->scroll_x = scroll_x;
        boxes[i]->update(current_time_ms, i == selected_box_index);
    }
}

void BoxManager::draw() {
    for (int i = 0; i < num_boxes; i++) {
        if (!is_visible(i)) {
            continue;
        }
        boxes[i]->draw(fade_out->attribute, i > 0, i < num_boxes - 1, is_disabled(i));
    }
}
