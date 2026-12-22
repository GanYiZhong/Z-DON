#pragma once

#include <string_view>

#include "config.h"

// Z-DON's own persisted fields, in the shape of config_fields.h's table (that header calls this one at the end of its
// own, so loading, saving and the settings' lookup see both). The flag after each field is the same: true = the
// settings screen may reach it by path. A new Z-DON field goes here, not into upstream's table.
//
// Not here (handled by their callers): general/language and zdon_language_auto (config.cpp: the system's language,
// the settings' "auto"), the keys, the drum bindings, usio and the paths.
template<class ConfigType, class Visitor>
void visit_zdon_config_fields(ConfigType& config, Visitor&& visit) {
    auto section = [&](std::string_view name, auto& values, auto fields) {
        fields(
            [&](std::string_view key, auto member, bool setting = true) { visit(name, key, values.*member, setting); });
    };

    section("general", config.general, [](auto field) {
        field("zdon_hit_timing", &GeneralConfig::zdon_hit_timing);
        field("zdon_song_progress", &GeneralConfig::zdon_song_progress);
        field("zdon_hit_timing_show", &GeneralConfig::zdon_hit_timing_show);
        field("zdon_sort_filter", &GeneralConfig::zdon_sort_filter);
        field("zdon_practice_loop", &GeneralConfig::zdon_practice_loop);
        field("zdon_early_hitsound", &GeneralConfig::zdon_early_hitsound, false);
        field("zdon_press_time_judge", &GeneralConfig::zdon_press_time_judge, false);
        field("zdon_key_lock", &GeneralConfig::zdon_key_lock, false);
        field("zdon_branch_by_measure", &GeneralConfig::zdon_branch_by_measure, false);
        field("zdon_lane3d", &GeneralConfig::zdon_lane3d);
        field("zdon_lane3d_preset", &GeneralConfig::zdon_lane3d_preset);
        field("zdon_lane3d_hint_shown", &GeneralConfig::zdon_lane3d_hint_shown, false);
        field("zdon_hit_error_bar", &GeneralConfig::zdon_hit_error_bar);
        field("zdon_new_best_chip", &GeneralConfig::zdon_new_best_chip);
        field("zdon_ka_mark", &GeneralConfig::zdon_ka_mark);
        field("zdon_hist_auto_open", &GeneralConfig::zdon_hist_auto_open);
        field("zdon_practice_metronome", &GeneralConfig::zdon_practice_metronome);
        field("zdon_target_score", &GeneralConfig::zdon_target_score);
        field("zdon_remember_difficulty", &GeneralConfig::zdon_remember_difficulty);
        field("zdon_coin_mode", &GeneralConfig::zdon_coin_mode, false);
        field("zdon_coin_credits", &GeneralConfig::zdon_coin_credits, false);
        field("zdon_ai_level", &GeneralConfig::zdon_ai_level);
        field("zdon_ai_wins", &GeneralConfig::zdon_ai_wins, false);
        field("pause_menu", &GeneralConfig::pause_menu, false);
    });

    section("network", config.network, [](auto field) {
        field("zdon_server_url", &NetworkConfig::zdon_server_url, false);
        field("zdon_server_key", &NetworkConfig::zdon_server_key, false);
        field("zdon_update_url", &NetworkConfig::zdon_update_url, false);
        field("zdon_update_check", &NetworkConfig::zdon_update_check, false);
        field("zdon_manifest_offered", &NetworkConfig::zdon_manifest_offered, false);
        field("forge_token", &NetworkConfig::forge_token, false);
        field("forge_email", &NetworkConfig::forge_email, false);
    });

    section("video", config.video, [](auto field) {
        field("zdon_texture_compression", &VideoConfig::zdon_texture_compression, false);
        field("zdon_composited_fullscreen", &VideoConfig::zdon_composited_fullscreen, false);
        field("zdon_fps_auto_applied", &VideoConfig::zdon_fps_auto_applied, false);
    });
}
