#include "gauge.h"

#include <cmath>
#include <stdexcept>

#include "../../libs/judge.h"

Gauge::Gauge(int total_notes, int difficulty, int level, PlayerNum player_num) : player_num(player_num) {
    this->difficulty = std::clamp(difficulty, 0, static_cast<int>(Difficulty::ONI));
    clear_points = this->difficulty <= static_cast<int>(Difficulty::EASY)   ? 6000
                   : this->difficulty <= static_cast<int>(Difficulty::HARD) ? 7000
                                                                            : 8000;
    const GaugeTable& table_row = table[this->difficulty][std::clamp(level - 1, 0, 9)];
    set_points_from_row(total_notes, table_row);
    round_gauge_points(good_points, ok_points, bad_points);
    points = 0;

    if (this->difficulty == static_cast<int>(Difficulty::EASY)) {
        string_diff = "_easy";
    } else if (this->difficulty <= static_cast<int>(Difficulty::HARD)) {
        string_diff = "_normal";
    } else {
        string_diff = "_hard";
    }

    tamashii_fire_change = tex.require_animation<TextureChangeAnimation>(25, true);
    gauge_update_anim = tex.require_animation<FadeAnimation>(10, true);
    if (const auto it = tex.skin_config_by_name.find("game_gauge_cells");
        it != tex.skin_config_by_name.end() && it->second.x > 0) {
        bar_cells = static_cast<int>(it->second.x + 0.5f);
    }
}

Gauge Gauge::dan(const std::vector<DanSongEntry>& songs, const std::vector<int>& note_counts, PlayerNum player_num) {
    // a missing LEVEL in the tja arrives as 0. treat it as oni 10 like player does
    auto diff_of = [](const DanSongEntry& s) {
        return s.level <= 0 ? static_cast<int>(Difficulty::ONI) : s.difficulty;
    };
    auto level_of = [](const DanSongEntry& s) { return s.level <= 0 ? 10 : s.level; };

    if (songs.empty()) {
        throw std::runtime_error("Gauge::dan: songs is empty");
    }
    const DanSongEntry& first = songs.at(0);
    Gauge g(1, diff_of(first), level_of(first), player_num);
    g.dan_mode = true;
    g.string_diff = "";
    g.clear_points = g.max_points; // no norma zone, the course bar is full or it isn't

    const double share = 1.0 / songs.size();
    for (size_t i = 0; i < songs.size(); ++i) {
        const int d = std::clamp(diff_of(songs[i]), 0, static_cast<int>(Difficulty::ONI));
        g.set_points_from_row(i < note_counts.size() ? note_counts[i] : 1,
                              g.table[d][std::clamp(level_of(songs[i]) - 1, 0, 9)]);
        g.dan_points.push_back({g.good_points * share, g.ok_points * share, g.bad_points * share});
    }
    g.set_dan_song(0);
    return g;
}

void Gauge::set_dan_song(int index) {
    if (index >= 0 && index < std::ssize(dan_points)) {
        good_points = dan_points[index].good;
        ok_points = dan_points[index].ok;
        bad_points = dan_points[index].bad;
    }
}

void Gauge::set_points_from_row(int total_notes, const GaugeTable& row) {
    const double denom = std::max(1, total_notes) * row.soul_percent;
    good_points = (denom > 0.0) ? 1'000'000.0 / denom : 0;
    ok_points = good_points * row.ok_multiplier;
    bad_points = good_points * row.bad_multiplier;
}

void Gauge::apply_points_clamped(double delta) {
    previous_points = points;
    points = std::clamp<double>(points + delta, 0.0, max_points);
    if (std::abs(points - max_points) < POINTS_EPS) {
        points = max_points;
    }
    if (std::abs(points - clear_points) < POINTS_EPS) {
        points = clear_points;
    }
}

void Gauge::add_points(double delta) {
    apply_points_clamped(delta);
    const auto cell = [this](double p) { return static_cast<int>(p * bar_cells / max_points); };
    const bool glowing = gauge_update_anim->is_started && !gauge_update_anim->is_finished;
    if (glowing && glow_from < previous_points && cell(points) == cell(previous_points)) {
        return; // no new cell
    }
    glow_from = previous_points;
    gauge_update_anim->start();
}

void Gauge::add_good() {
    add_points(good_points);
}

static constexpr double RAINBOW_OUT_MS = 200.0;

void Gauge::add_ok() {
    add_points(ok_points);
}

void Gauge::add_bad() {
    apply_points_clamped(bad_points);
    glow_from = previous_points;

    // this comparison is safe because apply_points_clamped snaps points onto max_points when within POINTS_EPS
    const bool was_full = previous_points >= max_points;
    if (was_full && points < max_points) {
        if (rainbow_fade_in.has_value() && rainbow_fade_in.value()) {
            rainbow_fade_in.value()->pause();
        }
        rainbow_end_ms = now_ms;
    }
}

void Gauge::update(double current_ms) {
    now_ms = current_ms;
    if (rainbow_end_ms >= 0.0 && (get_is_rainbow() || current_ms - rainbow_end_ms >= RAINBOW_OUT_MS)) {
        rainbow_fade_in.reset();
        rainbow_start_ms = rainbow_end_ms = -1.0;
        rainbow_frac = 0.0f;
    }
    if (get_is_rainbow() && !rainbow_fade_in.has_value()) {
        rainbow_fade_in = tex.require_animation<FadeAnimation>(63);
        rainbow_fade_in.value()->start();
        rainbow_start_ms = current_ms;
    }

    gauge_update_anim->update(current_ms);
    tamashii_fire_change->update(current_ms);

    if (rainbow_fade_in.has_value()) {
        if (rainbow_end_ms < 0.0) {
            rainbow_fade_in.value()->update(current_ms);
        }
        rainbow_frac = fmod((current_ms - rainbow_start_ms) / 75.0, 8.0);
    }
}

void Gauge::draw(float y) {
    if (!lua_tried) {
        lua_tried = true;
        if (load(script_class, script_file, player_num == PlayerNum::P2, dan_mode, string_diff)) {
            fn_draw = lua_object["draw"];
        } else {
            spdlog::error("Gauge: {}.lua failed to load, gauge will not be drawn", script_file);
        }
    }
    const bool anim_active = gauge_update_anim && gauge_update_anim->is_started && !gauge_update_anim->is_finished;
    const float anim_alpha = gauge_update_anim ? gauge_update_anim->attribute : 0.0f;
    float rainbow_fade = rainbow_fade_in.has_value() ? rainbow_fade_in.value()->attribute : -1.0f;
    if (rainbow_end_ms >= 0.0) {
        rainbow_fade *= static_cast<float>(std::clamp(1.0 - (now_ms - rainbow_end_ms) / RAINBOW_OUT_MS, 0.0, 1.0));
    }
    const int fire_frame = tamashii_fire_change ? static_cast<int>(tamashii_fire_change->attribute) : 0;
    call(fn_draw, "Gauge:draw", y, points, glow_from, max_points, clear_points, get_is_clear(), get_is_rainbow(),
         anim_active, anim_alpha, rainbow_fade, rainbow_frac, fire_frame);
}
