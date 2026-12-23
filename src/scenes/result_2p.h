#pragma once

#include "result.h"

class Result2PScreen : public ResultScreen {
private:
    bool zdon_bgm_pending = false; // the AI result BGM waits for skin_config zdon_ai_bgm_after_announce
    double zdon_bgm_at_ms = 0.0;
    int zdon_total_cue = 0;         // the play-all page: 1 = announce played, 2 = window sound played
    double zdon_reveal_at_ms = 0.0; // screen option ai_result_reveal_at_once: when the board's contents land
    void draw_online_result();      // Z-DON online battle: who won
    double online_seen_ms = -1e9;   // when the room was last asked for
    int online_request = -1;
    void keep_online_room(double now);

protected:
    std::optional<Screens> replay_screen() const override;
    bool zdon_two_boards() const override { return true; }

public:
    bool two_player_audio() const override { return true; }

    Result2PScreen() = default;

    void on_screen_start() override;
    std::optional<Screens> update() override;
    void draw() override; // Z-DON: the online battle's verdict line between the song title and the boards
};
