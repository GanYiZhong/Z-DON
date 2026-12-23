#pragma once

#include <deque>

#include "../libs/gfx/text.h"
#include "../libs/screen.h"
#include "../objects/game/song_info.h"
#include "../objects/global/allnet_indicator.h"
#include "../objects/global/coin_overlay.h"
#include "../objects/result/background.h"
#include "../objects/result/fade_in.h"
#include "../objects/result/player.h"
#include "../objects/result/retry_message.h"

class ResultScreen : public Screen {
protected:
    std::string song_title;
    std::string song_subtitle; // empty when the chart hides it
    int song_number = 0;
    FadeAnimation* fade_out = nullptr;
    // after the fade out of a failed run: the revive message, then the retry mini-game
    std::optional<ResultRetryMessage> retry_message;
    bool retrying = false;
    int zdon_freeze_exit = 0; // Z-DON zdon_end_over_result: 1 = leaving for GAME_OVER with the frame held, 2 = go
    bool zdon_freeze_to_game_over() const;
    bool quitting = false;
    std::optional<Screens> credit_next; // credit_end_screen() result, chosen once per exit
    bool allow_retry = true;
    AllNetIcon allnet_indicator;
    CoinOverlay coin_overlay;

    std::optional<ResultBackground> background;
    std::optional<Texture> loading_graphic;
    double skipped_time = 0;
    static constexpr double kFrameMs = 1000.0 / 120.0;
    static constexpr double kEnableSkipMs = 100 * kFrameMs;
    static constexpr double kWaitEffectEndMs = 500 * kFrameMs;
    static constexpr double kWaitNextSceneMs = 500 * kFrameMs;
    static constexpr double kFastInputDelayMs = 250.0;
    static constexpr double kAutoNextSceneMs = 3600 * kFrameMs;
    double skip_enabled_ms = 0;
    std::deque<ResultPlayer> players;
    std::optional<FadeIn> fade_in;

    virtual void handle_input(double current_ms);

    virtual bool run_failed() const;
    virtual bool owns_back_key() const { return false; } // a result board reads it instead
    virtual Screens select_screen() const { return Screens::SONG_SELECT; }
    bool retry_pending() const;
    // Z-DON: the restart key plays the song again at once; the screen it starts (none: not in this mode)
    virtual std::optional<Screens> replay_screen() const { return Screens::GAME; }
    std::optional<Screens> replay_song();
    bool exiting() const;
    void begin_exit();
    void start_fade_out(); // the game over overlay instead when the credit ends there

    virtual double reveal_end_ms();
    void update_input_and_timeout(double current_ms);

    void update_players(double current_ms);
    void draw_players();
    void draw_overlay();
    void draw_unsaved_note() const; // Z-DON
    bool zdon_hist_open[3] = {};
    bool zdon_hist_auto[3] = {}; // Z-DON: opened by zdon_hist_auto_open, not touched: the screen still times out    //
                                 // Z-DON: the hit timing panel, by player
    double zdon_play_all_ms = 0; // Z-DON AI battle: when the play-all summary came up (0 = not yet)
    bool zdon_play_all_pending() const;
    bool zdon_hist_input(); // true: the input went to an AI battle cut-in page
    void zdon_draw_hist() const;
    void zdon_draw_new_best() const;                       // Z-DON: [general] zdon_new_best_chip
    virtual bool zdon_two_boards() const { return false; } // Z-DON: Result2PScreen

    void draw_song_info();
    Screens credit_end_screen();

public:
    TouchInput touch_input() const override { return TouchInput::SCREEN; }
    ResultScreen() : Screen("result") {}

    void on_screen_start() override;

    std::optional<Screens> update() override;

    Screens on_screen_end(Screens next_screen) override;

    void draw() override;
};
