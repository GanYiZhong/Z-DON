#include "player.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <map>
#include <numbers>
#include <optional>
#include <random>
#include <ranges>
#include <utility>
#include <vector>

#include "../../libs/audio/audio.h"
#include "../../libs/file/scores.h"
#include "../../libs/gfx/text.h"
#include "../../libs/input/early_hit.h"
#include "../../libs/input/input.h"
#include "../../platform/vblank_pacing.h"
#include "objects/global/chara_3d.h"
#include "zdon_ai.h"
#include "zdon_lane3d.h"

// Z-DON: plays a resolved sound id as `who` (upstream routes a player's sounds by PlayerSoundScope)
static void play_as(PlayerNum who, SoundId id, VolumePreset preset, float gain = 1.0f) {
    PlayerSoundScope scope(who);
    audio.play_sound(id, preset, gain);
}

Player::Player(const std::shared_ptr<SongParser>& parser_ref, PlayerNum player_num_param, int difficulty_param,
               bool is_2p_param, const Modifiers& modifiers_param, std::string score_method_param)
    : is_2p(is_2p_param), player_num(player_num_param), input_player(player_num_param), difficulty(difficulty_param),
      visual_offset(global_data.config->general.visual_offset), score_method(std::move(score_method_param)),
      modifiers(modifiers_param), parser(parser_ref), combo_display(combo, 0), score_counter(is_2p, player_num) {
    PlayerSoundScope audio_owner(player_num);
    init_player_textures();
    reset_chart();
    don_hitsound = "hitsound_don_" + std::to_string(static_cast<int>(player_num)) + "p";
    kat_hitsound = "hitsound_kat_" + std::to_string(static_cast<int>(player_num)) + "p";
    don_hitsound_id = audio.sound_id(don_hitsound);
    kat_hitsound_id = audio.sound_id(kat_hitsound);
    audio.make_polyphonic(don_hitsound_id); // Z-DON: hits ring out over each other (ZDON_HIT_POLYPHONY)
    audio.make_polyphonic(kat_hitsound_id);
    balloon_pop_id = audio.sound_id("balloon_pop");
    audio.make_polyphonic(balloon_pop_id);
    kusudama_pop_id = audio.sound_id("kusudama_pop");

    std::string pnum = std::to_string(static_cast<int>(player_num));
    lane_cover_tex_id = tex.get_texture("lane/" + pnum + "p_lane_cover");
    lane_icon_tex_id = tex.get_texture("lane/" + pnum + "p_icon");
    for (int t = 1; t <= 9; ++t) {
        std::string name = "notes/" + std::to_string(t);
        note_tex_ids[t] = tex.has_texture(name) ? tex.get_texture(name) : nullptr;
    }

    std::string player_id = get_player_id(player_num);
    auto pd = scores_manager.get_player_data(player_id);
    nameplate = Nameplate(pd ? pd->username : "", pd ? pd->title : "", player_num, pd ? pd->dan : -1,
                          pd ? pd->gold : false, pd ? pd->rainbow : false, pd ? pd->title_bg : 0);
    chara = make_chara_from_player_data(pd ? &*pd : nullptr, false, true);
    chara->puchi_scale = tex.chara_3d_config.game_puchi_scale;
    chara->dress(pd ? &*pd : nullptr, player_num);
    apply_anim(AnimIndex::DON_NORMAL);
    if (global_data.config->general.judge_counter && !is_2p) {
        judge_counter = JudgeCounter();
    }
}

void Player::apply_replay_appearance(const PlayerData& pd) {
    nameplate = Nameplate(pd.username, pd.title, zdon_ai ? PlayerNum::AI : player_num, pd.dan, pd.gold, pd.rainbow,
                          pd.title_bg);
    chara = make_chara_from_player_data(&pd, false, true);
    chara->puchi_scale = tex.chara_3d_config.game_puchi_scale;
    chara->set_don_colors(pd.chara_color_1, pd.chara_color_2, pd.chara_color_3);
    chara->apply_face(pd.chara_face_index);
    apply_anim(AnimIndex::DON_NORMAL);
}

void Player::use_costume(int cos_index) {
    PlayerData pd;
    pd.chara_is_costume = true;
    pd.chara_cos_index = cos_index;
    chara = make_chara_from_player_data(&pd, false, true);
    chara->puchi_scale = tex.chara_3d_config.game_puchi_scale;
    resolved_target.reset();
    apply_anim(AnimIndex::DON_NORMAL);
}

void Player::draw_lane_course_name(int frame, int index, float y) {
    const SkinInfo* cfg = font_manager.get_text_info("lane_course_name");
    if (!cfg || !t_lane_difficulty || frame < 0 || static_cast<size_t>(frame) >= lane_course_names.size() ||
        !lane_course_names[frame] || static_cast<size_t>(index) >= t_lane_difficulty->x.size() ||
        t_lane_difficulty->x2[index] <= 0.0f) {
        return;
    }
    OutlinedText& name = *lane_course_names[frame];
    name.draw({.x = t_lane_difficulty->x[index] + cfg->x - name.width / 2.0f,
               .y = y + t_lane_difficulty->y[index] + cfg->y - name.height / 2.0f});
}

void Player::init_player_textures() {
    t_lane_background = tex.get_texture("lane/lane_background");
    t_ai_lane_background = tex.get_texture("lane/ai_lane_background");
    t_lane_hit_circle = tex.get_texture("lane/lane_hit_circle");
    t_dan_lane_cover = tex.get_texture("lane/dan_lane_cover");
    t_drum = tex.get_texture("lane/drum");
    t_lane_difficulty = tex.get_texture("lane/lane_difficulty");
    lane_course_names = {};
    if (const SkinInfo* cfg = font_manager.get_text_info("lane_course_name")) {
        for (size_t f = 0; f < lane_course_names.size(); f++) {
            std::string key = "lane_course_name_" + std::to_string(f);
            std::string label = font_manager.get_text_info(key) ? font_manager.get_text_label(key) : "";
            if (!label.empty()) {
                lane_course_names[f] = std::make_unique<OutlinedText>(label, cfg->font_size, Color::WHITE, Color::BLACK,
                                                                      false, cfg->outline >= 0 ? cfg->outline : 3.0f);
            }
        }
    }
    t_timer = tex.get_texture("lane/timer");
    t_auto_icon = tex.get_texture("lane/auto_icon_" + global_data.config->general.language);
    t_lane_score_cover = tex.get_texture("lane/lane_score_cover");
    t_mod_shinuchi = tex.has_texture("lane/mod_shinuchi") ? tex.get_texture("lane/mod_shinuchi") : nullptr;

    t_notes_0 = tex.get_texture("notes/0");
    t_notes_8 = tex.get_texture("notes/8");
    t_notes_9 = tex.get_texture("notes/9");
    t_notes_10 = tex.get_texture("notes/10");
    t_moji = tex.get_texture("notes/moji_" + global_data.config->general.language);
    t_kusudama_star = tex.has_texture("notes/kusudama_star") ? tex.get_texture("notes/kusudama_star") : nullptr;
    if (tex.has_texture("notes/tetunagi_arm")) {
        t_tetunagi[0] = tex.get_texture("notes/tetunagi_don");
        t_tetunagi[1] = tex.get_texture("notes/tetunagi_katsu");
        t_tetunagi_arm = tex.get_texture("notes/tetunagi_arm");
    }
    t_moji_drumroll_mid = tex.get_texture("notes/moji_drumroll_mid");
    t_drumroll_big_tail = tex.get_texture("notes/drumroll_big_tail");
    t_drumroll_tail = tex.get_texture("notes/drumroll_tail");

    // Badge for the current speed: the cabinet has one per value (x1.1 .. x4);
    // fall back to the three coarse tiers when the skin does not ship them.
    // modifiers/score_method are fixed for this Player's lifetime, so the whole
    // badge set is resolved once here instead of every frame from draw_modifiers().
    auto speed_badge = [&] -> std::optional<TextureObject*> {
        if (modifiers.speed <= 10) {
            return std::nullopt;
        }
        static const std::pair<int, const char*> labels[] = {
            {11, "x1_1"}, {12, "x1_2"}, {13, "x1_3"}, {14, "x1_4"}, {15, "x1_5"}, {16, "x1_6"}, {17, "x1_7"},
            {18, "x1_8"}, {19, "x1_9"}, {20, "x2"},   {25, "x2_5"}, {30, "x3"},   {35, "x3_5"}, {40, "x4"}};
        const char* label = labels[0].second;
        for (const auto& [v, l] : labels) {
            if (modifiers.speed >= v) {
                label = l;
            }
        }
        std::string name = std::string("lane/mod_speed_") + label;
        if (tex.has_texture(name)) {
            return tex.get_texture(name);
        }
        if (modifiers.speed >= 40 && tex.has_texture("lane/mod_yonbai")) {
            return tex.get_texture("lane/mod_yonbai");
        }
        if (modifiers.speed >= 30 && tex.has_texture("lane/mod_sanbai")) {
            return tex.get_texture("lane/mod_sanbai");
        }
        if (tex.has_texture("lane/mod_baisaku")) {
            return tex.get_texture("lane/mod_baisaku");
        }
        return std::nullopt;
    };

    // Cabinet order: speed, doron, abekobe, random, note position.
    t_badges.clear();
    if (auto sb = speed_badge()) {
        t_badges.push_back(*sb);
    }
    if (modifiers.display && tex.has_texture("lane/mod_doron")) {
        t_badges.push_back(tex.get_texture("lane/mod_doron"));
    }
    if (modifiers.inverse && tex.has_texture("lane/mod_abekobe")) {
        t_badges.push_back(tex.get_texture("lane/mod_abekobe"));
    }
    if (modifiers.random == 2 && tex.has_texture("lane/mod_detarame")) {
        t_badges.push_back(tex.get_texture("lane/mod_detarame"));
    } else if (modifiers.random == 1 && tex.has_texture("lane/mod_kimagure")) {
        t_badges.push_back(tex.get_texture("lane/mod_kimagure"));
    }
    if (visual_offset != 0 && !is_zdon_ai() && tex.has_texture("lane/mod_offset")) {
        t_badges.push_back(tex.get_texture("lane/mod_offset"));
    }
}

ResultData Player::get_result_score() {
    ResultData result = ResultData();
    result.score = score;
    result.good = good_count;
    result.ok = ok_count;
    result.bad = bad_count;
    result.max_combo = max_combo;
    result.total_drumroll = total_drumroll;
    result.hit_offset_sum_ms = hit_offset_sum_ms;
    result.hit_offset_count = hit_offset_count;
    result.hit_offsets = hit_offsets;
    if (Gauge* g = active_gauge()) {
        result.gauge_length = g->get_length() * 0.87f;
        result.cleared = g->get_is_clear();
    }
    if (skipped_run) {
        result.gauge_length = 0.0f;
        result.cleared = false;
    }
    return result;
}

static constexpr int MISS_STREAK_TINT = 6; // misses in a row that darken the Don and the background

AnimIndex Player::rest_anim() const {
    if (is_gogo_time && !ending_anim.has_value()) { // as the arcade: a chart that ends in gogo leaves it at the ending
        return AnimIndex::DON_SABI;
    }
    if (miss_streak > 0) { // the arcade's order: gogo, 6 misses, a miss, clear, normal
        return miss_streak >= MISS_STREAK_TINT ? AnimIndex::DON_MISS6 : AnimIndex::DON_MISS;
    }
    return was_gauge_clear ? AnimIndex::DON_NORM_LOOP : AnimIndex::DON_NORMAL;
}

// (AnimIndex, (AnimState, priority))
static const std::map<AnimIndex, std::pair<Player::AnimState, int>> ANIM_TABLE = {
    {AnimIndex::DON_MISS, {Player::AnimState::DEFAULT, 1}},
    {AnimIndex::DON_MISS6, {Player::AnimState::DEFAULT, 1}},
    {AnimIndex::DON_NORMAL, {Player::AnimState::DEFAULT, 1}},
    {AnimIndex::DON_SABI, {Player::AnimState::DEFAULT, 1}},
    {AnimIndex::DON_NORM_LOOP, {Player::AnimState::DEFAULT, 1}},

    {AnimIndex::DON_COMBO, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_FULL_COMBO, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_FULL_GAGE, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_SABI_START, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_MISS_NORMAL, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_NORM_UP, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_NORM_DOWN, {Player::AnimState::ON_DEMAND, 2}},

    {AnimIndex::DON_BALLOON_FAILURE, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_BALLOON_LOOP, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_BALLOON_NOBEAT, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_BALLOON_SUCCESS, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_FAILURE, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_IN, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_LOOP, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_NOBEAT, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_SUCCESS01, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_SUCCESS02, {Player::AnimState::ON_DEMAND, 3}},
};

static bool is_kusu_result(AnimIndex idx) {
    return idx == AnimIndex::DON_KUSU1P_FAILURE || idx == AnimIndex::DON_KUSU1P_SUCCESS01 ||
           idx == AnimIndex::DON_KUSU1P_SUCCESS02;
}

std::pair<Player::AnimState, int> Player::lookup_anim_priority(AnimIndex idx) {
    const auto it = ANIM_TABLE.find(idx);
    if (it != ANIM_TABLE.end()) {
        return it->second;
    }
    return {AnimState::DEFAULT, 1}; // Fallback
}

void Player::apply_anim(AnimIndex idx) {
    auto [state, priority] = lookup_anim_priority(idx);
    const AnimationEntry entry{idx, state, priority};
    if (state == AnimState::DEFAULT) {
        default_state_anim = entry;
        if (!on_demand_state_anim.has_value()) {
            update_resolved_animation();
        }
    } else {
        // Only set on_demand if new priority >= existing priority
        if (!on_demand_state_anim.has_value() || priority >= on_demand_state_anim->priority) {
            on_demand_state_anim = entry;
            update_resolved_animation();
        }
        // else: lower priority, don't update
    }
}

void Player::pump_anim(AnimIndex clip, AnimIndex rest) {
    const auto [state, priority] = lookup_anim_priority(clip);
    on_demand_state_anim = AnimationEntry{clip, state, priority};
    if (chara->get_anim_count() > 0) {
        resolved_target = clip;
    }
    chara->set_anim(rest); // what it returns to
    chara->set_anim(clip);
}

void Player::update_resolved_animation() {
    AnimIndex target;
    if (on_demand_state_anim.has_value()) {
        target = on_demand_state_anim->index;
    } else if (default_state_anim.has_value()) {
        target = default_state_anim->index;
    } else {
        target = AnimIndex::DON_NORMAL;
    }

    // Only call set_anim if animation needs to change (avoid restarting)
    const AnimIndex shown = chara->get_animindex();
    const bool lacks_target = resolved_target == target && shown == AnimIndex::DON_NORMAL &&
                              chara->get_anim_count() > 0 && !on_demand_state_anim.has_value();
    if (shown != target && !lacks_target) {
        if (chara->get_anim_count() > 0) {
            resolved_target = target;
        }
        // Set the fallback first then on_demand
        if (target == AnimIndex::DON_KUSU1P_IN || target == AnimIndex::DON_KUSU1P_LOOP) {
            chara->set_anim(AnimIndex::DON_KUSU1P_NOBEAT);
        } else if (default_state_anim.has_value()) {
            chara->set_anim(default_state_anim->index);
        }
        if (on_demand_state_anim.has_value()) {
            chara->set_anim(on_demand_state_anim->index);
        } else if (!default_state_anim.has_value()) {
            chara->set_anim(AnimIndex::DON_NORMAL);
        }
    }
}

void Player::on_demand_anim_finished() {
    on_demand_state_anim.reset();
}

void Player::on_miss() {
    miss_streak++;
    apply_anim(rest_anim()); // a one-shot still playing (the recovery) returns to it
}

std::string_view Player::ending_kind() {
    Gauge* active = active_gauge();
    if (skipped_run || !active) {
        return {};
    }
    if (!active->get_is_clear()) {
        return "fail";
    }
    if (bad_count > 0) {
        return "clear";
    }
    return ok_count == 0 ? "donderful_combo" : "full_combo";
}

void Player::spawn_ending_anim(Background* background) {
    PlayerSoundScope audio_owner(player_num);
    ending_background = background;
    if (skipped_run) {
        ending_anim.reset();
        return;
    }
    Gauge* active = active_gauge();
    if (!active) {
        return;
    }
    bool is_clear = active->get_is_clear();
    bool full = bad_count == 0;
    bool all_good = ok_count == 0;
    if (dan_verdict >=
        0) { // 0 failed, then clear / full combo / all good for the red pass (1-3) and the gold one (4-6)
        is_clear = dan_verdict > 0;
        full = is_clear && (dan_verdict - 1) % 3 >= 1;
        all_good = is_clear && (dan_verdict - 1) % 3 == 2;
    }
    const char* kind;
    // the arcade's dan has the banner only: the Don keeps its resting motion
    const auto pose = [this](AnimIndex idx) {
        if (dan_verdict < 0) {
            apply_anim(rest_anim());
            apply_anim(idx);
        }
    };
    if (!is_clear) {
        ending_anim.emplace("FailAnimation", "fail_animation", is_2p);
        kind = "fail";
        pose(AnimIndex::DON_NORM_DOWN);
    } else if (full) {
        ending_anim.emplace("FCAnimation", "fc_animation", is_2p, all_good, kusudama_partner != nullptr);
        kind = all_good ? "donderful" : "full_combo";
        pose(AnimIndex::DON_FULL_COMBO);
    } else {
        ending_anim.emplace("ClearAnimation", "clear_animation", is_2p);
        kind = "clear";
        pose(AnimIndex::DON_NORM_UP);
    }
    if (ending_background && ending_background->wants_handle_ending()) {
        ending_background->handle_ending(player_num, kind);
    }
    // a screen that plays its own ending would otherwise also hear this one's sounds and voice
    if (skip_ending_anim) {
        ending_anim.reset();
    }
}

void Player::reload_for_dan(const std::shared_ptr<SongParser>& new_parser, int new_difficulty) {
    parser = new_parser;
    difficulty = new_difficulty;

    don_notes.clear();
    kat_notes.clear();
    other_notes.clear();
    draw_note_list.clear();
    draw_note_buffer.clear();
    branch_m.clear();
    branch_e.clear();
    branch_n.clear();
    timeline.clear();
    timeline_buffer.clear();
    if (!is_2p) {
        camera_eases.clear();
        global_data.camera = CameraConfig();
    }
    draw_judge_list.clear();
    is_gogo_time = false; // a chart that ends inside a #GOGOSTART
    current_lyric.reset();
    judge_x = judge_y = 0;
    last_jpos_key = {-1e300, -1};
    gogo_time.reset();

    gauge.reset();
    reset_chart();
    gauge.reset();          // reset_chart recreates gauge; discard it for dan mode
    branch_history.clear(); // switching charts: old song's branch decisions don't apply here
    branch_skipped.clear();
    branch_changes++;
    input_log.clear();
    skipped_run = false;
}

void Player::clear_note_queues() {
    don_notes.clear();
    kat_notes.clear();
    other_notes.clear();
    draw_note_list.clear();
    draw_note_buffer.clear();
    barlines.clear();
}

void Player::consume_timeline_entry(int buffer_index) {
    if (buffer_index != static_cast<int>(timeline_buffer.size()) - 1) {
        timeline_buffer[buffer_index] = std::move(timeline_buffer.back());
    }
    timeline_buffer.pop_back();
}

// Runs the handlers in order until one of them has consumed the entry.
void Player::dispatch_timeline_entry(double ms, const TimelineObject& entry, int index) {
    using Handler = void (Player::*)(double, const TimelineObject&, int);
    static constexpr Handler handlers[] = {&Player::handle_bpmchange, &Player::handle_judgeposition,
                                           &Player::handle_gogotime,  &Player::handle_branch_param,
                                           &Player::handle_lyric,     &Player::handle_camera,
                                           &Player::handle_section,   &Player::handle_level_hold};
    const size_t before = timeline_buffer.size();
    for (Handler h : handlers) {
        (this->*h)(ms, entry, index);
        if (timeline_buffer.size() != before) {
            return;
        }
    }
}

void Player::handle_timeline(double ms_from_start) {
    update_camera(ms_from_start);
    if (timeline.empty() && timeline_buffer.empty()) { // a move of the judge circle may still run
        return;
    }
    // Drain everything due: one per frame lets same-time commands trail by frames
    const size_t waiting = timeline_buffer.size();
    while (!timeline.empty() && ms_from_start > timeline.front().start_time) {
        timeline_buffer.push_back(std::move(timeline.front()));
        timeline.pop_front();
    }
    // Several due at once (a long frame, a branch resumed past its end): oldest first, the last one stands. The loop
    // below goes from the newest, which left a gogo on that had already ended.
    if (timeline_buffer.size() > waiting + 1) {
        for (size_t i = waiting; i < timeline_buffer.size();) {
            const TimelineObject entry = timeline_buffer[i];
            const size_t before = timeline_buffer.size();
            dispatch_timeline_entry(ms_from_start, entry, static_cast<int>(i));
            if (timeline_buffer.size() == before) {
                i++;
            }
        }
    }

    for (auto i = std::ssize(timeline_buffer) - 1; i >= 0; i--) {
        // NOTE: handlers may erase timeline_buffer[i]; take a copy and stop
        // dispatching as soon as the entry has been consumed.
        TimelineObject entry = timeline_buffer[i];
        dispatch_timeline_entry(ms_from_start, entry, i);
    }
}

void Player::mirror_roll_hit(DrumType drum_type, double ms_from_start, double current_ms,
                             std::optional<Background>& background) {
    if (!is_drumroll && !is_balloon) {
        return;
    }
    autoplay_hit_side = autoplay_hit_side == Side::LEFT ? Side::RIGHT : Side::LEFT;
    spawn_hit_effects(drum_type, autoplay_hit_side);
    play_as(player_num, drum_type == DrumType::DON ? don_hitsound_id : kat_hitsound_id, VolumePreset::HITSOUND);
    check_note(ms_from_start, drum_type, current_ms, background);
}

void Player::autoplay_manager(double ms_from_start, double current_ms, std::optional<Background>& background) {
    if (!modifiers.auto_play) {
        return;
    }

    DrumType hit_type;
    if ((is_drumroll || is_balloon) && mirrors_rolls) {
        return;
    }
    if ((is_drumroll || is_balloon) && !other_notes.empty()) {
        // the arcade's: from the roll's start, every 19 / 15 / 11 / 7 / 7 frames (120 a second) by course, a balloon
        // every 4. (It went by the song's position over the current tempo: no hits for a while after a tempo drop.)
        constexpr std::array<double, 5> kRollFrames = {19, 15, 11, 7, 7};
        constexpr double kFrameMs = 1000.0 / 120.0;
        const Note& roll = other_notes.front();
        const double every_ms = kFrameMs * (is_balloon ? 4.0 : kRollFrames[std::clamp(difficulty, 0, 4)]);
        const int step = static_cast<int>(std::max(0.0, ms_from_start - roll.hit_ms) / every_ms);
        if (roll.index != auto_roll_index || step < last_subdivision) {
            auto_roll_index = roll.index;
            last_subdivision = -1;
        }
        if (step > last_subdivision) {
            last_subdivision = step;
            hit_type = DrumType::DON;
            autoplay_hit_side = autoplay_hit_side == Side::LEFT ? Side::RIGHT : Side::LEFT;
            spawn_hit_effects(hit_type, autoplay_hit_side);
            if (roll.type == NoteType::ROLL_HEAD_L) { // a big one with both hands
                spawn_hit_effects(hit_type, autoplay_hit_side == Side::LEFT ? Side::RIGHT : Side::LEFT);
            }
            if (!zdon_auto_catchup) {
                play_as(player_num, don_hitsound_id, VolumePreset::HITSOUND);
            }
            if (log_auto_hits) {
                input_log.emplace_back(ms_from_start, InputLogType::DON_R);
            }
            check_note(ms_from_start, hit_type, current_ms, background);
        }
    } else {
        auto autoplay_hit = [&](DrumType type, bool big) {
            if (big) {
                spawn_hit_effects(type, Side::LEFT);
                spawn_hit_effects(type, Side::RIGHT);
            } else {
                autoplay_hit_side = autoplay_hit_side == Side::LEFT ? Side::RIGHT : Side::LEFT;
                spawn_hit_effects(type, autoplay_hit_side);
            }
        };

        const bool easy = difficulty <= static_cast<int>(Difficulty::NORMAL);
        const double bad_window = easy ? Timing::BAD_EASY : Timing::BAD;
        // upstream: the judged time sits mid-window so check_note lands the chosen judgment (autoplay_judge, the
        // upstream AI battle's 2P)
        auto judged_ms = [&](const Note& note) {
            if (!autoplay_judge) {
                return ms_from_start;
            }
            const double good = easy ? Timing::GOOD_EASY : Timing::GOOD;
            const double ok = easy ? Timing::OK_EASY : Timing::OK;
            const Judgments judgment = autoplay_judge(note);
            return judgment == Judgments::GOOD ? note.hit_ms
                   : judgment == Judgments::OK ? note.hit_ms + (good + ok) / 2
                                               : note.hit_ms + (ok + bad_window) / 2;
        };
        // Z-DON dev hook: ZDON_AUTO_DON_LATE_MS=<ms> makes auto play hit every 10th don that late (a full combo with
        // a few "ok"s, for result-path tests)
        static const double don_late_ms = [] {
            const char* v = std::getenv("ZDON_AUTO_DON_LATE_MS");
            return v ? std::atof(v) : 0.0;
        }();
        const double don_late = (don_late_ms > 0.0 && don_notes.size() % 10 == 0) ? don_late_ms : 0.0;

        while (!don_notes.empty() && ms_from_start >= don_notes.front().hit_ms + don_late) {
            if (ms_from_start > don_notes.front().hit_ms + bad_window) {
                break;
            }
            const size_t remaining = don_notes.size();
            hit_type = DrumType::DON;
            autoplay_hit(hit_type, don_notes.front().type == NoteType::DON_L);
            if (!zdon_auto_catchup) {
                play_as(player_num, don_hitsound_id, VolumePreset::HITSOUND);
            }
            if (log_auto_hits) { // a big note: both sides
                const double at = judged_ms(don_notes.front());
                if (don_notes.front().type == NoteType::DON_L) {
                    input_log.emplace_back(at, InputLogType::DON_L);
                }
                input_log.emplace_back(at, InputLogType::DON_R);
            }
            check_note(judged_ms(don_notes.front()), hit_type, current_ms, background);
            last_note_hit = current_ms;
            if (don_notes.size() == remaining) {
                break;
            }
        }

        while (!kat_notes.empty() && ms_from_start >= kat_notes.front().hit_ms) {
            if (ms_from_start > kat_notes.front().hit_ms + bad_window) {
                break;
            }
            const size_t remaining = kat_notes.size();
            hit_type = DrumType::KAT;
            autoplay_hit(hit_type, kat_notes.front().type == NoteType::KAT_L);
            if (!zdon_auto_catchup) {
                play_as(player_num, kat_hitsound_id, VolumePreset::HITSOUND);
            }
            if (log_auto_hits) {
                const double at = judged_ms(kat_notes.front());
                if (kat_notes.front().type == NoteType::KAT_L) {
                    input_log.emplace_back(at, InputLogType::KAT_L);
                }
                input_log.emplace_back(at, InputLogType::KAT_R);
            }
            check_note(judged_ms(kat_notes.front()), hit_type, current_ms, background);
            if (kat_notes.size() == remaining) {
                break;
            }
        }
    }
}

void Player::merge_branch_section(const NoteList& branch_section, double current_ms) {
    const double boundary_eps = 1.0;
    std::deque<Note> notes;
    for (const Note& note : branch_section.notes) {
        if (note.hit_ms >= resume_filter_ms - boundary_eps) {
            notes.push_back(note);
        }
        if (note.type != NoteType::BARLINE) {
            route_end_ms = std::max(route_end_ms, note.hit_ms);
        }
    }

    draw_note_list.insert(draw_note_list.end(), notes.begin(), notes.end());

    std::ranges::sort(draw_note_list, {}, &Note::load_ms);

    timeline.insert(timeline.begin(), branch_section.timeline.begin(), branch_section.timeline.end());

    std::ranges::sort(timeline, {}, &TimelineObject::start_time);

    for (const auto& note : notes) {
        if (note.type == NoteType::BARLINE) {
            continue;
        }
        std::deque<Note>& lane = (note.type == NoteType::DON || note.type == NoteType::DON_L)   ? don_notes
                                 : (note.type == NoteType::KAT || note.type == NoteType::KAT_L) ? kat_notes
                                                                                                : other_notes;
        auto pos =
            std::ranges::lower_bound(lane, note, [](const auto& a, const auto& b) { return a.hit_ms < b.hit_ms; });
        lane.insert(pos, note);
    }
}

void Player::set_branch_choice(size_t checkpoint, BranchDifficulty chosen, bool skipped) {
    if (checkpoint < branch_history.size()) {
        branch_history[checkpoint] = chosen;
    } else {
        branch_history.push_back(chosen);
    }
    if (skipped) {
        branch_skipped.insert(checkpoint);
    } else {
        branch_skipped.erase(checkpoint);
    }
    branch_changes++;
}

void Player::evaluate_branch(double current_ms) {
    float e_req = std::get<0>(curr_branch_reqs);
    float m_req = std::get<1>(curr_branch_reqs);
    double branch_end_ms = std::get<2>(curr_branch_reqs);
    if (current_ms >= branch_end_ms) {
        is_branch = false;
        if (branch_condition == "p") {
            branch_p_count =
                branch_note_count != 0
                    ? std::max(std::min(static_cast<int>(static_cast<double>(branch_p_count) / branch_note_count * 100),
                                        100),
                               0)
                    : 0;
        } else if (branch_condition == "r") {
            branch_r_count = std::max(curr_drumroll_count, branch_r_count);
        }
        float count = branch_condition == "p"   ? branch_p_count
                      : branch_condition == "s" ? static_cast<float>(score - branch_score_base)
                                                : branch_r_count;
        if (branch_indicator.has_value()) {
            spdlog::info("Branch set to {} based on conditions {}, {}, {}",
                         branch_diff_to_string(branch_indicator->difficulty), count, e_req, m_req);
        }
        BranchDifficulty chosen;
        const size_t checkpoint = branch_checkpoint_index;
        if (checkpoint < branch_history.size() && !branch_skipped.contains(checkpoint)) {
            chosen = branch_history[branch_checkpoint_index];
        } else if (branch_level_hold) {
            chosen = branch_route;
            set_branch_choice(checkpoint, chosen, false);
        } else if (branch_end_ms <= resume_filter_ms) {
            // practice started past it: the route its bar list shows, not Normal for the notes nobody could hit
            chosen = BranchDifficulty::MASTER;
            set_branch_choice(checkpoint, chosen, true);
        } else {
            chosen = (count >= e_req && count < m_req) ? BranchDifficulty::EXPERT
                     : (count >= m_req)                ? BranchDifficulty::MASTER
                                                       : BranchDifficulty::NORMAL;
            set_branch_choice(checkpoint, chosen, false);
        }
        branch_route = chosen;
        branch_checkpoint_index++;
        if (chosen == BranchDifficulty::EXPERT) {
            if (!branch_e.empty()) {
                merge_branch_section(branch_e.front(), current_ms);
                branch_e.pop_front();
                if (branch_indicator.has_value() and branch_indicator->difficulty != BranchDifficulty::EXPERT) {
                    if (branch_indicator->difficulty == BranchDifficulty::MASTER) {
                        branch_indicator->change_level(BranchDifficulty::EXPERT, BranchIndicator::Direction::DOWN);
                    } else {
                        branch_indicator->change_level(BranchDifficulty::EXPERT, BranchIndicator::Direction::UP);
                    }
                }
            }
            if (!branch_m.empty()) {
                branch_m.pop_front();
            }
            if (!branch_n.empty()) {
                branch_n.pop_front();
            }
        } else if (chosen == BranchDifficulty::MASTER) {
            if (!branch_m.empty()) {
                merge_branch_section(branch_m.front(), current_ms);
                branch_m.pop_front();
                if (branch_indicator.has_value() and branch_indicator->difficulty != BranchDifficulty::MASTER) {
                    branch_indicator->change_level(BranchDifficulty::MASTER, BranchIndicator::Direction::UP);
                }
            }
            if (!branch_n.empty()) {
                branch_n.pop_front();
            }
            if (!branch_e.empty()) {
                branch_e.pop_front();
            }
        } else {
            if (!branch_n.empty()) {
                merge_branch_section(branch_n.front(), current_ms);
                branch_n.erase(branch_n.begin());
                if (branch_indicator.has_value() and branch_indicator->difficulty != BranchDifficulty::NORMAL) {
                    branch_indicator->change_level(BranchDifficulty::NORMAL, BranchIndicator::Direction::DOWN);
                }
            }
            if (!branch_m.empty()) {
                branch_m.pop_front();
            }
            if (!branch_e.empty()) {
                branch_e.pop_front();
            }
        }
        if (branch_n.empty() && branch_e.empty() && branch_m.empty() && route_end_ms > 0) {
            end_time = std::min(end_time, route_end_ms); // the last branch is decided: this route's last note
        }
        branch_p_count = 0;
        branch_r_count = 0;
        branch_note_count = 0;
        branch_score_base = score;
    }
}

void Player::note_bar_end(const Note& bar) {
    const double measure_ms = bar.bpm == 0.0 ? 0.0 : std::min(240000.0 / std::abs(bar.bpm), 8000.0);
    chart_end_ms = std::max(chart_end_ms, bar.hit_ms + measure_ms);
}

void Player::update(double ms_from_start, double current_ms, std::optional<Background>& background) {
    PlayerSoundScope audio_owner(player_num);
    bg_hook = background.has_value() ? &background.value() : nullptr;
    if (!zdon_ai && chara && global_data.zdon_ai.active && zdon_ai_arena_game()) {
        global_data.zdon_ai.don_draw_now = [this] { draw_arena_don(); };
    }
    if (zdon_ai && chara && global_data.zdon_ai.active && zdon_ai_arena_game()) {
        global_data.zdon_ai.ai_draw_now = [this](float x, float y, float s, float r) { draw_arena_ai(x, y, s, r); };
    }

    // Z-DON: a stalled frame (the window dragged: Windows blocks the loop while the song plays on) jumps the
    // clock past notes and rolls. Auto play walks the gap in small steps so it still hits every note on time and
    // keeps its roll speed; the hit sounds of the gap are skipped. The AI battle's 2P lane the same way.
    // Only a stall: an ordinary frame (16.7 ms at 60 fps, 33 ms at 30) is played as it is, with its sounds.
    static const bool no_catchup = std::getenv("ZDON_NO_AUTO_CATCHUP") != nullptr; // tests: the old behaviour
    if ((modifiers.auto_play || zdon_ai) && !no_catchup) {
        constexpr double kStep = 4.0;
        constexpr double kStallMs = 50.0;
        const double gap = ms_from_start - zdon_auto_last_ms;
        if (gap > kStallMs && gap < 120000.0) {
            zdon_auto_catchup = true;
            for (double t = zdon_auto_last_ms + kStep; t < ms_from_start - kStep / 2; t += kStep) {
                note_manager(t, background);
                handle_timeline(t);
                autoplay_manager(t, current_ms, background);
                if (zdon_ai) {
                    zdon_ai_manager(t, current_ms, background);
                }
                if (is_branch) {
                    evaluate_branch(t);
                }
            }
            zdon_auto_catchup = false;
        }
    }
    zdon_prev_ms = zdon_auto_last_ms;
    zdon_auto_last_ms = ms_from_start;

    if (judges_in_press_order()) {
        draw_note_manager(ms_from_start); // the misses go with the presses, in handle_input
    } else if (zdon_stream) { // judged only as far as the opponent's hits have come; drawn at the music's time
        play_note_manager(zdon_judge_ms(ms_from_start), background);
        draw_note_manager(ms_from_start);
    } else { // upstream's live replay (online battle): notes past live_through_ms wait at the line instead of missing
        play_note_manager(std::min(ms_from_start, live_through_ms), background);
        draw_note_manager(ms_from_start);
    }
    combo_display.update(current_ms, combo);
    if (combo_announce.has_value()) {
        combo_announce->update(current_ms);
    }
    if (papamama_popup.has_value()) {
        papamama_popup->update(current_ms);
    }
    drumroll_counter_manager(current_ms);
    balloon_counter_manager(current_ms);
    kusudama_counter_manager(current_ms);
    std::erase_if(draw_judge_list, [&](Judgment& j) {
        j.update(current_ms);
        return j.is_finished();
    });
    if (gogo_time.has_value()) {
        gogo_time->update(current_ms);
        if (gogo_time->is_finished()) {
            gogo_time.reset();
        }
    }
    if (fireworks.has_value()) {
        fireworks->update(current_ms);
        if (fireworks->is_finished()) {
            fireworks.reset();
        }
    }
    if (lane_hit_effect.has_value()) {
        lane_hit_effect->update(current_ms);
        if (lane_hit_effect->is_finished()) {
            lane_hit_effect.reset();
        }
    }
    std::erase_if(draw_drum_hit_list, [&](auto& e) {
        e->update(current_ms);
        return e->is_finished();
    });
    handle_timeline(ms_from_start);

    for (auto it = draw_arc_list.begin(); it != draw_arc_list.end();) {
        it->update(current_ms);
        if (it->consume_note_finished()) {
            NoteType note_type = it->note_type;
            bool is_big = it->is_big;
            if (is_big) { // there should be a better way to do this
                if (note_type == NoteType::DON) {
                    note_type = NoteType::DON_L;
                } else if (note_type == NoteType::KAT) {
                    note_type = NoteType::KAT_L;
                }
            }
            if (note_type == NoteType::BALLOON_HEAD) { // the note's own: a balloon running now is another note
                note_type = NoteType::DON_L;
            }
            if (!rainbow_arc) {
                gauge_hit_effect.emplace_back(note_type, is_big, arc_player() == PlayerNum::P2);
            }
        } else if (it->is_finished()) {
            it = draw_arc_list.erase(it);
        } else {
            ++it;
        }
    }

    std::erase_if(gauge_hit_effect, [&](GaugeHitEffect& g) {
        g.update(current_ms);
        return g.is_finished();
    });
    score_counter.update(current_ms, score);
    autoplay_manager(ms_from_start, current_ms, background);
    if (zdon_ai) {
        zdon_ai_manager(ms_from_start, current_ms, background);
    }
    handle_input(ms_from_start, current_ms, background);
    nameplate.update(current_ms);
    if (dan_gauge) {
        dan_gauge->update(current_ms);
    } else if (gauge.has_value()) {
        gauge->update(current_ms);
        if (background.has_value()) {
            background->handle_gauge(player_num, gauge->get_length() / 100.0f, gauge->get_is_clear(),
                                     gauge->get_is_rainbow(), gauge->get_clear_fraction());
            if (static_cast<int>(is_gogo_time) != last_reported_gogo) {
                last_reported_gogo = static_cast<int>(is_gogo_time);
                background->handle_gogo(player_num, is_gogo_time);
            }
            if (score != last_reported_score) {
                last_reported_score = score;
                background->handle_score(player_num, score);
            }
        }
        bool gauge_full_now = gauge->get_is_rainbow();
        if (gauge_full_now && !was_gauge_full) {
            apply_anim(rest_anim());
            apply_anim(AnimIndex::DON_FULL_GAGE);
        }
        was_gauge_full = gauge_full_now;
        const bool streak_now = miss_streak >= MISS_STREAK_TINT;
        if (streak_now != tinted_miss_streak || gauge_full_now != tinted_rainbow) {
            if (tinted_miss_streak && !streak_now) {
                apply_anim(rest_anim());
            }
            tinted_miss_streak = streak_now;
            tinted_rainbow = gauge_full_now;
            if (streak_now) {
                chara->set_tint({0, 0, 0, 255}, 0.35f);
            } else if (gauge_full_now) {
                chara->set_tint({125, 110, 5, 255}, 0.0f);
            } else {
                chara->set_tint({0, 0, 0, 255}, 0.0f);
            }
            if (background.has_value()) {
                background->handle_miss_streak(player_num, streak_now);
            }
        }
        const bool gauge_clear_now = gauge->get_is_clear();
        if (gauge_clear_now != was_gauge_clear) {
            was_gauge_clear = gauge_clear_now;
            apply_anim(rest_anim());
            apply_anim(gauge_clear_now ? AnimIndex::DON_NORM_UP : AnimIndex::DON_NORM_DOWN);
        }
    }
    if (judge_counter.has_value()) {
        judge_counter->update(good_count, ok_count, bad_count, total_drumroll);
    }
    if (branch_indicator.has_value()) {
        branch_indicator->update(current_ms);
    }
    if (ending_anim.has_value()) {
        ending_anim->update(current_ms);
    }

    if (is_branch) {
        evaluate_branch(zdon_stream ? zdon_judge_ms(ms_from_start) : std::min(ms_from_start, live_through_ms));
    }
    // Z-DON sudden death: the first 不可 (option 1) or 可 / 不可 (option 2) of the run; the AI lane never has it
    if (modifiers.zdon_sudden_death > 0 && !zdon_ai && !skipped_run && !sudden_failed &&
        (bad_count > 0 || (modifiers.zdon_sudden_death == 2 && ok_count > 0))) {
        sudden_failed = true;
        spdlog::info("Sudden death: player {} out at {:.0f} ms (ok {} bad {})", static_cast<int>(player_num),
                     ms_from_start, ok_count, bad_count);
    }
    // merge 4917fdc8 (upstream b215a0b3): the 3D Don keeps the chart's beat
    if (!tempo_map.points.empty()) {
        chara->set_beat(tempo_map.beat_at(ms_from_start));
    }
    chara->set_bpm(bpm);
    chara->update(current_ms);

    // Check if on_demand animation has finished (chara fell back to default)
    if (on_demand_state_anim.has_value()) {
        AnimIndex current_anim = chara->get_animindex();
        if (current_anim != on_demand_state_anim->index) {
            auto [state, priority] = lookup_anim_priority(current_anim);
            if (state == AnimState::DEFAULT) {
                on_demand_anim_finished();
            } else {
                on_demand_state_anim = AnimationEntry{current_anim, state, priority};
            }
        }
    }

    // Update animation state every frame to ensure correct animation is playing
    update_resolved_animation();
}

// Z-DON flashlight: the lane is dark beyond a lit stretch right of the judge line, so only the notes about to be hit
// show. Like osu!'s, the light closes in at 100 and 200 combo and opens again when the combo breaks.
void Player::draw_zdon_flashlight(double current_ms, float y) {
    const float target = combo >= 200 ? 0.20f : combo >= 100 ? 0.25f : 0.30f; // in lane widths from the judge line
    if (flash_reach < 0.0f) {
        flash_reach = target;
    } else {
        const double dt = std::clamp(current_ms - flash_ms, 0.0, 200.0);
        flash_reach += (target - flash_reach) * static_cast<float>(1.0 - std::exp(-dt / 150.0));
    }
    flash_ms = current_ms;

    const float line = JudgePos::X + judge_x;
    const float lane_w = std::max(1.0f, tex.screen_width - JudgePos::X);
    const float top = y + static_cast<float>(t_lane_background->y[0]);
    const float h = static_cast<float>(t_lane_background->y2[0]);
    const float edge = line + (flash_reach * lane_w);
    const float band = 0.08f * lane_w; // the soft edge
    constexpr int kSteps = 16;
    constexpr float kDark = 250.0f;
    for (int i = 0; i < kSteps; i++) {
        const float x0 = edge + (band * static_cast<float>(i) / kSteps);
        const float a = kDark * static_cast<float>(i + 1) / (kSteps + 1);
        draw_rectangle(static_cast<int>(x0), static_cast<int>(top), static_cast<int>(std::ceil(band / kSteps)) + 1,
                       static_cast<int>(h), Color{0, 0, 0, static_cast<unsigned char>(a)});
    }
    const float solid = edge + band;
    draw_rectangle(static_cast<int>(solid), static_cast<int>(top), static_cast<int>(tex.screen_width - solid) + 1,
                   static_cast<int>(h), Color{0, 0, 0, static_cast<unsigned char>(kDark)});
}

void Player::draw(double ms_from_start, float x, float y) {
    PlayerSoundScope audio_owner(player_num);
    using zdon_lane3d::draws;
    using zdon_lane3d::Layer;
    // Z-DON: the 3D view draws this in layers (zdon_lane3d.h): the lane, the notes, the judgments, the HUD, the effects
    // Z-DON: skin_config "zdon_ai_judge_offset" {x, y} moves the hit circle and the hit flashes in the skin's AI battle
    // only (the cabinet's AI stage sets them a few px off the lane art's own spot); normal play is unchanged
    float cdx = 0.0f;
    float cdy = 0.0f;
    if (zdon_ai_arena_game()) {
        if (const auto it = tex.skin_config_by_name.find("zdon_ai_judge_offset"); it != tex.skin_config_by_name.end()) {
            cdx = it->second.x;
            cdy = it->second.y;
        }
    }
    if (draws(Layer::LANE)) {
        tex.draw_texture(t_lane_background, {.y = y});
        if (player_num == PlayerNum::AI || ai_lane ||
            (((zdon_ai && zdon_ai_lane_game()) || upai_ai) && t_ai_lane_background)) {
            tex.draw_texture(t_ai_lane_background, {.y = y});
        }
        if (branch_indicator.has_value()) {
            branch_indicator->draw(y, is_2p, !(zdon_ai && zdon_ai_arena_game()));
        }
        if (gauge.has_value() && !hide_gauge &&
            !(zdon_ai && zdon_ai_arena_game())) { // Z-DON: the arena has no AI gauge
            if (arc_player() == PlayerNum::P2) {  // the bottom gauge only when two play
                gauge->draw(y + tex.get_skin_config(SC::GAME_GAUGE_2P_OFFSET)->y);
            } else {
                gauge->draw(y);
            }
            if (bg_hook) {
                bg_hook->draw_gauge(player_num);
            }
        }
    }
    const bool target_layer = draws(Layer::TARGET);
    const bool notes_layer = draws(Layer::NOTES);
    if (target_layer) {
        // the hit circle and what lights it share the notes' plane: a note meets its circle at any angle
        tex.draw_texture(t_lane_hit_circle, {.x = judge_x + cdx, .y = y + judge_y + cdy});

        if (gogo_time.has_value() && !hide_gogo_flame) {
            gogo_time->draw(judge_x, y + judge_y);
        }
        if (lane_hit_effect.has_value()) {
            lane_hit_effect->draw(y);
        }
        if (fireworks.has_value()) {
            fireworks->draw();
        }
        draw_lane_cover(y);

        if (!hide_judgment) {
            for (Judgment& anim : draw_judge_list) {
                anim.draw_effect(judge_x + cdx, y + judge_y + cdy);
            }
        }
    }
    if (target_layer || notes_layer) { // the notes in NOTES, their captions in TARGET (draw_notes)
        int scissor_x = get_scissor_x();
        int win_w = get_render_width();
        begin_scissor_mode(scissor_x, 0, win_w - scissor_x, get_render_height());
        draw_notes(ms_from_start, y);
        if (notes_layer && modifiers.zdon_flashlight) { // the AI lane too: an AI battle gives it the player's options
            draw_zdon_flashlight(ms_from_start, y);
        }
        end_scissor_mode();
    }

    if (!hide_judgment && draws(Layer::JUDGMENTS)) {
        const bool additive = std::ranges::any_of(draw_judge_list, &Judgment::uses_additive);
        if (additive) {
            begin_blend_mode(blend_mode::ADDITIVE);
        }
        for (Judgment& anim : draw_judge_list) {
            anim.draw_outer_effect(judge_x + cdx, y + judge_y + cdy);
            anim.draw_ray_effect(judge_x + cdx, y + judge_y + cdy);
        }
        if (additive) {
            end_blend_mode();
        }
        for (Judgment& anim : draw_judge_list) {
            anim.draw_text(judge_x, y + judge_y);
        }
    }

    if (draws(Layer::HUD) || draws(Layer::EFFECTS)) {
        draw_overlays(y); // the HUD and the effects over it, each in its layer
    }
    if (draws(Layer::HUD) && global_data.config->general.song_timer) {
        draw_song_timer(ms_from_start, y);
    }
}

void Player::draw_practice(double ms_from_start, float x, float y, bool draw_notes_on) {
    practice_lyric = true;
    using zdon_lane3d::draws; // Z-DON: the 3D view draws this in layers, as Player::draw
    using zdon_lane3d::Layer;
    if (draws(Layer::LANE)) {
        tex.draw_texture(t_lane_background, {.y = y});
        if (player_num == PlayerNum::AI || ai_lane) {
            tex.draw_texture(t_ai_lane_background, {.y = y});
        }
        if (branch_indicator.has_value()) {
            branch_indicator->draw(y, is_2p, !(zdon_ai && zdon_ai_arena_game()));
        }
    }
    if (draws(Layer::TARGET)) {
        if (lane_hit_effect.has_value()) {
            lane_hit_effect->draw(y);
        }
        tex.draw_texture(t_lane_hit_circle, {.x = judge_x, .y = y + judge_y});

        if (gogo_time.has_value()) {
            gogo_time->draw(judge_x, y + judge_y);
        }
        if (fireworks.has_value()) {
            fireworks->draw();
        }
        draw_lane_cover(y);

        if (!hide_judgment) {
            for (Judgment& anim : draw_judge_list) {
                anim.draw_effect(judge_x, y + judge_y);
            }
        }
    }

    if (draw_notes_on && (draws(Layer::TARGET) || draws(Layer::NOTES))) {
        int scissor_x = get_scissor_x();
        int win_w = get_render_width();
        begin_scissor_mode(scissor_x, 0, win_w - scissor_x, get_render_height());
        draw_notes(ms_from_start, y);
        end_scissor_mode();
    }

    if (!hide_judgment && draws(Layer::JUDGMENTS)) {
        const bool additive = std::ranges::any_of(draw_judge_list, &Judgment::uses_additive);
        if (additive) {
            begin_blend_mode(blend_mode::ADDITIVE);
        }
        for (Judgment& anim : draw_judge_list) {
            anim.draw_outer_effect(judge_x, y + judge_y);
            anim.draw_ray_effect(judge_x, y + judge_y);
        }
        if (additive) {
            end_blend_mode();
        }
        for (Judgment& anim : draw_judge_list) {
            anim.draw_text(judge_x, y + judge_y);
        }
    }

    if (draws(Layer::HUD) || draws(Layer::EFFECTS)) {
        draw_overlays(y);
    }
}

void Player::get_load_time(Note& note) {
    int note_half_w = t_notes_9->width / 2;
    float travel_distance = tex.screen_width - JudgePos::X;
    // The faster axis decides when a note comes on screen: a polar #SCROLL pointing straight up
    // leaves a horizontal component of ~1e-17, not 0
    bool horizontal = abs(note.scroll_x) >= abs(note.scroll_y);
    float base_pixels_per_ms =
        (note.bpm / 240000 * (horizontal ? abs(note.scroll_x) : abs(note.scroll_y)) * travel_distance);
    if (base_pixels_per_ms == 0) {
        note.load_ms = note.hit_ms;
        note.unload_ms = note.hit_ms;
        return;
    }
    float normal_travel_ms = (travel_distance + note_half_w) / base_pixels_per_ms;

    if (!note.sudden_appear_ms.has_value() || !note.sudden_moving_ms.has_value() ||
        note.sudden_appear_ms.value() == std::numeric_limits<float>::infinity()) {
        if (scroll_type != ScrollType::NMSCROLL) {
            // On screen while (note beat - current beat) * px_per_beat is between the left edge
            // and the right edge
            double px_per_beat = (horizontal ? note.scroll_x : abs(note.scroll_y)) * travel_distance / 4;
            double left = horizontal ? -(JudgePos::X + note_half_w) : -(travel_distance + note_half_w);
            double right = travel_distance + note_half_w;
            double beat = tempo_map.beat_at(note.hit_ms);
            double lo = beat - right / px_per_beat, hi = beat - left / px_per_beat;
            auto [first, last] = tempo_map.ms_within(std::min(lo, hi), std::max(lo, hi));
            note.load_ms = std::min(first, note.hit_ms);
            note.unload_ms = std::max(last, note.hit_ms);
            return;
        }
        note.load_ms = note.hit_ms - normal_travel_ms;
        note.unload_ms = note.hit_ms + normal_travel_ms;
        return;
    }
    note.load_ms = note.hit_ms - note.sudden_appear_ms.value();
    float movement_duration = note.sudden_moving_ms.value();
    if (movement_duration <= 0) {
        movement_duration = normal_travel_ms;
    }
    float sudden_pixels_per_ms = travel_distance / movement_duration;
    float unload_offset = travel_distance / sudden_pixels_per_ms;
    note.unload_ms = note.hit_ms + unload_offset;
}

// #BMSCROLL / #HBSCROLL charts can hold notes behind a #DELAY that outlasts the song (a wall of
// notes frozen on screen). They are drawn but never judged, counted or waited for.
bool Player::unplayable(const Note& note) const {
    return scroll_type != ScrollType::NMSCROLL && audio_end_ms.has_value() && note.type != NoteType::BARLINE &&
           note.hit_ms > audio_end_ms.value();
}

void Player::set_audio_end(double chart_ms) {
    audio_end_ms = chart_ms;
    if (scroll_type != ScrollType::NMSCROLL && end_time > chart_ms) {
        reset_chart();
    }
}

void Player::reset_chart() {
    if (!parser) {
        return;
    }

    clear_note_queues();

    auto [notes, branch_m_temp, branch_e_temp, branch_n_temp] = parser->notes_to_position(difficulty);
    apply_modifiers(notes, modifiers);
    mark_bar_head_balloons(notes.notes);
    for (auto* branch : {&branch_m_temp, &branch_e_temp, &branch_n_temp}) {
        for (NoteList& section : *branch) {
            mark_bar_head_balloons(section.notes);
        }
    }

    Note* last_note = nullptr;
    end_time = 0;
    chart_end_ms = 0;
    bpm = parser->metadata.bpm;
    scroll_type = notes.scroll_type;
    tempo_map = std::move(notes.tempo_map);
    beat_memo_ms = std::numeric_limits<double>::quiet_NaN();

    for (Note& note : notes.notes) {
        get_load_time(note);
        if (note.type == NoteType::TAIL && last_note != nullptr) {
            note.load_ms = last_note->load_ms;
            last_note->unload_ms = note.unload_ms;
            // Z-DON: from the back -- last_note was pushed a few notes ago (barlines between); the search from the
            // front made a chart's load O(notes x rolls)
            auto from_back = std::views::reverse(draw_note_list);
            auto it = std::ranges::find_if(from_back, [&](const Note& n) { return n.index == last_note->index; });
            if (it != from_back.end()) {
                it->unload_ms = note.unload_ms;
            }
        }
        bool playable = !unplayable(note);
        if (playable) {
            if (note.type == NoteType::DON || note.type == NoteType::DON_L) {
                don_notes.push_back(note);
            } else if (note.type == NoteType::KAT || note.type == NoteType::KAT_L) {
                kat_notes.push_back(note);
            } else if (note.type != NoteType::BARLINE) {
                other_notes.push_back(note);
            }
        }
        draw_note_list.push_back(note);
        if (note.type != NoteType::BARLINE) {
            last_note = &note;
        }

        // Z-DON: the last note, not the last bar line: the arcade counts the banner and the result from it
        if (note.type == NoteType::BARLINE) {
            note_bar_end(note);
        } else if (playable) {
            end_time = std::max(end_time, note.hit_ms);
        }
    }
    route_end_ms = end_time;

    std::ranges::sort(draw_note_list, {}, &Note::load_ms);

    // Z-DON: room for every note's judgment up front, so judging allocates nothing
    int max_index = -1;
    auto widen = [&max_index](const NoteList& list) {
        for (const Note& n : list.notes) {
            max_index = std::max(max_index, n.index);
        }
    };
    widen(notes);
    for (const std::deque<NoteList>* branch : {&branch_m_temp, &branch_e_temp, &branch_n_temp}) {
        for (const NoteList& list : *branch) {
            widen(list);
        }
    }
    note_judgments.reserve(max_index + 1);
    note_offsets.reserve(max_index + 1);
    roll_hits.reserve(max_index + 1);

    this->branch_m = std::move(branch_m_temp);
    this->branch_e = std::move(branch_e_temp);
    this->branch_n = std::move(branch_n_temp);
    partner_times.clear();
    big_times.clear();
    auto add_partner_times = [&](const NoteList& list) {
        for (const Note& note : list.notes) {
            if (note.partner) {
                partner_times.insert(std::llround(note.hit_ms));
            }
            if (note.type == NoteType::DON_L || note.type == NoteType::KAT_L) {
                big_times.insert(big_key(note));
            }
        }
    };
    add_partner_times(notes);
    for (const auto* branch : {&branch_m, &branch_e, &branch_n}) {
        for (const NoteList& section : *branch) {
            add_partner_times(section);
        }
    }

    for (std::deque<NoteList>* branch_ptr : {&this->branch_m, &this->branch_e, &this->branch_n}) {
        std::deque<NoteList>& branch = *branch_ptr;

        if (!branch.empty()) {
            for (NoteList& section : branch) {
                apply_modifiers(section, modifiers);
                std::erase_if(section.notes, [&](const Note& n) { return unplayable(n); });
                Note* last_note = nullptr;
                for (Note& note : section.notes) {
                    get_load_time(note);
                    if (note.type == NoteType::TAIL && last_note != nullptr) {
                        note.load_ms = last_note->load_ms;
                        last_note->unload_ms = note.unload_ms;
                    }
                    last_note = &note;

                    if (note.type == NoteType::BARLINE) {
                        note_bar_end(note);
                    } else {
                        end_time = std::max(end_time, note.hit_ms);
                    }
                }
            }
        }
    }
    if (end_time <= 0) { // a chart without notes
        end_time = chart_end_ms;
    }

    // Z-DON: the song's length and GOGO sections for the skin's progress bar (zdon_lua.cpp)
    {
        ZdonLiveData& live = global_data.session_data[static_cast<int>(player_num)].zdon_live;
        live.song_end_ms = end_time;
        live.gogo_ranges.clear();
        live.last_hit_at_ms = -1.0;
        live.recent_hits_count = 0;
        live.recent_hits_next = 0;
        std::vector<const TimelineObject*> gogo_events;
        for (const TimelineObject& t : notes.timeline) {
            if (t.gogo_time.has_value()) {
                gogo_events.push_back(&t);
            }
        }
        // GOGO written inside branches: the master route's sections (one route, as the bar shows one line)
        for (const NoteList& section : this->branch_m) {
            for (const TimelineObject& t : section.timeline) {
                if (t.gogo_time.has_value()) {
                    gogo_events.push_back(&t);
                }
            }
        }
        std::ranges::stable_sort(gogo_events, {}, &TimelineObject::start_time);
        std::optional<double> open;
        for (const TimelineObject* t : gogo_events) {
            if (t->gogo_time.value() && !open) {
                open = t->start_time;
            } else if (!t->gogo_time.value() && open) {
                live.gogo_ranges.emplace_back(*open, t->start_time);
                open.reset();
            }
        }
        if (open) {
            live.gogo_ranges.emplace_back(*open, end_time);
        }
    }

    this->timeline = std::move(notes.timeline);
    last_jpos_key = {-1e300, -1};

    // Rasterize every #LYRIC glyph now, in one go: otherwise each new line with an
    // unseen character rebuilt the lyric-size font atlas mid-song (a ~20 ms hitch
    // per line).
    {
        std::string all_lyrics;
        for (const TimelineObject& t : this->timeline) {
            if (t.lyric.has_value()) {
                all_lyrics += t.lyric.value();
            }
        }
        if (!all_lyrics.empty()) {
            const SkinInfo* lyric_cfg = tex.get_skin_config(SC::LYRIC);
            int lyric_font = (lyric_cfg && lyric_cfg->font_size > 0) ? lyric_cfg->font_size
                                                                     : static_cast<int>(40 * tex.screen_scale);
            // Z-DON: OutlinedText draws at the size times the skin's texture density
            font_manager.register_text(all_lyrics, lyric_font * std::max(tex.texture_density, 1));
        }
    }

    std::ranges::sort(this->timeline, {}, &TimelineObject::start_time);

    is_drumroll = false;
    curr_drumroll_count = 0;
    is_balloon = false;
    curr_balloon_count = 0;
    kusudama_shared_hits = 0;
    last_subdivision = -1;
    is_branch = false;
    branch_condition = "";
    branch_p_count = 0;
    branch_r_count = 0;
    branch_note_count = 0;
    branch_score_base = 0;
    branch_level_hold = false;
    branch_route = BranchDifficulty::NORMAL;
    // this chart's own lane, from Normal: dan's next song, practice going back
    branch_indicator.reset();
    if (!parser->metadata.course_data.empty() && parser->metadata.course_data[difficulty].is_branching) {
        branch_indicator = BranchIndicator();
    }
    branch_checkpoint_index = 0;

    // all playable notes including the master branch, in this order (scoring looks at each note's successor)
    std::vector<const Note*> total_notes;
    for (const Note& n : notes.notes) {
        if (!unplayable(n)) {
            total_notes.push_back(&n);
        }
    }
    for (const NoteList& section : branch_m) {
        for (const Note& n : section.notes) {
            total_notes.push_back(&n);
        }
    }

    // setup gauge
    int stars = 0;
    if (parser->metadata.course_data.empty()) {
        stars = 10;
    } else {
        stars = parser->metadata.course_data[difficulty].level;
    }
    gauge_difficulty = difficulty;
    if (stars == 0) {
        gauge_difficulty = 3;
        stars = 10;
        if (parser->metadata.course_data[difficulty].is_nameless) {
            difficulty = 3;
        }
    }
    int gauge_total_notes = 0;
    for (const Note* note : total_notes) {
        if (note->type >= NoteType::DON && note->type <= NoteType::KAT_L) {
            gauge_total_notes++;
        }
    }
    judgeable_note_count = gauge_total_notes;
    gauge = Gauge(gauge_total_notes, gauge_difficulty, stars, player_num);

    // setup score
    base_score = 0;
    score_init = 0;
    score_diff = 0;
    if (score_method == ScoreMethod::SHINUCHI) {
        base_score = calculate_base_score(total_notes);
    } else if (score_method == ScoreMethod::GEN3) {
        if (!parser->metadata.course_data.contains(difficulty)) {
            score_init = calculate_base_score(total_notes);
            score_diff = 0;
            return;
        }
        score_diff = parser->metadata.course_data[difficulty].scorediff;
        if (score_diff <= 0) {
            spdlog::warn(
                "Error: No scorediff specified or scorediff less than 0 | Using shinuchi scoring method instead");
            score_diff = 0;
        }

        std::vector<int> score_init_list = parser->metadata.course_data[difficulty].scoreinit;
        if (score_init_list.empty()) {
            spdlog::warn(
                "Error: No scoreinit specified or scoreinit less than 0 | Using shinuchi scoring method instead");
            score_init = calculate_base_score(total_notes);
            score_diff = 0;
        } else {
            score_init = score_init_list[0];
        }
    }
}

std::optional<Note> Player::get_first_note() {
    if (draw_note_list.empty()) {
        return std::nullopt;
    }
    // #BMSCROLL / #HBSCROLL: a note can be on screen long before it comes up (a slow #SCROLL, a
    // beat count that stops or runs back), so the earliest-loading note says nothing about how
    // long the lead-in has to be; take the first note to hit
    if (scroll_type != ScrollType::NMSCROLL) {
        auto first = std::ranges::min_element(draw_note_list, [](const Note& a, const Note& b) {
            if ((a.type == NoteType::BARLINE) != (b.type == NoteType::BARLINE)) {
                return b.type == NoteType::BARLINE;
            }
            return a.hit_ms < b.hit_ms;
        });
        return *first;
    }
    auto first = std::ranges::find_if(draw_note_list, [](const Note& n) { return n.type != NoteType::BARLINE; });
    return first != draw_note_list.end() ? *first : draw_note_list.front();
}

// #BMSCROLL / #HBSCROLL: distance = beats to the note, so the field speeds up and slows down
// with the tempo and stops during a #DELAY. Otherwise: time to the note at the note's own BPM.
static constexpr float HS_PX_OFFSET = 82;

float Player::get_position_x(const Note& note, double current_ms) {
    float real_width = tex.screen_width + (HS_PX_OFFSET * tex.screen_scale);
    if (scroll_type != ScrollType::NMSCROLL) {
        double beats = tempo_map.beat_at(note.hit_ms) - beat_at_now(current_ms);
        return JudgePos::X + beats / 4 * note.scroll_x * (real_width - JudgePos::X);
    }
    float speedx = note.bpm / 240000 * note.scroll_x * (real_width - JudgePos::X);
    return JudgePos::X + (note.hit_ms - current_ms) * speedx;
}

float Player::get_position_y(const Note& note, double current_ms) {
    float real_width = tex.screen_width + (HS_PX_OFFSET * tex.screen_scale);
    if (scroll_type != ScrollType::NMSCROLL) {
        double beats = tempo_map.beat_at(note.hit_ms) - beat_at_now(current_ms);
        return beats / 4 * note.scroll_y * (real_width - JudgePos::X);
    }
    float speedy = note.bpm / 240000 * note.scroll_y * (real_width - JudgePos::X);
    return (note.hit_ms - current_ms) * speedy;
}

void Player::handle_gogotime(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.gogo_time.has_value()) {
        return;
    }

    if (is_gogo_time == timeline_object.gogo_time.value()) { // #GOGOSTART twice: the arcade's entrance plays once
        consume_timeline_entry(buffer_index);
        return;
    }
    is_gogo_time = timeline_object.gogo_time.value();

    if (is_gogo_time) {
        gogo_time = GogoTime();
        // one burst for both players, as on the arcade: two in the same place shone twice as bright
        if (!kusudama_partner || !kusudama_partner->fireworks.has_value()) {
            fireworks = Fireworks();
        } else if (is_2p) { // the lane drawn last has it, or the 2P lane would cover a part
            fireworks = std::move(kusudama_partner->fireworks);
            kusudama_partner->fireworks.reset();
        }
        apply_anim(AnimIndex::DON_SABI);
        apply_anim(AnimIndex::DON_SABI_START);
    } else {
        if (gogo_time.has_value()) {
            gogo_time->end(get_current_ms());
        }
        if (0 < miss_streak && miss_streak < MISS_STREAK_TINT) {
            apply_anim(AnimIndex::DON_MISS);
        } else if (0 < miss_streak) {
            apply_anim(AnimIndex::DON_MISS6);
        } else if (chara->get_animindex() != AnimIndex::DON_MISS_NORMAL) {
            apply_anim(rest_anim());
        }
    }

    consume_timeline_entry(buffer_index);
}

void Player::handle_judgeposition(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.judge_pos_x.has_value() || !timeline_object.judge_pos_y.has_value() ||
        !timeline_object.delta_x.has_value() || !timeline_object.delta_y.has_value()) {
        return;
    }

    const std::pair<double, int> key{timeline_object.start_time, timeline_object.seq};
    const bool newest = key >= last_jpos_key;
    if (newest) {
        last_jpos_key = key;
    }

    if (newest && timeline_object.start_time <= ms_from_start && ms_from_start <= timeline_object.end_time) {
        double duration = timeline_object.end_time - timeline_object.start_time;
        if (duration > 0) {
            double t = (ms_from_start - timeline_object.start_time) / duration;
            t = std::max(0.0, std::min(1.0, t));

            judge_x = (timeline_object.judge_pos_x.value() + (timeline_object.delta_x.value() * t)) * tex.screen_scale;
            judge_y = (timeline_object.judge_pos_y.value() + (timeline_object.delta_y.value() * t)) * tex.screen_scale;
        } else {
            judge_x = (timeline_object.judge_pos_x.value() + timeline_object.delta_x.value()) * tex.screen_scale;
            judge_y = (timeline_object.judge_pos_y.value() + timeline_object.delta_y.value()) * tex.screen_scale;
        }
    }

    if (ms_from_start > timeline_object.end_time) {
        if (newest) {
            judge_x = (timeline_object.judge_pos_x.value() + timeline_object.delta_x.value()) * tex.screen_scale;
            judge_y = (timeline_object.judge_pos_y.value() + timeline_object.delta_y.value()) * tex.screen_scale;
        }

        consume_timeline_entry(buffer_index);
    }
}

void Player::handle_bpmchange(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.bpm.has_value()) {
        return;
    }

    // Negative in #HBSCROLL / #BMSCROLL charts that run the field backwards; animations and
    // autoplay only want the tempo
    bpm = std::abs(timeline_object.bpm.value());

    consume_timeline_entry(buffer_index);
}

void Player::handle_branch_param(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.branch_params.has_value()) {
        return;
    }

    std::string params = timeline_object.branch_params.value();

    std::vector<std::string> parts;
    std::stringstream ss(params);
    std::string part;
    while (std::getline(ss, part, ',')) {
        parts.push_back(part);
    }

    if (parts.size() >= 3) {
        std::string branch_cond = parts[0];
        float e_req = 0.0f, m_req = 0.0f;
        try {
            e_req = std::stof(parts[1]);
            m_req = std::stof(parts[2]);
        } catch (const std::exception& e) {
            spdlog::warn("Invalid #BRANCHSTART params '{}': {}", params, e.what());
            e_req = m_req = 0.0f;
        }

        if (!is_branch) {
            is_branch = true;
            branch_condition = branch_cond;

            double branch_condition_end_time;
            if (!branch_m.empty() && !branch_m.front().notes.empty()) {
                branch_condition_end_time = branch_m.front().notes.front().load_ms;
            } else if (!branch_e.empty() && !branch_e.front().notes.empty()) {
                branch_condition_end_time = branch_e.front().notes.front().load_ms;
            } else if (!branch_n.empty() && !branch_n.front().notes.empty()) {
                branch_condition_end_time = branch_n.front().notes.front().load_ms;
            } else if (!draw_note_list.empty()) {
                branch_condition_end_time = draw_note_list.front().load_ms;
            } else {
                branch_condition_end_time = ms_from_start;
            }

            // Z-DON: the arcade decides four beats before the branch's measure, at any speed option. A note enters
            // about 0.3 beat earlier at x1.0, still outside the lane; only a slow #SCROLL, whose notes would appear
            // in the lane, moves the decision forward.
            if (timeline_object.branch_decide_ms.has_value()) {
                const double decide_ms = *timeline_object.branch_decide_ms;
                const double half_beat = 30000.0 / std::max(1.0, std::abs(static_cast<double>(bpm)));
                if (branch_condition_end_time > decide_ms - half_beat) {
                    branch_condition_end_time = decide_ms;
                }
            }

            if (branch_cond == "r" || branch_cond == "p" || branch_cond == "s") {
                curr_branch_reqs = std::make_tuple(e_req, m_req, branch_condition_end_time);
            }
            spdlog::info(
                "branch condition measures started with conditions {}, {}, {}, starting at {} and ending at {}",
                branch_cond, e_req, m_req, timeline_object.start_time, branch_condition_end_time);
        }
    }
    consume_timeline_entry(buffer_index);
}

void Player::handle_section(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.section_reset.has_value()) {
        return;
    }

    branch_p_count = 0;
    branch_r_count = 0;
    branch_note_count = 0;
    branch_score_base = score;
    consume_timeline_entry(buffer_index);
}

void Player::handle_level_hold(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start || !timeline_object.level_hold.has_value()) {
        return;
    }
    branch_level_hold = true;
    consume_timeline_entry(buffer_index);
}

void Player::handle_lyric(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.lyric.has_value()) {
        return;
    }

    current_lyric.reset();

    const SkinInfo* lyric_cfg = tex.get_skin_config(SC::LYRIC);
    int font_size =
        (lyric_cfg && lyric_cfg->font_size > 0) ? lyric_cfg->font_size : static_cast<int>(40 * tex.screen_scale);
    float outline = (lyric_cfg && lyric_cfg->outline >= 0) ? lyric_cfg->outline : 4.0f * tex.screen_scale;
    current_lyric.emplace(timeline_object.lyric.value(), font_size, Color::WHITE, Color::BLUE, false, outline);
    consume_timeline_entry(buffer_index);
}

static double ease_progress(double t, EaseDir dir, EaseCalc calc) {
    t = std::clamp(t, 0.0, 1.0);
    auto in = [calc](double x) {
        switch (calc) {
        case EaseCalc::CUBIC:
            return x * x * x;
        case EaseCalc::QUARTIC:
            return x * x * x * x;
        case EaseCalc::QUINTIC:
            return x * x * x * x * x;
        case EaseCalc::SINUSOIDAL:
            return 1.0 - std::cos(x * M_PI / 2.0);
        case EaseCalc::EXPONENTIAL:
            return x == 0.0 ? 0.0 : std::pow(2.0, 10.0 * (x - 1.0));
        case EaseCalc::CIRCULAR:
            return 1.0 - std::sqrt(1.0 - x * x);
        default:
            return x;
        }
    };
    if (dir == EaseDir::IN_) {
        return in(t);
    }
    if (dir == EaseDir::OUT_) {
        return 1.0 - in(1.0 - t);
    }
    return t < 0.5 ? in(t * 2.0) / 2.0 : 1.0 - in((1.0 - t) * 2.0) / 2.0;
}

static void apply_camera_prop(CamProp prop, float v) {
    CameraConfig& c = global_data.camera;
    switch (prop) {
    case CamProp::H_OFFSET:
        c.offset.x = v;
        break;
    case CamProp::V_OFFSET:
        c.offset.y = v;
        break;
    case CamProp::ZOOM:
        c.zoom = v;
        break;
    case CamProp::ROTATION:
        c.rotation = v;
        break;
    case CamProp::H_SCALE:
        c.h_scale = v;
        break;
    case CamProp::V_SCALE:
        c.v_scale = v;
        break;
    default:
        break;
    }
}

// TJAPlayer3-Extended camera commands drive the global camera; only P1 owns it.
void Player::handle_camera(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.cam.has_value()) {
        return;
    }

    if (!is_2p) {
        const CameraEvent& ev = timeline_object.cam.value();
        if (ev.prop == CamProp::RESET) {
            camera_eases.clear();
            Color border = global_data.camera.border_color;
            global_data.camera = CameraConfig();
            global_data.camera.border_color = border;
        } else if (ev.prop == CamProp::BORDER_COLOR) {
            global_data.camera.border_color = {static_cast<unsigned char>(std::clamp(ev.from, 0.0, 255.0)),
                                               static_cast<unsigned char>(std::clamp(ev.to, 0.0, 255.0)),
                                               static_cast<unsigned char>(std::clamp(ev.extra, 0.0, 255.0)), 255};
        } else if (ev.ease) {
            std::erase_if(camera_eases, [&](const TimelineObject& t) { return t.cam->prop == ev.prop; });
            camera_eases.push_back(timeline_object);
        } else {
            std::erase_if(camera_eases, [&](const TimelineObject& t) { return t.cam->prop == ev.prop; });
            apply_camera_prop(ev.prop, ev.to);
        }
    }
    consume_timeline_entry(buffer_index);
}

void Player::update_camera(double ms_from_start) {
    for (const TimelineObject& t : camera_eases) {
        const CameraEvent& ev = t.cam.value();
        double len = t.end_time - t.start_time;
        double p = len > 0 ? (ms_from_start - t.start_time) / len : 1.0;
        double e = ease_progress(p, ev.dir, ev.calc);
        apply_camera_prop(ev.prop, ev.from + (ev.to - ev.from) * e);
    }
    std::erase_if(camera_eases, [&](const TimelineObject& t) { return ms_from_start >= t.end_time; });
}

double Player::zdon_judge_ms(double ms_from_start) const {
    double t = std::min({ms_from_start, zdon_judge_limit_ms, live_through_ms});
    if (replay_cursor < replay_log.size()) { // a hit not played yet: nothing past it is missed before it
        t = std::min(t, replay_log[replay_cursor].first);
    }
    return t;
}

void Player::play_note_manager(double current_ms, std::optional<Background>& background) {
    const double miss_window = (difficulty <= static_cast<int>(Difficulty::NORMAL)) ? Timing::BAD_EASY : Timing::BAD;
    for (std::deque<Note>* lane : {&don_notes, &kat_notes}) {
        while (!lane->empty() && lane->front().hit_ms + miss_window < current_ms) {
            combo = 0;
            if (background.has_value()) {
                background->handle_bad(PlayerNum(1 + is_2p));
            }
            bad_count++;
            on_miss();
            note_judgments.set(lane->front().index, Judgments::BAD);
            if (Gauge* g = active_gauge()) {
                g->add_bad();
            }
            if (on_note_judged) { // upstream enso battle (battle.cpp)
                on_note_judged(lane->front(), Judgments::BAD);
            }

            lane->pop_front();
            branch_note_count++;
        }
    }

    if (other_notes.empty()) {
        return;
    }

    Note& note = other_notes.front();
    if (note.hit_ms <= current_ms) {
        if (note.type == NoteType::ROLL_HEAD || note.type == NoteType::ROLL_HEAD_L) {
            is_drumroll = true;
        } else if (note.type == NoteType::BALLOON_HEAD || note.type == NoteType::KUSUDAMA) {
            if (!is_balloon) { // should not set animation DON_BALLOON_NOBEAT here
                balloon_idle = true;
                balloon_popped = false;
                if (balloon_counter.has_value() &&
                    balloon_counter->has_popped()) { // the previous balloon's, right before
                    finish_balloon_counter();
                }
                if (note.type == NoteType::KUSUDAMA) { // like the arcade's: from its start, hit or not
                    start_kusu_anim();
                    Player* owner = kusudama_owner();
                    if (note.count.has_value() &&
                        (!owner->kusudama_counter.has_value() || owner->kusudama_counter->has_missed() ||
                         owner->kusudama_counter->has_popped())) {
                        owner->kusudama_counter = KusudamaCounter(kusudama_total(note));
                        owner->kusudama_shared_hits = 0;
                    }
                }
            }
            is_balloon = true;
        } else if (note.type == NoteType::TAIL) {
            other_notes.pop_front();
            is_drumroll = false;
            is_balloon = false;
            curr_drumroll_count = 0;
            curr_balloon_count = 0;
            return;
        }
        if (other_notes.size() < 2) {
            return;
        }
        Note& tail = other_notes[1];
        if (tail.hit_ms <= current_ms) {
            const bool balloon_missed = note.type == NoteType::BALLOON_HEAD; // a burst one is gone already
            other_notes.pop_front();
            other_notes.pop_front();
            if (balloon_missed && background.has_value()) {
                background->handle_balloon_end(PlayerNum(is_2p + 1));
            }
            is_drumroll = false;
            is_balloon = false;
            curr_drumroll_count = 0;
            curr_balloon_count = 0;
        }
    }
}

void Player::run_misses_until(double ms, std::optional<Background>& background) {
    size_t left = 0;
    do { // one roll or balloon end each call
        left = other_notes.size();
        play_note_manager(ms, background);
    } while (other_notes.size() < left);
}

double Player::zdon_note_draw_offset() const {
    // visual_offset, plus how late this frame's picture reaches the screen (not for notes standing still: they
    // are shown where they are whenever the picture arrives)
    return visual_offset + (zdon_notes_still() ? 0.0 : vblank_pacing::display_lead_ms());
}

void Player::draw_note_manager(double current_ms) {
    current_ms += zdon_note_draw_offset();
    while (!draw_note_list.empty() && current_ms >= draw_note_list.front().load_ms) {
        Note current_note = draw_note_list.front();
        draw_note_list.pop_front();

        if (current_note.type == NoteType::BARLINE) {
            auto pos = std::ranges::lower_bound(barlines, current_note,
                                                [](const auto& a, const auto& b) { return a.index < b.index; });
            barlines.insert(pos, current_note);
            continue;
        }

        auto pos = std::ranges::lower_bound(draw_note_buffer, current_note,
                                            [](const auto& a, const auto& b) { return a.index < b.index; });
        draw_note_buffer.insert(pos, current_note);

        if (current_note.type >= NoteType::ROLL_HEAD && current_note.type <= NoteType::BALLOON_HEAD) {
            auto tail_it = std::ranges::find_if(draw_note_list, [&current_note](const auto& note) {
                return note.type == NoteType::TAIL && note.index > current_note.index;
            });

            if (tail_it != draw_note_list.end()) {
                const auto& tail_note = *tail_it;

                pos = std::ranges::lower_bound(draw_note_buffer, tail_note,
                                               [](const auto& a, const auto& b) { return a.index < b.index; });
                draw_note_buffer.insert(pos, tail_note);

                draw_note_list.erase(tail_it);
            }
        }
    }

    std::erase_if(barlines, [current_ms](const Note& n) { return current_ms >= n.unload_ms; });

    if (draw_note_buffer.empty()) {
        return;
    }

    if (is_drumroll && !other_notes.empty()) {
        int active_drumroll_index = other_notes.front().index;
        auto drumroll_it = std::ranges::lower_bound(draw_note_buffer, active_drumroll_index, {}, &Note::index);
        if (drumroll_it != draw_note_buffer.end() && drumroll_it->index == active_drumroll_index &&
            (drumroll_it->type == NoteType::ROLL_HEAD || drumroll_it->type == NoteType::ROLL_HEAD_L) &&
            drumroll_it->color.has_value()) {
            constexpr double STEP_MS = 1000.0 / 60.0;
            const double passed = current_ms - last_drumroll_color_time;
            if (passed < 0.0 || passed > 500.0) { // the next dan song, a rewind, or the roll's start
                last_drumroll_color_time = current_ms;
            } else if (const int steps = static_cast<int>(passed / STEP_MS); steps > 0) {
                last_drumroll_color_time += steps * STEP_MS;
                roll_heat = std::max(0, roll_heat - steps);
                drumroll_it->color = roll_color();
            }
        }
    }

    std::erase_if(draw_note_buffer, [current_ms](const Note& n) { return current_ms >= n.unload_ms; });
}

void Player::note_manager(double current_ms, std::optional<Background>& background) {
    play_note_manager(current_ms, background);
    draw_note_manager(current_ms);
}

void Player::note_correct(const Note& note, double current_ms) {
    const bool recovers = miss_streak > 0;
    miss_streak = 0;
    apply_anim(rest_anim()); // what a combo / balloon / gogo-start animation returns to
    // the balloon's result is played on the hit circle: the next note sends the Don back instead of being covered
    if (note.type < NoteType::BALLOON_HEAD && on_demand_state_anim.has_value() && chara->is_balloon_result()) {
        on_demand_state_anim.reset();
        update_resolved_animation();
    }
    if (!remove_note(don_notes, note) && !remove_note(kat_notes, note) && !other_notes.empty() &&
        other_notes[0] == note) {
        other_notes.pop_front();
    }

    if ((note.type == NoteType::BALLOON_HEAD || note.type == NoteType::KUSUDAMA) && !other_notes.empty()) {
        other_notes.pop_front();
    }

    if (note.type < NoteType::BALLOON_HEAD) {
        combo++;
        // the arcade's (CHN05): the first hit after misses recovers, every 10 combo jumps (higher on a full gauge)
        if ((recovers || combo % 10 == 0) && !is_gogo_time) {
            if (on_demand_state_anim.has_value() && is_kusu_result(on_demand_state_anim->index)) {
                on_demand_state_anim.reset();
            }
            apply_anim(combo % 10 != 0  ? AnimIndex::DON_MISS_NORMAL
                       : was_gauge_full ? AnimIndex::DON_FULL_COMBO
                                        : AnimIndex::DON_COMBO);
        }
        // 50 and every 100; 10 and 30 below oni
        if (combo % 100 == 0 || combo == 50 ||
            ((combo == 10 || combo == 30) && difficulty <= static_cast<int>(Difficulty::HARD))) {
            if (!global_data.zdon_ai.active || !tex.options[SCO::DISABLE_AI_COMBO_ANNOUNCE]) {
                combo_announce = ComboAnnounce(combo, current_ms, player_num, modifiers.zdon_voice);
            }
        }
        max_combo = std::max(max_combo, combo);
        if (combo % 100 == 0 && score_method == ScoreMethod::GEN3) {
            score += 10000;
            score_counter.add_popup(10000);
        }
    }

    if (note.type != NoteType::KUSUDAMA) {
        bool is_big =
            note.type == NoteType::DON_L || note.type == NoteType::KAT_L || note.type == NoteType::BALLOON_HEAD;
        const int rare = rare_order(note);
        if (rare >= 0) {
            rare_hit_mask |= 1u << rare;
        }
        draw_arc_list.emplace_back(note.type, current_ms, arc_player(), is_big, note.type == NoteType::BALLOON_HEAD,
                                   judge_x, judge_y, rainbow_arc, synchro(note), fade_arc,
                                   rare >= 0 ? rare_keys[rare % rare_keys.size()] : std::string{});
    }
    auto it = std::ranges::lower_bound(draw_note_buffer, note.index, {}, &Note::index);
    if (it != draw_note_buffer.end() && *it == note) {
        draw_note_buffer.erase(it);
    }
}

int Player::roll_color() const {
    return 255 - 255 * std::min(roll_heat, 100) / 100;
}

// the arcade's combo steps by course: 0 the number is not shown yet, 1 shown, 2, 3 its two later looks
int Player::combo_level() const {
    const std::array<int, 3> steps = difficulty <= static_cast<int>(Difficulty::NORMAL) ? std::array{5, 10, 30}
                                     : difficulty == static_cast<int>(Difficulty::HARD) ? std::array{10, 30, 50}
                                                                                        : std::array{10, 50, 100};
    return static_cast<int>(std::ranges::count_if(steps, [this](int s) { return combo >= s; }));
}

// the drumrolls and the balloon hits in a list of notes
Player::RollsLeft Player::count_rolls(const std::deque<Note>& notes) {
    RollsLeft left;
    for (const Note& n : notes) {
        if (n.type == NoteType::ROLL_HEAD || n.type == NoteType::ROLL_HEAD_L) {
            left.rolls = true;
        } else if (n.type == NoteType::BALLOON_HEAD || n.type == NoteType::KUSUDAMA) {
            left.balloon_hits += std::max(1, n.count.value_or(1));
        }
    }
    return left;
}

// what is still to come in this song (of a branch the route with the most), the roll or balloon going on included
Player::RollsLeft Player::zdon_rolls_left() const {
    RollsLeft left = count_rolls(other_notes);
    left.rolls = left.rolls || is_drumroll;
    if (is_balloon) {
        left.balloon_hits = std::max(1, left.balloon_hits - curr_balloon_count);
    }
    for (size_t i = 0; i < std::max({branch_m.size(), branch_e.size(), branch_n.size()}); i++) {
        int most = 0;
        for (const auto* route : {&branch_m, &branch_e, &branch_n}) {
            if (i < route->size()) {
                const RollsLeft section = count_rolls((*route)[i].notes);
                left.rolls = left.rolls || section.rolls;
                most = std::max(most, section.balloon_hits);
            }
        }
        left.balloon_hits += most;
    }
    return left;
}

void Player::check_drumroll(double current_ms, DrumType drum_type, std::optional<Background>& background) {
    const bool is_big = !other_notes.empty() && other_notes.front().type == NoteType::ROLL_HEAD_L;
    draw_arc_list.emplace_back(NoteType(drum_type), current_ms, arc_player(), is_big, false, 0.0f, 0.0f, rainbow_arc,
                               false, fade_arc);
    lane_hit_effect = LaneHitEffect(drum_type, Judgments::OK); // a counted roll hit lights the lane as a note does
    if (miss_streak > 0) { // a roll hit ends a run of misses for the Don, as on the arcade
        miss_streak = 0;
        apply_anim(rest_anim());
        if (!is_gogo_time) {
            apply_anim(AnimIndex::DON_MISS_NORMAL);
        }
    }
    curr_drumroll_count++;
    if (curr_drumroll_count == 1) {
        roll_heat = 0;
        drumroll_counter.reset(); // an equal count left by the last roll would not restart the animations
    }
    if (!other_notes.empty()) {
        roll_hits.set(other_notes.front().index, curr_drumroll_count);
    }
    total_drumroll++;
    branch_r_count++;
    roll_heat = std::min(150, roll_heat + 20); // the arcade's: red after five hits, held a while after the last
    if (background.has_value()) {
        background->handle_drumroll(PlayerNum(is_2p + 1));
    }
    score += 100;
    score_counter.add_popup(100, true);
    if (draw_note_buffer.empty()) {
        return;
    }
    if (!other_notes.empty()) {
        int active_drumroll_index = other_notes[0].index;
        auto drumroll_it = std::ranges::lower_bound(draw_note_buffer, active_drumroll_index, {}, &Note::index);
        if (drumroll_it != draw_note_buffer.end() && drumroll_it->index == active_drumroll_index &&
            (drumroll_it->type == NoteType::ROLL_HEAD || drumroll_it->type == NoteType::ROLL_HEAD_L) &&
            drumroll_it->color.has_value()) {
            drumroll_it->color = roll_color();
        }
    }
}

void Player::check_balloon(double current_ms, DrumType drum_type, const Note& balloon,
                           std::optional<Background>& background) {
    if (drum_type != DrumType::DON) {
        return;
    }
    if (!balloon.count.has_value()) {
        return;
    }
    if (!balloon_counter.has_value() || balloon_counter->has_missed()) {
        balloon_counter = BalloonCounter(balloon.count.value(), is_2p);
    }
    balloon_idle = false;
    pump_anim(AnimIndex::DON_BALLOON_LOOP, AnimIndex::DON_BALLOON_NOBEAT);
    if (background.has_value()) {
        background->handle_balloon(PlayerNum(is_2p + 1), balloon.count.value() - curr_balloon_count - 1);
    }
    lane_hit_effect = LaneHitEffect(drum_type, Judgments::OK);
    curr_balloon_count++;
    roll_hits.set(balloon.index, curr_balloon_count);
    total_drumroll++;
    branch_r_count++; // the arcade's charts count balloon hits for a roll branch too
    score += 100;
    score_counter.add_popup(100);
    if (curr_balloon_count == balloon.count.value()) {
        is_balloon = false;
        balloon_counter->update(current_ms, curr_balloon_count);
        play_as(player_num, balloon_pop_id, VolumePreset::SOUND);
        note_correct(balloon, current_ms);
        curr_balloon_count = 0;
        if (!balloon_popped) {
            balloon_popped = true;
            apply_anim(AnimIndex::DON_BALLOON_SUCCESS);
        }
    }
}

// both players' counts together when they share it
int Player::kusudama_total(const Note& balloon) const {
    if (modifiers.shared_kusudamas) {
        if (const auto it = modifiers.shared_kusudamas->find(std::llround(balloon.hit_ms));
            it != modifiers.shared_kusudamas->end()) {
            return it->second;
        }
    }
    return balloon.count.value_or(0);
}

void Player::check_kusudama(double ms_from_start, double current_ms, DrumType drum_type, const Note& balloon,
                            std::optional<Background>& background) {
    if (drum_type != DrumType::DON) {
        return;
    }
    if (!balloon.count.has_value()) {
        return;
    }

    Player* owner = kusudama_owner();
    if (owner->kusudama_counter.has_value() && owner->kusudama_counter->has_missed()) {
        owner->kusudama_counter.reset();
    }
    if (!owner->kusudama_counter.has_value()) {
        owner->kusudama_counter = KusudamaCounter(kusudama_total(balloon));
        owner->kusudama_shared_hits = 0;
    }
    if (background.has_value()) {
        background->handle_kusudama(PlayerNum(is_2p + 1));
    }
    total_drumroll++;
    branch_r_count++;
    const int points = kusudama_partner ? 50 : 100; // shared by the two players, like the arcade's
    score += points;
    score_counter.add_popup(points);
    lane_hit_effect = LaneHitEffect(drum_type, Judgments::OK);
    owner->kusudama_shared_hits++;
    owner->kusudama_counter->update(current_ms, owner->kusudama_shared_hits);
    // merge 4917fdc8 (upstream c44402e4): the Don's kusudama animation
    if (!kusu_anim) {
        start_kusu_anim();
    } else {
        pump_anim(AnimIndex::DON_KUSU1P_LOOP, AnimIndex::DON_KUSU1P_NOBEAT);
    }

    if (owner->kusudama_shared_hits >= kusudama_total(balloon)) {
        play_as(PlayerNum::ALL, kusudama_pop_id, VolumePreset::SOUND); // shared by both players

        is_balloon = false;
        // the arcade's two successes: 02, or 01 in the last quarter of its time
        const double length = other_notes.size() > 1 ? other_notes[1].hit_ms - balloon.hit_ms : 0.0;
        const bool barely = length > 0.0 && (ms_from_start - balloon.hit_ms) / length > 0.75;
        note_correct(balloon, current_ms);

        if (partner_in_kusudama()) {
            Note partner_note = kusudama_partner->other_notes.front();
            kusudama_partner->is_balloon = false;
            kusudama_partner->note_correct(partner_note, current_ms);
        }

        owner->kusudama_shared_hits = 0;
        owner->end_kusu_anim(barely ? AnimIndex::DON_KUSU1P_SUCCESS01 : AnimIndex::DON_KUSU1P_SUCCESS02);
    }
}

void Player::start_kusu_anim() {
    kusu_anim = true;
    apply_anim(AnimIndex::DON_KUSU1P_NOBEAT);
    apply_anim(AnimIndex::DON_KUSU1P_IN);
}

void Player::end_kusu_anim(AnimIndex result) {
    for (Player* p : {this, kusudama_partner}) {
        if (p && p->kusu_anim) {
            p->kusu_anim = false;
            p->apply_anim(p->rest_anim());
            p->apply_anim(result);
        }
    }
}

void Player::check_note(double ms_from_start, DrumType drum_type, double current_ms,
                        std::optional<Background>& background) {
    if (don_notes.empty() && kat_notes.empty() && other_notes.empty()) {
        return;
    }

    auto record_hit_offset = [this, ms_from_start, current_ms](const Note& note) {
        // Z-DON: ZDON_RECORD_AUTO_OFFSETS=1 records auto play too (hidden skin tests of the timing UI)
        static const bool record_auto = std::getenv("ZDON_RECORD_AUTO_OFFSETS") != nullptr;
        if (modifiers.auto_play && !record_auto) {
            return;
        }

        const double offset_ms = ms_from_start - note.hit_ms;
        hit_offset_sum_ms += offset_ms;
        hit_offset_count++;
        hit_offsets.push_back(static_cast<float>(offset_ms));
        recent_hit_offsets.push_back({offset_ms, current_ms}); // upstream's offset bar
        if (recent_hit_offsets.size() > 30) {
            recent_hit_offsets.pop_front();
        }
        ZdonLiveData& live = global_data.session_data[static_cast<int>(player_num)].zdon_live;
        live.last_hit_offset_ms = offset_ms;
        live.last_hit_at_ms = current_ms;
        live.recent_hits[static_cast<size_t>(live.recent_hits_next)] = {static_cast<float>(offset_ms), current_ms};
        live.recent_hits_next = (live.recent_hits_next + 1) % static_cast<int>(live.recent_hits.size());
        live.recent_hits_count = std::min(live.recent_hits_count + 1, static_cast<int>(live.recent_hits.size()));
        // Z-DON AI battle: the AI learns the player's timing
        auto& ai = global_data.zdon_ai;
        const double ok_ms = difficulty <= static_cast<int>(Difficulty::NORMAL) ? Timing::OK_EASY : Timing::OK;
        if (ai.active && !zdon_ai && player_num == PlayerNum::P1 && std::abs(offset_ms) <= ok_ms) {
            if (static_cast<int>(ai.player_offsets.size()) >= zdon_ai_tuning(ai.level).samples) {
                ai.player_offsets.erase(ai.player_offsets.begin());
            }
            ai.player_offsets.push_back(static_cast<float>(offset_ms));
        }
    };

    float good_window_ms;
    float ok_window_ms;
    float bad_window_ms;
    if (difficulty <= static_cast<int>(Difficulty::NORMAL)) {
        good_window_ms = Timing::GOOD_EASY;
        ok_window_ms = Timing::OK_EASY;
        bad_window_ms = Timing::BAD_EASY;
    } else {
        good_window_ms = Timing::GOOD;
        ok_window_ms = Timing::OK;
        bad_window_ms = Timing::BAD;
    }
    if (score_method == ScoreMethod::GEN3) {
        base_score = score_init;
        if (9 < combo && combo < 30) {
            base_score = std::floor(score_init + 1 * score_diff);
        } else if (29 < combo && combo < 50) {
            base_score = std::floor(score_init + 2 * score_diff);
        } else if (49 < combo && combo < 100) {
            base_score = std::floor(score_init + 4 * score_diff);
        } else if (99 < combo) {
            base_score = std::floor(score_init + 8 * score_diff);
        }
    }

    // Z-DON: the note this hit goes to (pick_hit_target); auto play and the AI name theirs: the roll, or the lane's
    // first
    auto& lane = (drum_type == DrumType::DON) ? don_notes : kat_notes;
    HitTarget target;
    if (modifiers.auto_play || zdon_ai) {
        const bool note_first = zdon_ai && !lane.empty() && !other_notes.empty() &&
                                lane.front().hit_ms < other_notes.front().hit_ms; // still due as the roll begins
        if ((is_drumroll || is_balloon) && !other_notes.empty() && !note_first) {
            target.kind = HitTarget::Kind::ROLL;
        } else if (!lane.empty()) {
            target.kind = HitTarget::Kind::DRUM;
        }
    } else {
        target = pick_hit_target(ms_from_start, drum_type, don_notes, kat_notes, other_notes, is_drumroll, is_balloon,
                                 ok_window_ms, bad_window_ms);
    }
    if (target.kind == HitTarget::Kind::NONE) {
        return;
    }
    if (target.kind == HitTarget::Kind::ROLL) {
        const Note roll = other_notes.front();
        if (auto& ai = global_data.zdon_ai; ai.active && !zdon_ai && player_num == PlayerNum::P1 &&
                                            (is_drumroll || drum_type == DrumType::DON)) { // the AI hits along
            ai.roll_hits = std::abs(ai.roll_ms - roll.hit_ms) < 1.0 ? ai.roll_hits + 1 : 1;
            ai.roll_ms = roll.hit_ms;
        }
        if (on_roll_hit && (is_drumroll || drum_type == DrumType::DON)) {
            on_roll_hit(drum_type);
        }
        if (is_drumroll) {
            check_drumroll(current_ms, drum_type, background);
        } else if (roll.type == NoteType::BALLOON_HEAD) {
            check_balloon(current_ms, drum_type, roll, background);
        } else if (roll.type == NoteType::KUSUDAMA) {
            check_kusudama(ms_from_start, current_ms, drum_type, roll, background);
        }
        return;
    }
    const Note curr_note = lane[target.index];

    {
        if (ms_from_start > (curr_note.hit_ms + bad_window_ms)) {
            return;
        }

        bool big = curr_note.type == NoteType::DON_L || curr_note.type == NoteType::KAT_L;
        if ((curr_note.hit_ms - good_window_ms <= ms_from_start) &&
            (ms_from_start <= curr_note.hit_ms + good_window_ms)) {
            record_hit_offset(curr_note);
            if (draw_judge_list.size() >= 7) { // the oldest one makes room, as on the arcade
                draw_judge_list.erase(draw_judge_list.begin());
            }
            draw_judge_list.emplace_back(Judgments::GOOD, big);
            lane_hit_effect = LaneHitEffect(drum_type, Judgments::GOOD);
            note_judgments.set(curr_note.index, Judgments::GOOD);
            note_offsets.set(curr_note.index, static_cast<float>(ms_from_start - curr_note.hit_ms));
            good_count++;
            score += base_score;
            score_counter.add_popup(base_score, true);
            if (on_note_judged) {
                on_note_judged(curr_note, Judgments::GOOD);
            }
            note_correct(curr_note, current_ms);
            if (Gauge* g = active_gauge()) {
                g->add_good();
            }
            branch_p_count++;
            branch_note_count++;
            if (background.has_value()) {
                background->handle_good(PlayerNum(1 + is_2p));
            }

        } else if ((curr_note.hit_ms - ok_window_ms) <= ms_from_start &&
                   ms_from_start <= (curr_note.hit_ms + ok_window_ms)) {
            record_hit_offset(curr_note);
            draw_judge_list.emplace_back(Judgments::OK, big);
            lane_hit_effect = LaneHitEffect(drum_type, Judgments::OK);
            note_judgments.set(curr_note.index, Judgments::OK);
            note_offsets.set(curr_note.index, static_cast<float>(ms_from_start - curr_note.hit_ms));
            ok_count++;
            score += 10 * std::floor(base_score / 2 / 10);
            score_counter.add_popup(10 * std::floor(base_score / 2 / 10), true);
            if (on_note_judged) {
                on_note_judged(curr_note, Judgments::OK);
            }
            note_correct(curr_note, current_ms);
            if (Gauge* g = active_gauge()) {
                g->add_ok();
            }
            branch_p_count += 0.5;
            branch_note_count++;
            if (background.has_value()) {
                background->handle_ok(PlayerNum(1 + is_2p));
            }

        } else if ((curr_note.hit_ms - bad_window_ms) <= ms_from_start &&
                   ms_from_start <= (curr_note.hit_ms + bad_window_ms)) {
            draw_judge_list.emplace_back(Judgments::BAD, big);
            bad_count++;
            on_miss();
            combo = 0;
            branch_note_count++;
            const Note& note = curr_note;
            record_hit_offset(note);
            remove_note(lane, note);
            note_judgments.set(note.index, Judgments::BAD);
            note_offsets.set(note.index, static_cast<float>(ms_from_start - note.hit_ms));
            auto it = std::ranges::lower_bound(draw_note_buffer, note.index, {}, &Note::index);
            if (it != draw_note_buffer.end() && *it == note) {
                draw_note_buffer.erase(it);
            }
            if (Gauge* g = active_gauge()) {
                g->add_bad();
            }
            if (background.has_value()) {
                background->handle_bad(PlayerNum(1 + is_2p));
            }
            if (on_note_judged) {
                on_note_judged(note, Judgments::BAD);
            }
        }
    }
}

void Player::drumroll_counter_manager(double current_ms) {
    // a roll with no hits yet must not overwrite the previous roll's count, which may still be fading out
    const bool hit_active_roll = is_drumroll && curr_drumroll_count > 0;
    if (hit_active_roll && drumroll_counter == std::nullopt) {
        drumroll_counter = DrumrollCounter(player_num);
    }

    if (drumroll_counter.has_value()) {
        if (drumroll_counter->is_finished() && !hit_active_roll) {
            drumroll_counter.reset();
        } else if (hit_active_roll) {
            drumroll_counter->update(current_ms, curr_drumroll_count);
        } else {
            drumroll_counter->update_animations(current_ms);
        }
    }
}

void Player::balloon_counter_manager(double current_ms) {
    if (!is_balloon && balloon_idle && !balloon_counter.has_value()) { // never hit
        balloon_idle = false;
        apply_anim(rest_anim());
    }
    if (!is_balloon && balloon_counter.has_value() && !balloon_counter->has_popped() &&
        !balloon_counter->has_missed()) {
        balloon_counter->miss();
        apply_anim(AnimIndex::DON_BALLOON_FAILURE);
    }
    if (balloon_counter.has_value()) {
        balloon_counter->update(current_ms, curr_balloon_count);
        // Check has_popped() BEFORE is_finished() to avoid missing the SUCCESS animation
        if (!balloon_popped && balloon_counter->has_popped()) {
            balloon_popped = true;
            apply_anim(AnimIndex::DON_BALLOON_SUCCESS);
        }
        if (balloon_counter->is_finished() && balloon_counter->has_missed()) {
            balloon_counter.reset();
        } else if (balloon_counter->is_finished()) {
            is_balloon = false;
            finish_balloon_counter();
        }
    }
}

void Player::finish_balloon_counter() {
    if (score_method == ScoreMethod::GEN3) {
        score += 5000;
        score_counter.add_popup(5000);
    }
    balloon_counter.reset();
}

bool Player::partner_in_kusudama() const {
    return kusudama_partner && kusudama_partner != this && kusudama_partner->is_balloon &&
           !kusudama_partner->other_notes.empty() && kusudama_partner->other_notes.front().type == NoteType::KUSUDAMA;
}

void Player::kusudama_counter_manager(double current_ms) {
    // the counter is player 1's: it also stays while only player 2's chart has a kusudama
    if (!is_balloon && !partner_in_kusudama() && kusudama_counter.has_value() && !kusudama_counter->has_popped()) {
        if (kusudama_counter->can_miss()) {
            kusudama_counter->miss(current_ms);
            end_kusu_anim(AnimIndex::DON_KUSU1P_FAILURE);
            audio.play_player_sound("kusudama_fail", PlayerNum::ALL, VolumePreset::SOUND);
            // skin_config zdon_kusudama_fail_voice x = 0 (Nijiiro): the effect alone, as on its arcade
            const auto voice = tex.skin_config_by_name.find("zdon_kusudama_fail_voice");
            if (voice != tex.skin_config_by_name.end() && voice->second.x == 0.0f) {
                // no voice
            } else if (kusudama_partner) {
                audio.play_sound("kusudama_fail_voice_1p", VolumePreset::VOICE);
                audio.play_sound("kusudama_fail_voice_2p", VolumePreset::VOICE);
            } else {
                audio.play_sound("kusudama_fail_voice", VolumePreset::VOICE);
            }
        } else {
            kusudama_counter.reset();
            end_kusu_anim(AnimIndex::DON_KUSU1P_FAILURE);
        }
    }
    if (!is_balloon && kusu_anim && !kusudama_owner()->kusudama_counter.has_value()) { // nobody hit it
        end_kusu_anim(AnimIndex::DON_KUSU1P_FAILURE);
    }
    if (kusudama_counter.has_value()) {
        kusudama_counter->update(current_ms, kusudama_shared_hits);
        if (kusudama_counter->is_finished()) {
            kusudama_counter.reset();
        }
    }
}

void Player::cut_to_end(double now, int prev_good, int prev_ok, int prev_bad) {
    clear_note_queues();
    branch_m.clear();
    branch_e.clear();
    branch_n.clear();
    timeline.clear();
    is_drumroll = false;
    is_balloon = false;
    drumroll_counter.reset();
    balloon_counter.reset();
    kusudama_counter.reset();
    kusu_anim = false;
    on_demand_state_anim.reset();
    end_time = now - 1000.0;

    skipped_run = true;
    int song_good = good_count - prev_good;
    int song_ok = ok_count - prev_ok;
    bad_count = prev_bad + std::max(0, judgeable_note_count - song_good - song_ok);
}

void Player::spawn_hit_effects(DrumType drum_type, Side side) {
    lane_hit_effect = LaneHitEffect(drum_type, Judgments::BAD); // judgment parameter workaround
    // one flash per pad, started again by every hit (the arcade's): fast rolls lost the newest ones
    std::erase_if(draw_drum_hit_list, [&](const auto& hit) { return hit->is_pad(drum_type, side); });
    draw_drum_hit_list.push_back(std::make_unique<DrumHitEffect>(drum_type, side));
}

void Player::allow_papamama() {
    if (!parser || modifiers.skip) { // as on the arcade: with skip on, the unused drum asks for the skip
        return;
    }
    const auto& courses = parser->metadata.course_data;
    auto it = courses.find(difficulty);
    if (it != courses.end() && it->second.papamama) {
        input_player = PlayerNum::ALL;
        papamama_popup.emplace("Papamama", "papamama");
    }
}

void Player::handle_input(double ms_from_start, double current_ms, std::optional<Background>& background) {
    PlayerSoundScope audio_owner(player_num);
    if (modifiers.auto_play || zdon_ai) {
        return;
    }

    if (replay_active) {
        while (replay_cursor < replay_log.size() && replay_log[replay_cursor].first <= ms_from_start) {
            auto [log_ms, log_type] = replay_log[replay_cursor];
            DrumType drum_type =
                (log_type == InputLogType::DON_L || log_type == InputLogType::DON_R) ? DrumType::DON : DrumType::KAT;
            Side side = (log_type == InputLogType::DON_L || log_type == InputLogType::KAT_L) ? Side::LEFT : Side::RIGHT;
            spawn_hit_effects(drum_type, side);
            if (!zdon_silent_replay) {
                play_as(player_num, drum_type == DrumType::DON ? don_hitsound_id : kat_hitsound_id,
                        VolumePreset::HITSOUND);
            }
            if (zdon_stream) { // the misses and branches before this hit first, as if it were played now
                play_note_manager(log_ms, background);
                if (is_branch) {
                    evaluate_branch(log_ms);
                }
            }
            check_note(log_ms, drum_type, current_ms, background);
            ++replay_cursor;
        }
        return;
    }

    // Z-DON: libs/input/early_hit.h. Off, nothing ticks and the input thread does nothing extra.
    const auto& general = global_data.config->general;
    const bool early_sound = general.zdon_early_hitsound;
    const bool press_time = general.zdon_press_time_judge;
    const int early_owner = static_cast<int>(player_num);
    if (early_sound || press_time || general.zdon_key_lock) {
        early_hit_tick({.owner = early_owner,
                        .input_player = input_player,
                        .sound_player = player_num,
                        .don = don_hitsound_id,
                        .kat = kat_hitsound_id,
                        .play_sound = early_sound && !zdon_input_closed,
                        .key_lock = general.zdon_key_lock});
    }

    struct InputCheck {
        bool (*check_func)(PlayerNum, float*);
        DrumType drum_type;
        Side side;
        SoundId sound;
        int pad;
    };

    const InputCheck input_checks[] = {
        InputCheck{is_l_don_pressed, DrumType::DON, Side::LEFT, don_hitsound_id, EARLY_HIT_L_DON},
        InputCheck{is_r_don_pressed, DrumType::DON, Side::RIGHT, don_hitsound_id, EARLY_HIT_R_DON},
        InputCheck{is_l_kat_pressed, DrumType::KAT, Side::LEFT, kat_hitsound_id, EARLY_HIT_L_KAT},
        InputCheck{is_r_kat_pressed, DrumType::KAT, Side::RIGHT, kat_hitsound_id, EARLY_HIT_R_KAT}};

    struct Press {
        double hit_ms;
        DrumType drum_type;
        Side side;
    };
    std::vector<Press> presses;
    for (const auto& input : input_checks) {

        float strength = 1.0f;
        while (input.check_func(input_player, &strength)) {
            if (zdon_input_closed) {
                continue;
            }
            spawn_hit_effects(input.drum_type, input.side);
            const std::optional<double> press_ms =
                early_sound || press_time ? early_hit_take(early_owner, input.pad) : std::nullopt;
            if (!early_sound || !press_ms.has_value()) {
                play_as(player_num, input.sound, VolumePreset::HITSOUND, strength);
            }
            // the chart position when the key went down; bounded so a stalled frame can't reach far back
            double hit_ms = ms_from_start;
            if (press_time && press_ms.has_value()) {
                constexpr double kMaxStallMs = 250.0, kMaxAfterFrameMs = 20.0, kMaxBeforeLastMs = 50.0;
                hit_ms -= std::clamp(current_ms - *press_ms, -kMaxAfterFrameMs, kMaxStallMs) * zdon_playback_rate;
                // not further back than the frame before (a pause or a jump in between)
                hit_ms = std::max(hit_ms, std::min(ms_from_start, zdon_prev_ms) - kMaxBeforeLastMs);
            }
            presses.push_back({hit_ms, input.drum_type, input.side});
        }
    }
    const bool in_order = judges_in_press_order();
    if (in_order) {
        std::ranges::stable_sort(presses, {}, &Press::hit_ms);
    }
    for (const Press& press : presses) {
        InputLogType log_type;
        if (press.drum_type == DrumType::DON) {
            log_type = press.side == Side::LEFT ? InputLogType::DON_L : InputLogType::DON_R;
        } else {
            log_type = press.side == Side::LEFT ? InputLogType::KAT_L : InputLogType::KAT_R;
        }
        input_log.emplace_back(press.hit_ms, log_type);
        if (in_order) {
            const double until = std::min(press.hit_ms, ms_from_start);
            run_misses_until(until, background);
            if (is_branch) {
                evaluate_branch(until);
            }
        }
        check_note(press.hit_ms, press.drum_type, current_ms, background);
    }
    if (in_order) {
        run_misses_until(ms_from_start, background);
    }
}

void Player::draw_bar(double current_ms, float y, const Note& bar) {
    if (!bar.display) {
        return;
    }
    float x_position = get_position_x(bar, current_ms) + judge_x;
    float y_position = get_position_y(bar, current_ms) + judge_y + y;
    float angle;
    if (y_position != 0) {
        angle = std::atan2(bar.scroll_y, bar.scroll_x) * 180.0 / std::numbers::pi_v<float>;
    } else {
        angle = 0;
    }
    const SkinInfo& moji = *tex.get_skin_config(SC::GAME_MOJI_DRUMROLL);
    const float half_w = t_notes_0->x2[0] / 2.0f;
    const float half_h = t_notes_0->y2[0] / 2.0f;
    tex.draw_texture(t_notes_0, {.frame = bar.is_branch_start,
                                 .x = x_position + moji.x - (t_notes_9->width / 2.0f) + half_w,
                                 .y = y_position + moji.y + half_h,
                                 .origin = {half_w, half_h},
                                 .rotation = angle});
}

// Applies the sudden-appear clamp to current_ms and finds the TAIL of a drumroll/balloon head.
// nullptr = the head has not appeared yet or its tail is not loaded yet.
const Note* Player::find_tail(const Note& head, double& current_ms) const {
    if (head.sudden_appear_ms.has_value() && head.sudden_moving_ms.has_value()) {
        double appear_ms = head.hit_ms - head.sudden_appear_ms.value();
        double moving_start_ms = head.hit_ms - head.sudden_moving_ms.value();
        if (current_ms < appear_ms) {
            return nullptr;
        }
        current_ms = std::max(current_ms, moving_start_ms);
    }
    auto it = std::ranges::lower_bound(draw_note_buffer, head.index + 1, {}, &Note::index);
    while (it != draw_note_buffer.end() && it->type != NoteType::TAIL) {
        ++it;
    }
    return it == draw_note_buffer.end() ? nullptr : &*it;
}

// the arcade's (CHN05): at the last combo step the moving face is the frowning one, on the notes that have it
int Player::note_face(const TextureObject* art, int current_eighth) const {
    if (current_eighth % 2 == 0) {
        return 0;
    }
    const int frames =
        art == nullptr ? 0 : (art->crop_data ? static_cast<int>(art->crop_data->size()) : art->frame_count());
    return combo_level() == 3 && frames > 2 ? 2 : 1;
}

void Player::draw_drumroll(double current_ms, float y, const Note& head, int current_eighth, bool moji_pass) {
    const Note* tail_ptr = find_tail(head, current_ms);
    if (!tail_ptr) {
        return;
    }
    const Note& tail = *tail_ptr;
    float start_position = get_position_x(head, current_ms);
    bool is_big = head.type == NoteType::ROLL_HEAD_L;
    float end_position = get_position_x(tail, current_ms);
    float length = end_position - start_position;
    const auto color_channel = static_cast<unsigned char>(head.color.value());
    Color color = Color{255, color_channel, color_channel, 255};
    float y_pos = y + tex.get_skin_config(SC::GAME_NOTES)->y + get_position_y(head, current_ms) + judge_y;
    start_position += judge_x;
    end_position += judge_x;
    float moji_y = y + tex.get_skin_config(SC::GAME_MOJI)->y + get_position_y(head, current_ms) + judge_y;
    if (moji_pass) {
        tex.draw_texture(t_moji_drumroll_mid, {.x = start_position, .y = moji_y, .x2 = length});
        tex.draw_texture(t_moji, {.frame = head.moji, .x = start_position - (t_moji->width / 2.0f), .y = moji_y});
        tex.draw_texture(t_moji, {.frame = tail.moji, .x = end_position - (t_moji->width / 2.0f), .y = moji_y});
        return;
    }

    if (head.display) {
        tex.draw_texture(t_notes_8, {.color = color,
                                     .frame = is_big,
                                     .x = start_position,
                                     .y = y_pos,
                                     .x2 = length + tex.get_skin_config(SC::GAME_DRUMROLL_WIDTH_OFFSET)->width});
        if (is_big) {
            tex.draw_texture(t_drumroll_big_tail, {.color = color, .x = end_position, .y = y_pos});
        } else {
            tex.draw_texture(t_drumroll_tail, {.color = color, .x = end_position, .y = y_pos});
        }
        tex.draw_texture(note_tex_ids[static_cast<int>(head.type)],
                         // the head keeps its colour: only the body heats up, as on the arcade
                         {.frame = note_face(note_tex_ids[static_cast<int>(head.type)], current_eighth),
                          .x = start_position - t_notes_9->width / 2.0f,
                          .y = y_pos});
    }
}

void Player::draw_balloon(double current_ms, float y, const Note& head, int current_eighth, bool moji_pass) {
    float offset = tex.get_skin_config(SC::GAME_BALLOON_OFFSET)->x;
    const Note* tail_ptr = find_tail(head, current_ms);
    if (!tail_ptr) {
        return;
    }
    const Note& tail = *tail_ptr;
    float start_position = get_position_x(head, current_ms);
    float end_position = get_position_x(tail, current_ms);
    float pause_position = JudgePos::X + judge_x;
    float y_pos = y + tex.get_skin_config(SC::GAME_NOTES)->y + get_position_y(head, current_ms) + judge_y;
    float moji_y = y + tex.get_skin_config(SC::GAME_MOJI)->y + get_position_y(head, current_ms) + judge_y;
    start_position += judge_x;
    end_position += judge_x;
    float position;
    if (current_ms >= tail.hit_ms) {
        position = end_position;
    } else if (current_ms >= head.hit_ms) {
        position = pause_position;
    } else {
        position = start_position;
    }
    if (moji_pass) {
        tex.draw_texture(t_moji, {.frame = head.moji, .x = position - (t_moji->width / 2.0f), .y = moji_y});
        return;
    }
    if (head.display) {
        tex.draw_texture(note_tex_ids[static_cast<int>(head.type)],
                         {.frame = note_face(note_tex_ids[static_cast<int>(head.type)], current_eighth),
                          .x = position - offset - t_notes_9->width / 2.0f,
                          .y = y_pos});
        tex.draw_texture(t_notes_10, {.frame = current_eighth % 2,
                                      .x = position - offset + t_notes_10->width - t_notes_9->width / 2.0f,
                                      .y = y_pos});
    }
}

int Player::miss_arm_frame(double current_ms, const Note& note) const {
    const Judgments* judged = note_judgments.get(note.index);
    if (judged == nullptr || *judged != Judgments::BAD) {
        return -1;
    }
    const double miss_window = (difficulty <= static_cast<int>(Difficulty::NORMAL)) ? Timing::BAD_EASY : Timing::BAD;
    const double t = current_ms - (note.hit_ms + miss_window);
    return t < 33 ? 0 : t < 67 ? 1 : 2;
}

void Player::set_rare_notes(std::vector<std::string> keys, int count, uint64_t seed) {
    rare_keys = std::move(keys);
    rare_tex.clear();
    rare_notes.clear();
    rare_hit_mask = 0;
    if (rare_keys.empty() || count <= 0 || draw_note_list.empty()) {
        return;
    }
    auto [first, last] = std::ranges::minmax(draw_note_list, {}, &Note::hit_ms);
    const double lo = first.hit_ms + (last.hit_ms - first.hit_ms) * 0.1;
    const double hi = first.hit_ms + (last.hit_ms - first.hit_ms) * 0.9;
    std::vector<long long> dons;
    for (const Note& note : draw_note_list) {
        if (note.type == NoteType::DON && note.hit_ms >= lo && note.hit_ms <= hi) {
            dons.push_back(std::llround(note.hit_ms));
        }
    }
    std::ranges::sort(dons);
    dons.erase(std::ranges::unique(dons).begin(), dons.end());
    std::vector<long long> picked;
    std::ranges::sample(dons, std::back_inserter(picked), count, std::mt19937_64(seed));
    for (size_t i = 0; i < picked.size(); ++i) {
        rare_notes[picked[i]] = static_cast<int>(i);
    }
}

void Player::draw_synchro(double current_ms, const Note& note, float cx, float cy, int current_eighth) {
    const SynchroArt& art = (*synchro_art)[note.type == NoteType::KAT_L];
    const float s = tex.screen_scale;

    auto draw_at = [&](TextureObject* t, float dx, float dy, Mirror mirror, double fade) {
        tex.draw_texture(t, {.mirror = mirror,
                             .x = cx + dx * s - t->x[0] - t->x2[0] / 2.0f,
                             .y = cy + dy * s - t->y[0] - t->y2[0] / 2.0f,
                             .fade = fade});
    };
    const double t = std::fmod(current_ms, 333.33) / 166.67;
    const float phase = static_cast<float>(t < 1 ? t : 2 - t);
    draw_at(art.glow, 0, 0, Mirror::NONE, 0.6 + 0.4 * phase);

    const int miss = miss_arm_frame(current_ms, note);
    const Mirror mirror = is_2p ? Mirror::VERTICAL : Mirror::NONE;
    const float anchor = is_2p ? -53.0f : 54.0f;
    if (miss >= 0) {
        static constexpr float MISS_X[3][2] = {{-16, 16}, {-3, 30}, {2.35f, 39.35f}};
        draw_at(art.arm[miss], MISS_X[miss][0], anchor, mirror, 1.0);
        draw_at(art.arm[miss], MISS_X[miss][1], anchor, mirror, 1.0);
    } else {
        const float swing = 33.0f * phase;
        const float left = is_2p ? -53.0f - (12.0f - swing) : 54.0f - 21.0f + swing;
        const float right = is_2p ? -53.0f - (-21.0f + swing) : 54.0f + 12.0f - swing;
        draw_at(art.arm[0], -16, left, mirror, 1.0);
        draw_at(art.arm[0], 16, right, mirror, 1.0);
    }
    draw_at(art.face[miss >= 0 ? 1 : current_eighth % 2], 0, 0, Mirror::NONE, 1.0);
}

void Player::draw_tetunagi(double current_ms, const Note& note, float x, float y, int current_eighth) {
    const int miss = miss_arm_frame(current_ms, note);
    const bool missed = miss >= 0;
    int arm_frame = 0;
    float lx = 15, rx = 53, ly, ry;
    if (missed) {
        arm_frame = miss;
        static constexpr float MISS_X[] = {15, 28, 32};
        static constexpr float MISS_Y[] = {74, 78, 74};
        lx = MISS_X[arm_frame];
        rx = lx + (arm_frame == 0 ? 38 : 40);
        ly = ry = MISS_Y[arm_frame];
    } else {
        const double t = std::fmod(current_ms, 333.33) / 166.67;
        const float swing = 32.0f * static_cast<float>(t < 1 ? t : 2 - t);
        ly = 58 + swing;
        ry = 90 - swing;
    }
    const Mirror mirror = is_2p ? Mirror::VERTICAL : Mirror::NONE;
    if (is_2p) { // 2P entry: flipped above the note, the two arms swing in swapped phase
        std::tie(ly, ry) = std::pair(41 - ry, 41 - ly);
    }
    tex.draw_texture(t_tetunagi_arm, {.frame = arm_frame, .mirror = mirror, .x = x + lx, .y = y + ly});
    tex.draw_texture(t_tetunagi_arm, {.frame = arm_frame, .mirror = mirror, .x = x + rx, .y = y + ry});
    tex.draw_texture(t_tetunagi[note.type == NoteType::KAT_L],
                     {.frame = missed ? 2 : current_eighth % 2, .center = true, .x = x, .y = y});
}

void Player::draw_kusudama_stars(double current_ms, float cx, float cy) {
    static constexpr float CORNER[4][2] = {{-46, -46}, {-46, 48}, {48, -46}, {48, 48}};
    const float half = t_kusudama_star->width / 2.0f;
    for (int i = 0; i < 4; i++) {
        const double t = std::fmod(current_ms, 1000.0) - (i * 166.67);
        if (t < 0 || t >= 500) {
            continue;
        }
        const float p = static_cast<float>(std::fmod(t, 250.0) / 250.0);
        const bool fading = t >= 250;
        const float scale = fading ? 0.827f + (0.373f * p) : 0.2f + (0.6f * p);
        const float alpha = fading ? 0.934f * (1 - p) : p;
        tex.draw_texture(t_kusudama_star, {.scale = scale,
                                           .center = true,
                                           .x = cx + CORNER[i][0] - half,
                                           .y = cy + CORNER[i][1] - half,
                                           .fade = alpha});
    }
}

void Player::draw_notes(double current_ms, float y) {
    current_ms += zdon_note_draw_offset();
    // Z-DON 3D view: the notes and bar lines are the NOTES layer, the captions under them the TARGET layer
    const bool notes_layer = zdon_lane3d::draws(zdon_lane3d::Layer::NOTES);
    const bool captions_layer = zdon_lane3d::draws(zdon_lane3d::Layer::TARGET);
    if (notes_layer) {
        for (auto& barline : std::views::reverse(barlines)) {
            draw_bar(current_ms, y, barline);
        }
    }

    if (draw_note_buffer.empty()) {
        return;
    }

    // the notes' faces: still, then changing every half beat, then every quarter (combo_level; the arcade's:
    // 40 steps a beat at its 120 fps, 20 or 10 steps a face)
    double eighth_in_ms = (bpm == 0) ? 0 : (60000.0 * 4.0 / bpm) / 8.0;
    int current_eighth = 0;
    if (const int level = combo_level(); level > 0 && eighth_in_ms != 0) {
        current_eighth = static_cast<int>(current_ms / (level == 1 ? eighth_in_ms : eighth_in_ms / 2.0));
    }

    auto skip_note = [&](const Note& note) {
        // only the balloon being hit: after a pop the counter plays on while other_notes[0] is already the next balloon
        if (is_balloon && balloon_counter.has_value() && note.type == NoteType::BALLOON_HEAD && !other_notes.empty() &&
            note.index == other_notes[0].index) {
            return true;
        }
        // one that was hit but not burst does not come back as a note (the arcade's)
        if (note.type == NoteType::BALLOON_HEAD && get_roll_hits(note.index).value_or(0) > 0) {
            return true;
        }
        if (kusudama_owner()->kusudama_counter.has_value() && note.type == NoteType::KUSUDAMA && !other_notes.empty() &&
            note.index == other_notes[0].index) {
            return true;
        }
        return note.type == NoteType::TAIL;
    };

    // nullopt = note not visible yet (sudden command); otherwise screen position
    auto note_position = [&](const Note& note) -> std::optional<std::pair<float, float>> {
        float x_position, y_position;
        if (note.sudden_appear_ms.has_value() && note.sudden_moving_ms.has_value()) {
            double appear_ms = note.hit_ms - note.sudden_appear_ms.value();
            double moving_start_ms = note.hit_ms - note.sudden_moving_ms.value();

            if (current_ms < appear_ms) {
                return std::nullopt;
            }

            double effective_ms = (current_ms < moving_start_ms) ? moving_start_ms : current_ms;

            x_position = get_position_x(note, effective_ms);
            y_position = get_position_y(note, effective_ms);
        } else {
            x_position = get_position_x(note, current_ms);
            y_position = get_position_y(note, current_ms);
        }
        return std::make_pair(x_position + judge_x, y_position + judge_y + y);
    };

    const float notes_y = tex.get_skin_config(SC::GAME_NOTES)->y;
    const float moji_y = tex.get_skin_config(SC::GAME_MOJI)->y;
    // Z-DON hidden / sudden: how much of a don / ka note (and its moji) shows at x
    const bool ka_mark = global_data.config->general.zdon_ka_mark;
    auto zdon_fade_alpha = [&](float x) -> float {
        const int f = modifiers.zdon_fade;
        if (f <= 0) {
            return 1.0f;
        }
        constexpr float band = 0.08f; // the fade, in lane widths
        const float line = JudgePos::X + judge_x;
        const float p = (x - line) / std::max(1.0f, tex.screen_width - JudgePos::X); // 0 = judge line, 1 = edge
        if (f <= 3) {
            return std::clamp((p - 0.25f * f) / band, 0.0f, 1.0f);
        }
        return std::clamp((1.0f - 0.25f * (f - 3) - p) / band, 0.0f, 1.0f);
    };
    // merge 0ed42ec: upstream's visible-note list (one note_position per note) for the first pass; Z-DON's
    // note_positions keeps the same positions for the moji pass below
    struct VisibleNote {
        Note* note;
        std::pair<float, float> position;
    };
    static thread_local std::vector<VisibleNote> visible_notes;
    visible_notes.clear();
    note_positions.assign(draw_note_buffer.size(), std::nullopt); // reverse order, as drawn
    size_t slot = 0;
    for (auto it = draw_note_buffer.rbegin(); it != draw_note_buffer.rend(); ++it, ++slot) {
        auto& note = *it;
        if (skip_note(note)) {
            continue;
        }
        auto pos = note_positions[slot] = note_position(note);
        if (!pos) {
            continue;
        }
        // Z-DON online opponent: a don / ka nearing the judge circle goes away; its judgment shows when the hit comes
        if (zdon_stream && note.type >= NoteType::DON && note.type <= NoteType::KAT_L &&
            (note.hit_ms <= current_ms ||
             std::abs(pos->first - (get_position_x(note, note.hit_ms) + judge_x)) < t_notes_9->width * 0.6f)) {
            note_positions[slot] = std::nullopt;
            continue;
        }
        visible_notes.push_back({&note, *pos});
    }
    if (!notes_layer) { // the captions' layer only: the notes themselves are another pass
        visible_notes.clear();
    }

    for (const auto& visible : visible_notes) {
        const Note& note = *visible.note;
        const auto* pos = &visible.position;
        if (note.color.has_value()) {
            draw_drumroll(current_ms, y, note, current_eighth, false);
        } else if (note.type == NoteType::BALLOON_HEAD) {
            draw_balloon(current_ms, y, note, current_eighth, false);
        } else if (int rare = note.display ? rare_order(note) : -1; rare >= 0) {
            if (rare_tex.size() != rare_keys.size()) {
                rare_tex.clear();
                for (const std::string& key : rare_keys) {
                    TextureObject* rt = tex.get_texture(key);
                    int n = 1;
                    if (auto* framed = dynamic_cast<FramedTexture*>(rt)) {
                        n = std::max<int>(1, static_cast<int>(framed->textures.size()));
                    }
                    rare_tex.emplace_back(rt, n);
                }
            }
            auto [t, frames] = rare_tex[rare % rare_tex.size()];
            tex.draw_texture(t, {.frame = static_cast<int>(current_ms / 150.0) % frames,
                                 .center = true,
                                 .x = pos->first - (t_notes_9->width / 2.0f),
                                 .y = pos->second + tex.get_skin_config(SC::GAME_NOTES)->y});
        } else if (note.display && synchro(note)) {
            draw_synchro(current_ms, note, pos->first,
                         pos->second + tex.get_skin_config(SC::GAME_NOTES)->y + t_notes_9->height / 2.0f,
                         current_eighth);
        } else if (note.display && t_tetunagi_arm && linked(note)) {
            draw_tetunagi(current_ms, note, pos->first - (t_notes_9->width / 2.0f),
                          pos->second + tex.get_skin_config(SC::GAME_NOTES)->y, current_eighth);
        } else if (note.display) {
            const bool dim = zdon_dim_range &&
                             (note.hit_ms < zdon_dim_range->first - 1.0 || note.hit_ms >= zdon_dim_range->second - 1.0);
            const float alpha = zdon_fade_alpha(pos->first);
            if (alpha <= 0.0f) {
                continue;
            }
            Color tint = dim ? Color{120, 120, 128, 255} : Color::WHITE;
            tint.a = static_cast<unsigned char>(255.0f * alpha);
            tex.draw_texture(note_tex_ids[static_cast<int>(note.type)],
                             {.color = tint,
                              .frame = note_face(note_tex_ids[static_cast<int>(note.type)], current_eighth),
                              .center = true,
                              .x = pos->first - (t_notes_9->width / 2.0f),
                              .y = pos->second + notes_y});
            if (note.type == NoteType::KUSUDAMA && t_kusudama_star) { // upstream
                draw_kusudama_stars(current_ms, pos->first, pos->second + notes_y + t_notes_9->height / 2.0f);
            }
            if (ka_mark && (note.type == NoteType::KAT || note.type == NoteType::KAT_L)) {
                // Z-DON [general] zdon_ka_mark: a white cross at the note's centre, sized by its sprite
                const TextureObject* o = note_tex_ids[static_cast<int>(note.type)];
                float w = t_notes_9->width;
                float ncx = pos->first;
                float ncy = pos->second + notes_y + (t_notes_9->height / 2.0f);
                if (o != nullptr && !o->x.empty() && !o->x2.empty() && !o->y.empty() && !o->y2.empty()) {
                    w = static_cast<float>(o->x2[0]);
                    ncx = pos->first - (t_notes_9->width / 2.0f) + static_cast<float>(o->x[0]) + (w / 2.0f);
                    ncy = pos->second + notes_y + static_cast<float>(o->y[0]) + (static_cast<float>(o->y2[0]) / 2.0f);
                }
                const int r = std::max(3, static_cast<int>(w * 0.12f));
                const int th = std::max(2, static_cast<int>(w * 0.035f));
                const int cx = static_cast<int>(ncx);
                const int cy = static_cast<int>(ncy);
                const Color mark = fade(Color::WHITE, alpha * (dim ? 0.5f : 0.95f));
                draw_rectangle(cx - r, cy - (th / 2), 2 * r, th, mark);
                draw_rectangle(cx - (th / 2), cy - r, th, (r - (th / 2)), mark);
                draw_rectangle(cx - (th / 2), cy + th - (th / 2), th, r - th + (th / 2), mark);
            }
        }
    }

    slot = 0;
    for (auto it = draw_note_buffer.rbegin(); it != draw_note_buffer.rend(); ++it, ++slot) {
        auto& note = *it;
        const auto& pos = note_positions[slot]; // empty for a skipped or not yet visible note
        if (!pos) {
            continue;
        }

        if (note.color.has_value()) {
            if (notes_layer) {
                draw_drumroll(current_ms, y, note, current_eighth, true);
            }
        } else if (note.type == NoteType::BALLOON_HEAD) {
            if (notes_layer) {
                draw_balloon(current_ms, y, note, current_eighth, true);
            }
        } else if (const float alpha = zdon_fade_alpha(pos->first); captions_layer && alpha > 0.0f) {
            tex.draw_texture(t_moji, {.color = fade(Color::WHITE, alpha),
                                      .frame = note.moji,
                                      .x = pos->first - (t_moji->width / 2.0f),
                                      .y = moji_y + pos->second});
        }
    }
}

void Player::draw_song_timer(double current_ms, float y) {
    float progress = end_time > 0 ? static_cast<float>(current_ms / end_time) : 0.0f;
    const SkinInfo& cfg = *tex.get_skin_config(SC::GAME_SONG_TIMER);
    float width = cfg.width * std::max(std::min(progress, 1.0f), 0.0f);
    draw_rectangle(cfg.x, y + cfg.y, width, cfg.height, Color(0, 255, 158, 255));
    tex.draw_texture(t_timer, {.y = y});
}

void Player::draw_modifiers(float y) {
    auto icon_y = [&](TextureObject* id) {
        if (!is_2p) {
            return y;
        }
        float cover_h = t_lane_score_cover->y2[0];
        float json_y = id->y[0];
        float icon_h = id->y2[0];
        return y + tex.get_skin_config(SC::GAME_SCORE_COUNTER_2P_Y_OFFSET)->y + cover_h - icon_h - 2.0f * json_y;
    };

    // t_badges/t_mod_shinuchi are resolved once in init_player_textures() (modifiers
    // and score_method are fixed for this Player's lifetime).
    const std::vector<TextureObject*>& badges = t_badges;
    // Z-DON: zdon_shinuchi_1p_only: one badge between the lanes tells it for both (YataiDON14)
    const bool shinuchi = score_method == ScoreMethod::SHINUCHI && t_mod_shinuchi != nullptr &&
                          !(is_2p && tex.skin_config_by_name.contains("zdon_shinuchi_1p_only"));

    const SkinInfo* grid = tex.get_skin_config(SC::MOD_BADGE_GRID);
    if (grid && grid->width > 0) {
        // Sequential slots on the skin's grid (columns in font_size, default 3).
        const int cols = grid->font_size > 0 ? grid->font_size : 3;
        int slot = 0;
        for (TextureObject* id : badges) {
            const float gx = grid->x + (slot % cols) * grid->width;
            const float gy = grid->y + (slot / cols) * grid->height;
            float by = y + gy;
            if (is_2p) {
                float cover_h = t_lane_score_cover->y2[0];
                float icon_h = id->y2[0];
                by = y + tex.get_skin_config(SC::GAME_SCORE_COUNTER_2P_Y_OFFSET)->y + cover_h - icon_h -
                     gy; // mirrored: drawn at by itself
                // "height" of the same key: the rows run downwards on the 2P side too, this much lower (the arcade)
                if (const float shift = tex.get_skin_config(SC::GAME_SCORE_COUNTER_2P_Y_OFFSET)->height; shift > 0) {
                    by = y + gy + shift;
                }
            }
            tex.draw_texture(id, {.x = gx - id->x[0], .y = by - id->y[0]});
            slot++;
        }
        if (shinuchi) {
            tex.draw_texture(t_mod_shinuchi, {.y = icon_y(t_mod_shinuchi)});
        }
        return;
    }

    if (shinuchi) {
        tex.draw_texture(t_mod_shinuchi, {.y = icon_y(t_mod_shinuchi)});
    }
    for (TextureObject* id : badges) {
        tex.draw_texture(id, {.y = icon_y(id)});
    }
}

void Player::place_chara_on_stage(float x, float y) {
    stage_chara = {x, y};
    chara->use_default_pose(is_2p);
}

void Player::draw_stage_chara(float scale) {
    if (stage_chara) {
        // one model serves both places and the balloon's Don is never mirrored: while it shows, the stage's AI is
        // turned the other way instead, so it still faces the player
        const bool at_balloon = is_2p && chara_at_balloon();
        const Chara3DConfig pose{};
        chara->set_mirror(is_2p && !at_balloon);
        chara->set_rotation(pose.rot_x, at_balloon ? -pose.rot_y : pose.rot_y, pose.rot_z);
        chara->draw(stage_chara->first, stage_chara->second, scale);
    }
}

void Player::hide_puchi() {
    chara->set_puchi(0);
}

void Player::draw_arcs() {
    for (NoteArc& anim : draw_arc_list) {
        anim.draw(arc_y);
    }
}

// the skin's arena asked for the player's Don (tex.ai_draw_don): stood in it, turned towards the AI
void Player::draw_arena_don() {
    auto& b = global_data.zdon_ai;
    const Chara3DConfig& cfg = tex.chara_3d_config;
    chara->set_rotation(cfg.rot_x, b.don_rot, cfg.rot_z);
    chara->set_draw_scale(b.don_scale);
    // skin_config zdon_ai_no_puchi (Green; direct feed Tl7g8XXXvAM: the top band shows the drum Don and its costume
    // only, no puchi / avatar beside it; Nijiiro sets x 0)
    const auto np = tex.skin_config_by_name.find("zdon_ai_no_puchi");
    chara->set_puchi_hidden(np != tex.skin_config_by_name.end() && np->second.x != 0.0f);
    chara->draw(b.don_x, b.don_y);
    chara->set_puchi_hidden(false);
    b.don_show = false;
}

// the skin's arena asked for the AI (tex.ai_draw_rival): the AI lane's Don stood in it, without a puchi
void Player::draw_arena_ai(float x, float y, float scale, float rot_y) {
    const Chara3DConfig& cfg = tex.chara_3d_config;
    chara->set_rotation(cfg.rot_x, rot_y, cfg.rot_z);
    chara->set_draw_scale(scale);
    chara->set_puchi_hidden(true);
    chara->draw(x, y);
    chara->set_puchi_hidden(false);
}

// a popped counter outlives is_balloon while it fades, before the success anim starts
bool Player::chara_at_balloon() const {
    return balloon_counter.has_value() || chara->is_balloon_result() || (is_balloon && !balloon_idle);
}

void Player::draw_lane_cover(float y) {
    if (!stage_chara && !chara_at_balloon() && !zdon_ai_arena_game()) {
        auto [cx, cy] = tex.chara_xy(is_2p ? "game_p2" : "game_p1");
        chara->draw(cx, y + cy, 1.0f);
    } else if (auto& b = global_data.zdon_ai; !zdon_ai && b.don_show && chara && zdon_ai_arena_game()) {
        draw_arena_don();
    }
    tex.draw_texture(lane_cover_tex_id, {.y = y});
    if (is_dan) {
        tex.draw_texture(t_dan_lane_cover, {.y = y});
    }
}

void Player::use_lane_cover(const std::string& name) {
    if (tex.has_texture("lane/" + name)) {
        lane_cover_tex_id = tex.get_texture("lane/" + name);
    }
}

void Player::use_ai_lane(bool show_name) {
    ai_lane = true;
    show_lane_name = show_name;
    if (tex.has_texture("lane/ai_lane_cover")) {
        lane_cover_tex_id = tex.get_texture("lane/ai_lane_cover");
    }
}

// Hit error bar: the width is the bad window either side of a perfect hit
void Player::draw_offset_bar() const {
    if (!global_data.config->general.offset_bar || modifiers.auto_play) {
        return;
    }
    const bool easy = difficulty <= 1;
    const float good = easy ? Timing::GOOD_EASY : Timing::GOOD;
    const float ok = easy ? Timing::OK_EASY : Timing::OK;
    const float bad = easy ? Timing::BAD_EASY : Timing::BAD;
    static constexpr Color GOOD_COLOR{80, 200, 255, 255}, OK_COLOR{100, 220, 60, 255}, BAD_COLOR{220, 170, 70, 255};

    const float s = tex.screen_scale;
    const float half = 180.0f * s;
    const float mid_x = tex.screen_width * (is_2p ? 0.8f : 0.5f);
    const float mid_y = tex.screen_height - 24.0f * s;
    const auto span = [&](float window, float height, Color color) {
        const float w = half * window / bad;
        draw_rectangle(Rect{mid_x - w, mid_y - height / 2.0f, w * 2.0f, height}, color);
    };
    const auto mark = [&](double offset_ms, float top, float height, Color color) {
        const float x = mid_x + half * static_cast<float>(std::clamp(offset_ms / bad, -1.0, 1.0));
        draw_rectangle(Rect{x - 1.5f * s, top, 3.0f * s, height}, color);
    };

    draw_rectangle(Rect{mid_x - half - 4.0f * s, mid_y - 16.0f * s, half * 2.0f + 8.0f * s, 32.0f * s},
                   fade(Color::BLACK, 0.5f));
    span(bad, 6.0f * s, BAD_COLOR);
    span(ok, 6.0f * s, OK_COLOR);
    span(good, 6.0f * s, GOOD_COLOR);
    mark(0.0, mid_y - 14.0f * s, 28.0f * s, Color::WHITE);

    if (recent_hit_offsets.empty()) {
        return;
    }
    static constexpr double FADE_MS = 4000.0;
    double sum = 0.0;
    for (const HitOffset& hit : recent_hit_offsets) {
        sum += hit.offset_ms;
        const double alpha = 1.0 - (get_frame_ms() - hit.hit_at_ms) / FADE_MS;
        if (alpha <= 0.0) {
            continue;
        }
        const double distance = std::abs(hit.offset_ms);
        const Color color = distance <= good ? GOOD_COLOR : distance <= ok ? OK_COLOR : BAD_COLOR;
        mark(hit.offset_ms, mid_y - 11.0f * s, 22.0f * s, fade(color, static_cast<float>(alpha)));
    }
    // average of the recent hits
    mark(sum / static_cast<double>(recent_hit_offsets.size()), mid_y - 22.0f * s, 7.0f * s, Color::WHITE);
}

void Player::draw_overlays(float y) {
    // Z-DON 3D view: the drum, its hit flashes, the soul arcs and flower, the ending, the score, combo, plate and
    // labels and the combo announce are the HUD, in their usual order (the score and combo stay over the arcs); the
    // counters over the lane are the EFFECTS. Drawn flat, the order is the usual one.
    using zdon_lane3d::draws;
    using zdon_lane3d::Layer;
    const bool hud = draws(Layer::HUD);
    const bool fx = draws(Layer::EFFECTS);
    if (hud) {
        tex.draw_texture(t_drum, {.y = y});
    }
    if (hud && ending_anim.has_value() && !hide_ending_anim) {
        if (ending_background && ending_background->wants_draw_ending()) {
            ending_background->draw_ending(player_num);
        } else {
            ending_anim->draw();
        }
    }

    if (hud) {
        for (auto& anim : draw_drum_hit_list) {
            anim->draw(y);
        }
    }
    arc_y = y;
    if (hud && !hide_gauge) { // otherwise above the screen's gauge
        draw_arcs();
    }
    if (hud && !zdon_ai_arena_game()) { // Z-DON: the AI stage has no soul flower at the lanes' right end (cabinet
                                        // footage)
        for (GaugeHitEffect& anim : gauge_hit_effect) {
            anim.draw(y);
        }
    }
    auto draw_combo_announce = [&] {
        if (combo_announce.has_value()) {
            combo_announce->draw(y + (tex.get_skin_config(SC::GAME_COMBO_ANNOUNCE_P2_Y_OFFSET)->y * is_2p));
        }
    };
    // the counters and popups over the lane (roll, balloon, kusudama, the lyric) belong with the effects
    auto draw_counters = [&] {
        // Z-DON: on the skin's AI stage with its own roll bubble spot (zdon_ai_drumroll) only the player's shows
        const bool ai_bubble_hidden = zdon_ai && tex.skin_config_by_name.contains("zdon_ai_drumroll") &&
                                      !tex.skin_config_by_name.contains("zdon_ai_drumroll_ai") && zdon_ai_arena_game();
        if (drumroll_counter.has_value() && show_drumroll_count && !ai_bubble_hidden) {
            // "height" of the same key: the roll fan's own 2P offset (the arcade's differs from the combo bubble's)
            const SkinInfo* p2 = tex.get_skin_config(SC::GAME_COMBO_ANNOUNCE_P2_Y_OFFSET);
            const float p2_y = p2->height > 0 && !zdon_ai_arena_game() ? p2->height : p2->y;
            drumroll_counter->draw(y + (p2_y * is_2p), zdon_ai != nullptr);
        }
        if (balloon_counter.has_value()) {
            balloon_counter->draw(y);
        }
        if (papamama_popup.has_value()) {
            papamama_popup->draw();
        }
        if (kusudama_counter.has_value() && kusudama_partner == nullptr) { // shared ones: GameScreen::draw_players
            kusudama_counter->draw();
        }
        // Practice mode draws the lyric itself, after the large drums, so it is not hidden.
        if (!practice_lyric) {
            draw_lyric(y);
        }
    };
    if (!hud) {
        draw_counters(); // the effects layer alone
        return;
    }
    if (!hide_score_counter) {
        score_counter.draw(y);
    }

    combo_display.draw(y, combo_level());
    draw_combo_announce(); // over the combo, under the plate and labels, as always
    // Z-DON: in an arena the skin draws the AI lane's plate; skin_config "zdon_ai_arena_plate" (SimpleStyle, which
    // inherits Nijiiro's arena but has no arena plate of its own) leaves it to the engine
    const bool arena_ai =
        (zdon_ai && zdon_ai_arena_game() && !tex.skin_config_by_name.contains("zdon_ai_arena_plate")) || upai_ai;
    const bool ai_lane = (zdon_ai && zdon_ai_lane_game()) || upai_ai;
    if (show_lane_badges && !ai_lane) {
        tex.draw_texture(lane_icon_tex_id, {.y = y, .index = is_2p});
    }
    int frame = is_dan ? 6 : difficulty;
    int index = is_dan ? 0 : is_2p;
    if (lane_mark && !arena_ai) {
        tex.draw_texture(lane_mark, {.y = y});
    } else if (!arena_ai && !ai_lane) {
        tex.draw_texture(t_lane_difficulty, {.frame = frame, .y = y, .index = index});
        draw_lane_course_name(frame, index, y);
    }
    if (show_lane_badges && !ai_lane) {
        draw_modifiers(y);
    }
    // practice's counter sits by its flat panel: in the 3D view the screen draws it flat after the layers
    if (judge_counter.has_value() && !(practice_lyric && zdon_lane3d::layered())) {
        judge_counter->draw();
    }
    draw_offset_bar();

    // Z-DON: the auto marker is an extra for normal play; in an AI battle the cabinet's plate (title + name) shows
    // skin_config "zdon_auto_badge" (Nijiiro): the cabinet always shows the plate, so auto play keeps it and the
    // auto marker becomes a badge moved by the entry's x / y and scaled by its outline (nothing is drawn when the plate
    // is kept without it)
    const auto badge_it = tex.skin_config_by_name.find("zdon_auto_badge");
    const bool keep_plate = badge_it != tex.skin_config_by_name.end();
    if (show_lane_name && modifiers.auto_play && !zdon_ai_arena_game() && !keep_plate && !upai_ai) {
        tex.draw_texture(t_auto_icon, {.y = y, .index = is_2p});
    } else if (show_lane_name && !arena_ai) {
        auto [nx, ny] = tex.nameplate_xy(is_2p ? "game_p2" : "game_p1");
        if (zdon_ai_arena_game()) { // skin_config zdon_ai_game_plate (Green, strict audit: the AI game's 1P plate
                                    // offset)
            if (auto it = tex.skin_config_by_name.find("zdon_ai_game_plate"); it != tex.skin_config_by_name.end()) {
                nx += it->second.x;
                ny += it->second.y;
            }
        }
        nameplate.draw(nx, y + ny);
        if (keep_plate && modifiers.auto_play && !zdon_ai_arena_game()) {
            // outline: the badge's scale (unset = full size); zdon_auto_badge_2p: the same for the 2P lane, whose plate
            // and score change places
            const auto badge_2p = tex.skin_config_by_name.find("zdon_auto_badge_2p");
            const SkinInfo& b =
                is_2p && badge_2p != tex.skin_config_by_name.end() ? badge_2p->second : badge_it->second;
            tex.draw_texture(t_auto_icon,
                             {.scale = b.outline > 0 ? b.outline : 1.0f, .x = b.x, .y = y + b.y, .index = is_2p});
        }
    }
    if (chara_at_balloon()) {
        float rig_2p_y = 0.0f;
        if (is_2p) {
            if (const SkinInfo* p2 = tex.get_skin_config(SC::GAME_BALLOON_COUNTER_2P_OFFSET)) {
                rig_2p_y = p2->y;
            }
        }
        auto [cx, cy] = tex.chara_xy("game_balloon");
        if (zdon_ai_arena_game()) { // the same model stands in the arena, smaller and turned
            const Chara3DConfig& cfg = tex.chara_3d_config;
            chara->set_rotation(cfg.rot_x, cfg.rot_y, cfg.rot_z);
            chara->set_draw_scale(1.0f);
        } else if (stage_chara) { // back from the stage's facing
            const Chara3DConfig& cfg = tex.chara_3d_config;
            chara->set_rotation(cfg.rot_x, cfg.rot_y, cfg.rot_z);
        }
        chara->draw(cx, y + cy + rig_2p_y, 1.0f);
    }

    if (fx) {
        draw_counters();
    }
}

void Player::draw_lyric(float y) {
    (void)y;
    if (!current_lyric.has_value()) {
        return;
    }
    const SkinInfo* lyric_cfg = tex.get_skin_config(SC::LYRIC);
    float lyric_y = (lyric_cfg && lyric_cfg->y > 0)
                        ? lyric_cfg->y
                        : static_cast<float>(tex.screen_height - static_cast<int>(current_lyric->height * 1.5));
    current_lyric->draw({.x = (tex.screen_width / 2) - current_lyric->width / 2, .y = lyric_y});
}

void Player::seek_to(double resume_time) {
    clear_note_queues();
    timeline_buffer.clear();
    last_jpos_key = {-1e300, -1};
    judge_x = judge_y = 0;
    draw_judge_list.clear();
    draw_drum_hit_list.clear();
    draw_arc_list.clear();
    gauge_hit_effect.clear();
    lane_hit_effect.reset();
    gogo_time.reset();
    fireworks.reset();
    drumroll_counter.reset();
    balloon_counter.reset();
    kusudama_counter.reset();
    kusu_anim = false;
    on_demand_state_anim.reset();
    combo_announce.reset();
    is_drumroll = false;
    is_balloon = false;
    curr_drumroll_count = 0;
    curr_balloon_count = 0;
    kusudama_shared_hits = 0;

    is_gogo_time = false; // set again below when resume_time is inside a section
    current_lyric.reset();

    reset_chart();
    resume_filter_ms = resume_time;
    zdon_auto_last_ms = -1e18;

    while (!timeline.empty() && timeline.front().start_time <= resume_time) {
        TimelineObject entry = timeline.front();
        timeline.pop_front();
        timeline_buffer.push_back(entry);
        int idx = static_cast<int>(timeline_buffer.size()) - 1;
        dispatch_timeline_entry(resume_time, entry, idx);
    }
    if (!is_gogo_time) {
        gogo_time.reset(); // a section already over: not even its fade
    }

    const double boundary_eps = 1.0;
    auto filter = [resume_time, boundary_eps](std::deque<Note>& q) {
        while (!q.empty() && q.front().hit_ms < resume_time - boundary_eps) {
            q.pop_front();
        }
    };
    filter(don_notes);
    filter(kat_notes);
    filter(other_notes);

    std::erase_if(draw_note_list,
                  [resume_time, boundary_eps](const Note& n) { return n.hit_ms < resume_time - boundary_eps; });
}
