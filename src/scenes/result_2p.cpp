#include "result_2p.h"

#include <algorithm>

#include "../libs/network/network.h"
#include "../libs/zdon_online.h"
#include "../objects/global/zdon_hud.h"

// Z-DON online battle: the server drops a player it has not heard from for 30 s, and the result screen may stay longer:
// ask for the room now and then, so the match goes on (the song select reads the answer that counts)
void Result2PScreen::keep_online_room(double now) {
    if (!zdon_online.live() || zdon_online.room.empty() || now - online_seen_ms < 5000.0) {
        return;
    }
    online_seen_ms = now;
    if (online_request >= 0) {
        network.forget_signed(online_request);
    }
    online_request = network.signed_request(
        "GET", "/match/state",
        {{"access_code", global_data.config->network.access_code_1}, {"code", zdon_online.room}, {"chat_since", "0"}});
}

void Result2PScreen::on_screen_start() {
    ResultScreen::on_screen_start();
    online_seen_ms = -1e9;
    online_request = -1;
    allow_retry = false;
    if (loading_graphic.has_value()) {
        unload_texture(loading_graphic.value());
        loading_graphic.reset();
    }
    background.emplace(PlayerNum::TWO_PLAYER, tex.screen_width);
    players.clear();
    players.emplace_back(PlayerNum::P1, true, false);
    players.emplace_back(PlayerNum::P2, true, true);
    fade_in.emplace(PlayerNum::TWO_PLAYER); // Z-DON: last, as in ResultScreen
    // Z-DON AI battle: this song joins the credit's (the play-all summary)
    if (global_data.zdon_ai.active && global_data.zdon_ai.finished) {
        const auto& b = global_data.zdon_ai;
        const auto& r = global_data.session_data[static_cast<int>(PlayerNum::P1)].result_data;
        GlobalData::ZdonAiSong song;
        song.title = global_data.session_data[static_cast<int>(PlayerNum::P1)].song_title;
        song.score = r.score;
        song.good = r.good;
        song.ok = r.ok;
        song.bad = r.bad;
        song.cleared = r.cleared;
        song.won = b.won;
        song.section_score = b.section_score;
        song.section_crown = b.crowns;
        global_data.zdon_ai_credit.push_back(std::move(song));
    }
    // Z-DON AI battle (AiResultMain.lua): bgm_airesult and the announce, when the skin has them
    // skin_config zdon_ai_bgm_after_announce x: the result BGM starts x ms after the announce (footage 0vjiSUv61i4
    // 4 battles and 0wD5kkcN5WA: Nijiiro 1810 ms with the announce at the screen start; Tl7g8XXXvAM: Green 4700 ms
    // with the announce at the fade, see zdon_ai_announce_at_fade)
    zdon_bgm_pending = false;
    zdon_total_cue = 0;
    zdon_reveal_at_ms = 0.0;
    if (global_data.zdon_ai.active && audio.has_sound("ai_bgm")) {
        audio.stop_sound("bgm");
        audio.set_sound_loop("ai_bgm", true);
        double after = 0.0;
        if (const auto it = tex.skin_config_by_name.find("zdon_ai_bgm_after_announce");
            it != tex.skin_config_by_name.end()) {
            after = it->second.x;
        }
        double announced = global_data.zdon_ai.announce_ms;
        global_data.zdon_ai.announce_ms = -1.0;
        if (announced < 0.0 && audio.has_sound("aivoice_announce")) {
            audio.play_sound("aivoice_announce", VolumePreset::VOICE);
            announced = get_current_ms();
        }
        if (after > 0.0 && announced >= 0.0 && get_current_ms() < announced + after) {
            zdon_bgm_pending = true;
            zdon_bgm_at_ms = announced + after;
        } else {
            audio.play_sound("ai_bgm", VolumePreset::MUSIC);
        }
    }
}

std::optional<Screens> Result2PScreen::replay_screen() const {
    if (zdon_online.active()) {
        return std::nullopt; // the other player would be left behind
    }
    return Screens::GAME_2P;
}

std::optional<Screens> Result2PScreen::update() {
    if (const auto failed_start = Screen::update()) {
        return failed_start;
    }
    double current_time = get_frame_ms();
    allnet_indicator.update(current_time);
    if (zdon_bgm_pending && current_time >= zdon_bgm_at_ms) {
        zdon_bgm_pending = false;
        audio.play_sound("ai_bgm", VolumePreset::MUSIC);
    }
    // the credit's play-all page: announce_total, then window_total 1.85 s later (footage 7ziYe-6YQ3U: 0.982 / 2.836)
    if (global_data.zdon_ai.play_all && zdon_play_all_ms > 0) {
        if (zdon_total_cue == 0) {
            zdon_total_cue = 1;
            if (audio.has_sound("aivoice_announce_total")) {
                audio.play_sound("aivoice_announce_total", VolumePreset::VOICE);
            }
        }
        if (zdon_total_cue == 1 && current_time >= zdon_play_all_ms + 1854.0) {
            zdon_total_cue = 2;
            if (audio.has_sound("ai_window_total")) {
                audio.play_sound("ai_window_total", VolumePreset::SOUND);
            }
        }
    }
    if (fade_in.has_value()) {
        fade_in->update(current_time);
    }
    // the arcade's AI result lands everything 2.13 s after the board is up (capture MBAZD6xA1D8: 163.83 -> 165.97)
    if (global_data.zdon_ai.active && tex.options[SCO::AI_RESULT_REVEAL_AT_ONCE] && fade_in.has_value() &&
        fade_in->is_finished()) {
        if (zdon_reveal_at_ms <= 0.0) {
            zdon_reveal_at_ms = current_time + 2130.0;
        }
        if (skipped_time == 0 && current_time >= zdon_reveal_at_ms) {
            skipped_time = current_time;
        }
    }
    update_players(current_time);
    keep_online_room(current_time);

    if (const auto again = replay_song()) {
        return again;
    }
    update_input_and_timeout(current_time);

    if (zdon_freeze_exit == 2) { // zdon_end_over_result: the held summary frame goes under the ending curtain
        zdon_freeze_exit = 0;
        global_data.zdon_ai.play_all = false;
        global_data.zdon_ai.active = false;
        global_data.credit.songs_played = 0;
        return on_screen_end(Screens::GAME_OVER);
    }
    if (zdon_freeze_exit == 1) {
        zdon_freeze_exit = 2;
    }

    if (fade_out) {
        fade_out->update(current_time);
        if (fade_out->is_finished) {
            // Z-DON AI battle: the credit's last song (limits.song_limit) ends the credit after play-all
            if (global_data.zdon_ai.play_all) {
                global_data.zdon_ai.play_all = false;
                global_data.zdon_ai.active = false;
                global_data.credit.songs_played = 0;
                return on_screen_end(Screens::GAME_OVER);
            }
            if (quitting || credit_next.has_value()) {
                return on_screen_end(credit_end_screen());
            }
            global_data.returned_from_result = true;
            // Z-DON AI battle: back to the AI song select
            if (zdon_online.active()) { // Z-DON online battle: back to the online mode
                return on_screen_end(Screens::ONLINE_SELECT);
            }
            return on_screen_end(global_data.zdon_ai.active ? Screens::AI_SELECT : Screens::SONG_SELECT_2P);
        }
    }
    return std::nullopt;
}

void Result2PScreen::draw() {
    if (background.has_value()) {
        background->draw();
    }
    draw_song_info();
    draw_players();
    draw_online_result();
    draw_overlay();
}

// Z-DON online battle: who won, one line between the song title and the boards (the higher score wins)
void Result2PScreen::draw_online_result() {
    if (!zdon_online.active()) {
        return;
    }
    const int mine = global_data.session_data[static_cast<int>(PlayerNum::P1)].result_data.score;
    int theirs = global_data.session_data[static_cast<int>(PlayerNum::P2)].result_data.score;
    const bool left = zdon_online.live() && zdon_online.opp_left && !zdon_online.opp_final;
    if (left) {
        theirs = -1; // the opponent left before the end: a win
    }
    int mine_rank = mine; // a surrender decides the song, whatever the scores
    if (zdon_online.surrender == 1) {
        mine_rank = -1;
        theirs = 0;
    } else if (zdon_online.surrender == 2) {
        mine_rank = 1;
        theirs = 0;
    }
    const char* key = mine_rank > theirs ? "online_win" : mine_rank < theirs ? "online_lose" : "online_draw";
    const Color color = mine_rank > theirs   ? Color{255, 214, 90, 255}
                        : mine_rank < theirs ? Color{150, 190, 255, 255}
                                             : Color{230, 230, 230, 255};
    const float u = tex.screen_width / 1920.0f;
    OutlinedText& head = zhud::label(zhud::text(key), 32, color);
    OutlinedText& sub = zhud::label(zdon_online.surrender == 1   ? zhud::text("online_you_surrendered")
                                    : zdon_online.surrender == 2 ? zhud::text("online_opp_surrendered")
                                    : left ? zhud::text("online_opp_left")
                                           : zhud::text("online_vs", zdon_online.opponent.username),
                                    24);
    const float gap = 28 * u;
    const float w = head.width + gap + sub.width + 48 * u;
    const float h = std::max(head.height, sub.height) + 10 * u;
    const float x = (tex.screen_width - w) / 2.0f;
    const float y = 118 * u;
    zhud::panel(x, y, w, h, 0.88f, fade(color, 0.8f));
    head.draw({.x = x + 24 * u, .y = y + (h - head.height) / 2.0f});
    sub.draw({.x = x + 24 * u + head.width + gap, .y = y + (h - sub.height) / 2.0f});
}
