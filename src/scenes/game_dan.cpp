#include "game_dan.h"

#include <algorithm>
#include <chrono>
#include <iterator>

#include "../libs/file/script.h"
#include "../libs/gfx/text.h"
#include "../libs/input/input.h"
#include "../objects/game/zdon_lane3d.h"
#include "dan_select.h"

static const char* exam_bar_texture(float progress) {
    return progress >= 1.0f ? "exam_max" : progress >= 0.5f ? "exam_gold" : "exam_red";
}
#include "../libs/score_submission.h"

void DanGameScreen::on_screen_start() {
    Screen::on_screen_start();
    reset_playback();
    zdon_lane3d::reset(); // Z-DON 3D view
    zdon_lane3d::show_hint_once();
    start_delay = 4000.0;
    song_index = 0;
    prev_good = prev_ok = prev_bad = prev_drumroll = 0;

    JudgePos::X = tex.get_skin_config(SC::GAME_JUDGE_POS)->x;
    JudgePos::Y = tex.get_skin_config(SC::GAME_JUDGE_POS)->y;
    TJAParser::jpos_field_width = (tex.screen_width - JudgePos::X) / tex.screen_scale;

    tex.load_folders("game", {"dan_info", "gauge_dan"});
    init_dan();
    load_hitsounds();
    warm_play_scripts();

    transition.emplace("", "", true);
    {
        const SessionData& _sd = global_data.session_data[static_cast<int>(global_data.player_num)];
        transition->set_dan(_sd.dan.color, _sd.song_title);
    }
    transition->start();

    result_transition = ResultTransition(PlayerNum::DAN);
    allnet_indicator = AllNetIcon();
}

Modifiers DanGameScreen::get_player_modifiers(PlayerNum pn) {
    options_override = DanSelectScreen::course_options;
    Modifiers modifiers = GameScreen::get_player_modifiers(pn);
    modifiers.no_kusudama = true;
    return modifiers;
}

void DanGameScreen::init_dan() {
    SessionData& sd = global_data.session_data[static_cast<int>(global_data.player_num)];
    sd.dan_result_data = DanResultData();

    if (sd.dan.songs.size() > 3) {
        spdlog::warn("DanGameScreen: dan course '{}' has {} songs, only the first 3 are supported; truncating",
                     sd.song_title, sd.dan.songs.size());
        sd.dan.songs.resize(3);
        if (sd.dan.exams.size() > 3) {
            sd.dan.exams.resize(3);
        }
    }

    total_notes = 0;
    song_note_counts.clear();
    song_note_limits.clear();
    song_rolls.clear();
    song_stats.clear();
    prev_score = 0;
    for (const auto& entry : sd.dan.songs) {
        int count = 0, limit = 0;
        Player::RollsLeft rolls;
        try {
            SongParser sp(entry.song_path);
            auto [notes, bm, be, bn] = sp.notes_to_position(entry.difficulty);
            for (const Note& n : notes.notes) {
                if (n.type >= NoteType::DON && n.type <= NoteType::KAT_L) {
                    count++;
                }
            }
            const auto drum_notes = [](const NoteList& list) {
                return static_cast<int>(std::ranges::count_if(
                    list.notes, [](const Note& n) { return n.type >= NoteType::DON && n.type <= NoteType::KAT_L; }));
            };
            limit = count;
            rolls = Player::count_rolls(notes.notes);
            for (size_t i = 0; i < std::max({bm.size(), be.size(), bn.size()}); i++) {
                int most = 0, most_balloon = 0;
                for (const auto* route : {&bm, &be, &bn}) {
                    if (i < route->size()) {
                        most = std::max(most, drum_notes((*route)[i]));
                        const Player::RollsLeft section = Player::count_rolls((*route)[i].notes);
                        rolls.rolls = rolls.rolls || section.rolls;
                        most_balloon = std::max(most_balloon, section.balloon_hits);
                    }
                }
                limit += most;
                rolls.balloon_hits += most_balloon;
                count += i < bm.size() ? drum_notes(bm[i]) : 0;
            }
        } catch (const std::exception& e) {
            spdlog::warn("DanGameScreen::init_dan: failed to parse '{}': {}", entry.song_path.string(), e.what());
        }
        song_note_counts.push_back(count);
        song_note_limits.push_back(limit);
        song_rolls.push_back(rolls);
        total_notes += count;
    }
    if (total_notes == 0) {
        total_notes = 1;
    }

    dan_color = sd.dan.color;
    failed_out = false;
    failed_out_at = 0.0;
    between.stop();
    exam_failed.assign(sd.dan.exams.size(), false);
    exam_song_failed.assign(sd.dan.exams.size(), {false, false, false});
    dan_info_cache.reset();
    song_max_combo = song_combo_base = last_combo = 0;
    dan_gauge.emplace(Gauge::dan(sd.dan.songs, song_note_counts, global_data.player_num));

    // Create player for first song
    const auto& first = sd.dan.songs[0];
    sd.selected_difficulty = first.difficulty;
    parser = std::make_shared<SongParser>(first.song_path, static_cast<int>(start_delay));
    load_song_audio(AudioLoadMode::Sync);

    unload_dan_music();
    dan_music.assign(sd.dan.songs.size(), "");
    for (size_t i = 1; i < sd.dan.songs.size(); i++) {
        try {
            SongParser sp(sd.dan.songs[i].song_path);
            if (fs::exists(sp.metadata.wave)) {
                dan_music[i] = audio.load_sound(sp.metadata.wave, "song_dan_" + std::to_string(i));
            }
        } catch (const std::exception& e) {
            spdlog::warn("Dan: failed to preload audio for song {}: {}", i + 1, e.what());
        }
    }

    players.clear();
    players.push_back(std::make_unique<Player>(
        parser, global_data.player_num, first.difficulty, false, get_player_modifiers(global_data.player_num),
        sd.dan.gen3 ? ScoreMethod::GEN3 : global_data.config->general.score_method));
    players[0]->set_is_dan(true);
    players[0]->gauge.reset();
    players[0]->dan_gauge = &dan_gauge.value();

    init_skip();

    bpm = parser->metadata.bpm;
    scene_preset = parser->metadata.scene_preset;
    background.emplace(global_data.player_num, bpm, "DAN");

    std::string title = sd.song_title;
    draw_seq.emplace(title);

    begin_song_presentation(first, 1);
}

void DanGameScreen::unload_dan_music() {
    for (const auto& name : dan_music) {
        if (!name.empty()) {
            audio.unload_sound(name);
        }
    }
    dan_music.clear();
}

void DanGameScreen::change_song() {
    SessionData& sd = global_data.session_data[static_cast<int>(global_data.player_num)];
    const auto& entry = sd.dan.songs[song_index];
    sd.selected_difficulty = entry.difficulty;

    stop_song_audio();

    using ms = std::chrono::duration<double, std::milli>;
    const auto t0 = std::chrono::steady_clock::now();
    parser = std::make_shared<SongParser>(entry.song_path, static_cast<int>(start_delay));
    const auto t1 = std::chrono::steady_clock::now();
    if (song_index < std::ssize(dan_music) && !dan_music[song_index].empty()) {
        song_music = dan_music[song_index]; // preloaded when the course started
    } else {
        load_song_audio(AudioLoadMode::Sync);
    }
    const auto t2 = std::chrono::steady_clock::now();

    song_started = false;

    players[0]->reload_for_dan(parser, entry.difficulty);
    dan_gauge->set_dan_song(song_index);
    players[0]->dan_gauge = &dan_gauge.value();

    init_skip();

    begin_song_presentation(entry, song_index + 1);
    spdlog::info("Dan song {} loaded in {:.1f} ms: chart read {:.1f} ms, audio {:.1f} ms, the rest {:.1f} ms",
                 song_index + 1, ms(std::chrono::steady_clock::now() - t0).count(), ms(t1 - t0).count(),
                 ms(t2 - t1).count(), ms(std::chrono::steady_clock::now() - t2).count());
}

void DanGameScreen::begin_song_presentation(const DanSongEntry& entry, int song_number) {
    const std::string& lang = global_data.config->general.language;
    current_song_title = localized_text(parser->metadata.title, lang, LocalizedTextFallback::ENGLISH_OR_FIRST);
    std::string subtitle = localized_text(parser->metadata.subtitle, lang, LocalizedTextFallback::NONE);
    song_info = SongInfo(
        current_song_title, subtitle, parser->metadata.subtitle_full_display, entry.genre_index - 1, song_number,
        static_cast<int>(std::ssize(global_data.session_data[static_cast<int>(global_data.player_num)].dan.songs)),
        entry.genre_label);
    title_shown = false;

    // a chart whose first note comes before the audio by more than the doors allow: it waits for the open doors
    constexpr double SEEN_BEFORE_NOTE_MS = 1500.0;
    const double at_open = parser->metadata.offset * 1000.0 + global_data.config->general.audio_offset + start_delay -
                           DanBetween::MUSIC_AFTER_OPEN_MS;
    const double late = std::max(0.0, at_open - (players[0]->zdon_first_hit_ms() - SEEN_BEFORE_NOTE_MS));
    const double after_open = DanBetween::MUSIC_AFTER_OPEN_MS + late - start_delay;

    if (between.is_held()) { // closed over the last song's outro
        between.release(get_current_ms());
        reset_song_clock(DanBetween::HELD_OPEN_MS + after_open);
        return;
    }
    if (song_number == 1) { // the course opens on doors already closed
        between.start_closed(get_current_ms(), current_song_title, subtitle, parser->metadata.subtitle_full_display);
        reset_song_clock(DanBetween::FIRST_OPEN_MS + after_open);
        return;
    }
    between.start(get_current_ms(), current_song_title, subtitle, parser->metadata.subtitle_full_display);
    reset_song_clock(DanBetween::SONG_OPEN_MS + after_open);
}

void DanGameScreen::close_doors_over_outro(const DanSongEntry& next) {
    try {
        const SongParser sp(next.song_path);
        const std::string& lang = global_data.config->general.language;
        between.start(get_current_ms(),
                      localized_text(sp.metadata.title, lang, LocalizedTextFallback::ENGLISH_OR_FIRST),
                      localized_text(sp.metadata.subtitle, lang, LocalizedTextFallback::NONE),
                      sp.metadata.subtitle_full_display, true);
    } catch (const std::exception& e) {
        spdlog::warn("Dan: could not read {} for the doors: {}", next.song_path.string(), e.what());
        between.start(get_current_ms(), "", "", false, true);
    }
}

void DanGameScreen::fill_unplayed_songs() {
    SessionData& sd = global_data.session_data[static_cast<int>(global_data.player_num)];
    const std::string& lang = global_data.config->general.language;

    for (size_t i = sd.dan_result_data.songs.size(); i < sd.dan.songs.size(); i++) {
        const DanSongEntry& entry = sd.dan.songs[i];
        DanResultSong res;
        res.genre_index = entry.genre_index;
        res.selected_difficulty = entry.difficulty;
        res.diff_level = entry.level;

        res.unreached = true;
        res.hidden = entry.hidden;
        try {
            SongParser sp(entry.song_path);
            const auto& titles = sp.metadata.title;
            res.song_title = localized_text(titles, lang, LocalizedTextFallback::ENGLISH_OR_FIRST);
        } catch (...) {
            spdlog::warn("Dan result: could not read {}", entry.song_path.string());
        }

        sd.dan_result_data.songs.push_back(res);
    }
}

const SkinInfo& DanGameScreen::dan_exam_info() {
    if (const SkinInfo* e = tex.get_skin_config(SC::GAME_DAN_EXAM_INFO)) {
        return *e;
    }
    return *tex.get_skin_config(SC::DAN_SELECT_EXAM_INFO);
}

int DanGameScreen::exam_value(const Exam& exam, const SongStats& stats, int gauge) {
    if (exam.type == "gauge") {
        return gauge;
    }
    if (exam.type == "judgeperfect") {
        return stats.good;
    }
    if (exam.type == "judgegood") {
        return stats.ok;
    }
    if (exam.type == "judgebad") {
        return stats.bad;
    }
    if (exam.type == "hit") {
        return stats.good + stats.ok + stats.drumroll;
    }
    if (exam.type == "score") {
        return stats.score;
    }
    if (exam.type == "combo") {
        return stats.max_combo;
    }
    if (exam.type == "renda") {
        return stats.drumroll;
    }
    return 0;
}

DanGameScreen::SongStats DanGameScreen::current_song_stats() const {
    const Player& p = *players[0];
    return {.good = p.get_good() - prev_good,
            .ok = p.get_ok() - prev_ok,
            .bad = p.get_bad() - prev_bad,
            .drumroll = p.get_total_drumroll() - prev_drumroll,
            .score = p.get_score() - prev_score,
            .max_combo = song_max_combo};
}

int DanGameScreen::get_exam_progress(const Exam& exam) {
    const Player& p = *players[0];
    return exam_value(exam,
                      {.good = p.get_good(),
                       .ok = p.get_ok(),
                       .bad = p.get_bad(),
                       .drumroll = p.get_total_drumroll(),
                       .score = p.get_score(),
                       .max_combo = p.get_max_combo()},
                      dan_gauge && !skipped ? dan_gauge->get_percent() : 0);
}

int DanGameScreen::get_exam_progress_song(const Exam& exam, int song_idx) {
    if (song_idx >= 0 && song_idx < std::ssize(song_stats)) {
        return exam_value(exam, song_stats[song_idx], dan_gauge && !skipped ? dan_gauge->get_percent() : 0);
    }
    if (song_idx == song_index) {
        return exam_value(exam, current_song_stats(), dan_gauge && !skipped ? dan_gauge->get_percent() : 0);
    }
    return 0; // not played yet
}

Exam DanGameScreen::exam_for(const Exam& exam, int song_idx) const {
    Exam ex = song_idx >= 0 ? exam.for_song(song_idx) : exam;
    if (ex.gold != Exam::GOLD_FULL) {
        return ex;
    }
    if (ex.range == "less") {
        ex.gold = 1; // gold = none at all (value < 1)
    } else if (ex.type == "gauge") {
        ex.gold = 100;
    } else if (ex.type == "judgeperfect" || ex.type == "hit" || ex.type == "combo") {
        int notes = total_notes;
        if (song_idx >= 0 && song_idx < std::ssize(song_note_counts)) {
            notes = song_note_counts[song_idx];
        }
        ex.gold = std::max(ex.red, notes); // every note
    } else {
        ex.gold = 0; // score / renda: no perfect value, no gold tier
    }
    return ex;
}

DanInfoCache DanGameScreen::calculate_dan_info() {
    DanInfoCache cache;
    Player* p = players[0].get();
    int used = p->get_good() + p->get_ok() + p->get_bad();
    cache.remaining_notes = std::max(0, total_notes - used);
    // the arcade's last 10 % and 5 %: of the notes of the song being played, against what is left of that song -- and
    // of the songs after it for a border over the whole course
    const int song_total = song_index < std::ssize(song_note_counts) ? song_note_counts[song_index] : total_notes;
    const int song_left =
        std::max(0, song_total - (p->get_good() + p->get_ok() + p->get_bad() - prev_good - prev_ok - prev_bad));
    int after = 0;
    for (int i = song_index + 1; i < std::ssize(song_note_counts); i++) {
        after += song_note_counts[i];
    }

    const auto& exams = global_data.session_data[static_cast<int>(global_data.player_num)].dan.exams;
    for (const auto& exam : exams) {
        DanExamInfo info;
        info.exam_type = exam.type;
        info.exam_range = exam.range;
        info.red_value = exam.gothrough ? exam.red : exam_for(exam, std::min(song_index, 2)).red;

        const int left = song_left + (exam.gothrough ? after : 0);
        const bool near_end = song_total * 0.10f > left;
        const bool just_before_end = song_total * 0.05f > left;

        int val = get_exam_progress(exam);
        float progress = (exam.red > 0) ? static_cast<float>(val) / exam.red : 0.0f;

        if (exam.range == "less") {
            progress = 1.0f - progress;
            info.counter_value = std::max(0, exam.red - val);
        } else {
            info.counter_value = std::max(0, val);
        }
        progress = std::max(0.0f, std::min(1.0f, progress));
        info.progress = progress;

        float bar_full_w = dan_exam_info().width;
        info.bar_width = bar_full_w * progress;

        info.bar_texture = exam_bar_texture(progress);
        const bool song_over =
            !players.empty() && players[0] && clock.position() >= players[0]->end_time + kBordersEndMs;
        // the arcade's: after the last note a "less than" border shows gold (max) or red (up_100), no longer how close
        const auto bar_state = [&](const Exam& ex, int value, bool live) -> std::string_view {
            const bool less = ex.range == "less";
            if (less && !live && value < ex.red && (ex.gold <= 0 || value >= ex.gold)) {
                return "up_100";
            }
            return dan_bar_state(ex, value, live, near_end, just_before_end);
        };
        const bool course_over = song_over && song_index >= std::ssize(song_note_counts) - 1;
        info.bar_state = bar_state(exam_for(exam, -1), val, exam.range != "less" || !course_over);

        info.gothrough = exam.gothrough;
        info.song_count = std::min(song_index, 3);
        if (!exam.gothrough) {
            for (int j = 0; j < 3 && j <= song_index; j++) {
                const Exam ex = exam_for(exam, j);
                int sv = get_exam_progress_song(exam, j);
                float sp = (ex.red > 0) ? static_cast<float>(sv) / ex.red : 0.0f;
                if (ex.range == "less") {
                    sp = 1.0f - sp;
                    sv = std::max(0, ex.red - sv);
                }
                info.song_value[j] = std::max(0, sv);
                info.song_progress[j] = std::max(0.0f, std::min(1.0f, sp));
                const bool live_j = j == song_index && (exam.range != "less" || !song_over);
                info.song_state[j] = bar_state(ex, get_exam_progress_song(exam, j), live_j);
            }
            int cur = std::min(song_index, 2);
            info.counter_value = info.song_value[cur];
            info.progress = info.song_progress[cur];
            info.bar_width = bar_full_w * info.progress;
            info.bar_texture = exam_bar_texture(info.progress);
            info.bar_state = info.song_state[cur];
        }

        cache.exam_data.push_back(info);
    }
    return cache;
}

DanResultSong DanGameScreen::build_song_result(const SessionData& sd) const {
    DanResultSong song_res;
    song_res.song_title = current_song_title;
    song_res.genre_index = sd.dan.songs[song_index].genre_index;
    song_res.selected_difficulty = sd.dan.songs[song_index].difficulty;
    song_res.diff_level = sd.dan.songs[song_index].level;
    song_res.good = players[0]->get_good() - prev_good;
    song_res.ok = players[0]->get_ok() - prev_ok;
    song_res.bad = players[0]->get_bad() - prev_bad;
    song_res.drumroll = players[0]->get_total_drumroll() - prev_drumroll;
    return song_res;
}

void DanGameScreen::check_exam_failures(bool course_finished, bool song_finished) {
    if (!dan_info_cache.has_value()) {
        return;
    }
    const auto& exams = global_data.session_data[static_cast<int>(global_data.player_num)].dan.exams;
    for (int i = 0; i < std::ssize(exams); i++) {
        if (exam_failed[i]) {
            continue;
        }
        const Exam& base = exams[i];
        const Exam exam = base.gothrough ? exam_for(base, -1) : exam_for(base, std::min(song_index, 2));
        int val = exam.gothrough ? get_exam_progress(exam) : get_exam_progress_song(exam, song_index);
        bool at_boundary = exam.gothrough ? course_finished : (song_finished || course_finished);

        if (!base.gothrough && exam.red <= 0) {
            continue; // no border on this song
        }
        if (exam.range == "more" && !at_boundary && !exam_out_of_reach(exam, val)) {
            continue;
        }

        const auto mark_failed = [&] {
            exam_failed[i] = true;
            if (!exam.gothrough && i < std::ssize(exam_song_failed) && song_index < 3) {
                exam_song_failed[i][song_index] = true;
            }
        };

        if (exam.range == "more" && val < exam.red) {
            mark_failed();
            if (exam.type != "gauge") { // the arcade's gauge has no sound of its own, only the fail banner's
                audio.play_sound("dan_failed", VolumePreset::SOUND); // both kinds of border share it on the arcade
            }
            spdlog::info("Dan exam {} ({}) failed: {} < {} ({}) at {} ms (song ends {} ms)", i, exam.type, val,
                         exam.red, exam.gothrough ? "gothrough" : "per-song", clock.position(),
                         players.empty() || !players[0] ? -1.0 : players[0]->end_time);
        } else if (exam.range == "less") {
            int remaining = std::max(0, exam.red - val);
            if (remaining == 0) {
                mark_failed();
                audio.play_sound("dan_failed", VolumePreset::SOUND);
                spdlog::info("Dan exam {} ({}) failed: {} of {} used up ({}) at {} ms (song ends {} ms)", i, exam.type,
                             val, exam.red, exam.gothrough ? "gothrough" : "per-song", clock.position(),
                             players.empty() || !players[0] ? -1.0 : players[0]->end_time);
            }
        }
    }
}

// the arcade's: a border the notes and rolls still to come cannot reach any more fails at once
bool DanGameScreen::exam_out_of_reach(const Exam& exam, int value) const {
    if (value >= exam.red || song_index >= std::ssize(song_note_limits)) {
        return false;
    }
    const Player& p = *players[0];
    int notes =
        song_note_limits[song_index] - (p.get_good() + p.get_ok() + p.get_bad() - prev_good - prev_ok - prev_bad);
    Player::RollsLeft rolls = p.zdon_rolls_left();
    if (exam.gothrough) {
        for (size_t i = song_index + 1; i < song_note_limits.size(); i++) {
            notes += song_note_limits[i];
            rolls.rolls = rolls.rolls || song_rolls[i].rolls;
            rolls.balloon_hits += song_rolls[i].balloon_hits;
        }
    }
    notes = std::max(0, notes);
    if (exam.type == "judgeperfect") {
        return value + notes < exam.red;
    }
    if (exam.type == "combo") {
        return p.get_combo() - (exam.gothrough ? 0 : song_combo_base) + notes < exam.red;
    }
    if (exam.type == "renda") {
        return !rolls.rolls && value + rolls.balloon_hits < exam.red; // only balloons left: an upper limit
    }
    if (exam.type == "hit") {
        // with only balloons left there is an upper limit
        return !rolls.rolls && value + notes + rolls.balloon_hits < exam.red;
    }
    return false; // score and gauge: at the end
}

int DanGameScreen::exam_tier(const Exam& exam, int value) {
    const bool has_gold = exam.gold > 0; // the same as the red one: reaching it is gold, like the arcade's
    if (exam.range == "less") {
        if (value >= exam.red) {
            return 0;
        }
        return has_gold && value < exam.gold ? 2 : 1;
    }
    if (value < exam.red) {
        return 0;
    }
    return has_gold && value >= exam.gold ? 2 : 1;
}

void DanGameScreen::save_song_score(DanResultSong& song_res) {
    if (!zdon_unsaved_reasons(*players[0]).empty()) { // Z-DON: auto, replay, constant speed
        return;
    }
    const SessionData& sd = global_data.session_data[static_cast<int>(global_data.player_num)];
    const DanSongEntry& entry = sd.dan.songs[song_index];
    const std::string hash = dan_song_hash(entry);
    if (hash.empty()) {
        return;
    }

    const std::string player_id = get_player_id(global_data.player_num);

    const InputLog& log = players[0]->input_log;
    size_t first_hit = 0;
    for (size_t i = 1; i < log.size(); i++) {
        if (log[i].first < log[i - 1].first) {
            first_hit = i;
        }
    }
    const InputLog song_log(log.begin() + static_cast<std::ptrdiff_t>(first_hit), log.end());

    // the arcade's: no crown once a border failed (the soul gauge is not one of them: a last song that only missed it
    // keeps its crown), and the full combo ones go by the course so far
    bool failed = false;
    for (int i = 0; i < std::ssize(exam_failed); i++) {
        failed |= exam_failed[i] && (i >= std::ssize(sd.dan.exams) || sd.dan.exams[i].type != "gauge");
    }
    Score song_score = completed_play_score({.score = players[0]->get_score() - prev_score,
                                             .good = song_res.good,
                                             .ok = song_res.ok,
                                             .bad = song_res.bad,
                                             .drumroll = song_res.drumroll,
                                             .max_combo = song_max_combo},
                                            skipped, !failed);
    if (failed) {
        song_score.crown = Crown::NONE;
    } else if (players[0]->get_bad() > 0 && song_score.crown != Crown::NONE) {
        song_score.crown = Crown::CLEAR;
    } else if (players[0]->get_ok() > 0 && song_score.crown == Crown::DFC) {
        song_score.crown = Crown::FC;
    }

    ScoreSubmissionRequest request{.player_id = player_id,
                                   .hash = hash,
                                   .difficulty = entry.difficulty,
                                   .score = song_score,
                                   .modifiers = players[0]->get_modifiers(),
                                   .input_log = song_log,
                                   .judge_params = players[0]->judge_params()};

    const auto submission =
        sd.dan.gen3 ? std::nullopt : score_submission_for(player_id, scores_manager, *global_data.config);

    const ScoresManager::Batch one_commit(scores_manager, true);
    ScoreSubmitter(scores_manager, network).submit(request, submission, &song_res.score_id);
}

void DanGameScreen::save_result_data(bool all_failed) {
    SessionData& sd = global_data.session_data[static_cast<int>(global_data.player_num)];
    const int course_songs = std::min(static_cast<int>(sd.dan.songs.size()), 3);

    sd.dan_result_data.course = sd.dan;
    sd.dan_result_data.course.color = dan_color;
    sd.dan_result_data.unranked = !zdon_unsaved_reasons(*players[0]).empty();
    sd.dan_result_data.dan_title = sd.song_title;
    sd.dan_result_data.score = players[0]->get_score();
    if (dan_gauge) {
        sd.dan_result_data.gauge_length = skipped ? 0.0f : dan_gauge->get_length(); // the arcade empties it on a skip
    }
    sd.dan_result_data.max_combo = players[0]->get_max_combo();

    sd.dan_result_data.exam_data.clear();
    int check = 2; // min tier over every exam
    const auto& exams = sd.dan.exams;
    if (dan_info_cache.has_value()) {
        for (int i = 0; i < std::ssize(dan_info_cache->exam_data); i++) {
            DanResultExam re;
            re.progress = dan_info_cache->exam_data[i].progress;
            re.counter_value = dan_info_cache->exam_data[i].counter_value;
            re.bar_texture = dan_info_cache->exam_data[i].bar_texture;
            re.bar_state = dan_info_cache->exam_data[i].bar_state;
            for (int j = 0; j < 3; j++) {
                re.song_state[j] = dan_info_cache->exam_data[i].song_state[j];
            }
            re.failed = i < std::ssize(exam_failed) && exam_failed[i];
            re.song_count = dan_info_cache->exam_data[i].song_count;
            for (int j = 0; j < 3; j++) {
                re.song_value[j] = dan_info_cache->exam_data[i].song_value[j];
                re.song_progress[j] = dan_info_cache->exam_data[i].song_progress[j];
            }
            if (i < std::ssize(exams)) {
                const Exam& exam = exams[i];
                re.value = get_exam_progress(exam);
                if (skipped && exam.type == "gauge") { // the panel still holds the value from before the skip
                    re.counter_value = 0;
                    re.progress = 0;
                }
                if (!exam.gothrough) {
                    for (int j = 0; j < course_songs; j++) {
                        re.song_actual[j] = get_exam_progress_song(exam, j);
                    }
                }
                if (all_failed) {
                    re.tier = 0;
                } else if (exam.gothrough) {
                    re.tier = exam_tier(exam_for(exam, -1), get_exam_progress(exam));
                } else {
                    re.tier = 2;
                    for (int j = 0; j < course_songs; j++) {
                        const Exam border = exam_for(exam, j);
                        if (border.red > 0) { // 0: no border on that song
                            re.tier = std::min(re.tier, exam_tier(border, get_exam_progress_song(exam, j)));
                        }
                    }
                }
                if (re.tier == 0) {
                    re.failed = true;
                }
                re.bar_state = dan_bar_state(exam_for(exam, -1), get_exam_progress(exam));
                if (!exam.gothrough) {
                    for (int j = 0; j < course_songs; j++) {
                        re.song_state[j] = dan_bar_state(exam_for(exam, j), get_exam_progress_song(exam, j));
                    }
                }
            }
            check = std::min(check, re.tier);
            sd.dan_result_data.exam_data.push_back(re);
        }
    }
    if (exams.empty()) {
        check = 0; // a course with no exams cannot pass
    }

    fill_unplayed_songs();

    int total_ok = 0, total_bad = 0;
    for (const auto& s : sd.dan_result_data.songs) {
        total_ok += s.ok;
        total_bad += s.bad;
    }

    int result;
    if (check == 2) {
        result = total_bad == 0 ? (total_ok == 0 ? 6 : 5) : 4;
    } else if (check == 1) {
        result = total_bad == 0 ? (total_ok == 0 ? 3 : 2) : 1;
    } else {
        result = 0;
    }
    if (skipped) {
        result = 0;
    }
    sd.dan_result_data.odai_result = result;
    sd.dan_result_data.skipped = skipped;
    spdlog::info("Dan course verdict: check={} ok={} bad={} odai_result={}{}", check, total_ok, total_bad, result,
                 all_failed ? " (fail-out)" : "");
}

void DanGameScreen::trigger_fail_out(double current_ms) {
    failed_out = true;
    failed_out_at = current_ms;
    if (song_music) {
        audio.stop_sound(*song_music);
        song_music.reset();
    }
    if (movie) {
        movie->stop();
    }
    between.stop();

    SessionData& sd = global_data.session_data[static_cast<int>(global_data.player_num)];
    if (std::ssize(sd.dan_result_data.songs) <= song_index) {
        DanResultSong song_res = build_song_result(sd);
        song_res.unreached = skipped; // the arcade counts the skipped song as not reached
        sd.dan_result_data.songs.push_back(song_res);
    }
    const bool reached_every_song = song_index >= std::ssize(sd.dan.songs) - 1;
    save_result_data(!reached_every_song);
    score_saved = true;
    spdlog::info("Dan course ended early ({}): song {}/{} at {} ms", skipped ? "skip" : "fail-out", song_index + 1,
                 sd.dan.songs.size(), clock.position());
}

Screens DanGameScreen::on_screen_end(Screens next_screen) {
    dan_info_cache.reset();
    draw_seq.reset();
    between.stop();
    unload_dan_music();
    return GameScreen::on_screen_end(next_screen);
}

std::optional<Screens> DanGameScreen::update() {
    if (auto init = Screen::update()) {
        return init;
    }

    double current_ms = get_frame_ms(); // Z-DON: as GameScreen: the notes stay on the display's grid
    allnet_indicator.update(current_ms);

    transition->update(current_ms);
    between.update(current_ms);
    clock.update(current_ms);
    zdon_lane3d::update_mouse(); // Z-DON 3D view

    if (transition->is_finished()) {
        reset_input_lock(); // same as GameScreen; locks left over from the previous screen
    }
    if (transition->is_finished() && between.song_may_start()) {
        start_song(clock.position());
    }

    update_background(current_ms);

    resync_song(current_ms);

    if (!failed_out) {
        // the arcade's: between the songs the drum is dead, from 2.5 s after the last note until the next song's audio
        const bool more_songs =
            song_index + 1 < std::ssize(global_data.session_data[static_cast<int>(global_data.player_num)].dan.songs);
        const bool before_song =
            !song_started && clock.position() < players[0]->zdon_first_hit_ms() - kInputBeforeNoteMs;
        const bool after_song = more_songs && clock.position() >= players[0]->end_time + 2500.0;
        players[0]->zdon_input_closed = result_transition.is_started || before_song || after_song;
        players[0]->update(clock.position(), current_ms, background);
        global_data.zdon_song_pos_ms = clock.position(); // Z-DON: the skin's song progress (zdon_lua.cpp)
        // the course's combo goes on from song to song; a song's own starts at 0
        const int combo = players[0]->get_combo();
        if (combo < last_combo) {
            song_combo_base = 0;
        }
        last_combo = combo;
        song_max_combo = std::max(song_max_combo, combo - song_combo_base);
        if (!title_shown && between.song_may_start()) { // the plate comes in at the start of its cycle
            title_shown = true;
            song_info.restart();
        }
        song_info.update(current_ms);
        update_skip_dan();
    }
    result_transition.update(current_ms);

    if (!failed_out) {
        dan_info_cache = calculate_dan_info();
        check_exam_failures();

        push_dan_state();
    } else {
        constexpr double FAILOUT_RESULT_DELAY = 2800.0;
        if (current_ms >= failed_out_at + FAILOUT_RESULT_DELAY && !result_transition.is_started) {
            result_transition.start();
            audio.play_sound("dan_transition", VolumePreset::VOICE);
        }
    }

    if (result_transition.is_finished && !audio.is_sound_playing("dan_transition")) {
        return on_screen_end(Screens::DAN_RESULT);
    }

    SessionData& sd = global_data.session_data[static_cast<int>(global_data.player_num)];

    const bool final_song = song_index >= std::ssize(sd.dan.songs) - 1;
    // the arcade settles the borders right after the last note, well before the banner
    if (!failed_out && !score_saved && clock.position() >= players[0]->end_time + kBordersEndMs) {
        check_exam_failures(final_song, true);
    }
    if (!failed_out && clock.position() >= players[0]->end_time + (final_song ? kDanResultMs : kSongResultMs)) {
        // a failed border ends the course after its song, whose music plays to its end like any other
        const bool is_last = final_song || std::ranges::any_of(exam_failed, [](bool failed) { return failed; });
        // Save per-song result if not yet saved for this song
        if (std::ssize(sd.dan_result_data.songs) <= song_index) {
            DanResultSong song_res = build_song_result(sd);
            save_song_score(song_res);
            sd.dan_result_data.songs.push_back(song_res);
        }

        if (is_last) {
            const double since_end = clock.position() - players[0]->end_time;
            if (!score_saved && since_end >= kDanResultMs) {
                save_result_data(!final_song);
                // the arcade's: the banner goes by the borders, not the gauge, and a course a border ends early has one
                players[0]->dan_verdict = sd.dan_result_data.odai_result;
                players[0]->spawn_ending_anim(background.has_value() ? &*background : nullptr);
                if (!final_song) {
                    spdlog::info("Dan course fails at the end of song {}/{}", song_index + 1, sd.dan.songs.size());
                }
                score_saved = true;
            }
            constexpr double RESULT_DELAY = kDanResultMs + 5000.0, MAX_TAIL = 20000.0;
            const bool music_running = song_music && audio.is_sound_playing(*song_music);
            if (since_end >= RESULT_DELAY && (!music_running || since_end >= MAX_TAIL) &&
                !result_transition.is_started) {
                result_transition.start();
                audio.play_sound("dan_transition", VolumePreset::VOICE);
            }
        } else {
            if (std::ssize(song_stats) <= song_index) {
                song_stats.push_back(current_song_stats());
            }

            // The cabinet lets the song's audio play out before the next one starts; the
            // chart's last note is only where judging ends. Wait for the music to stop
            // (capped, in case a file has a long silent tail).
            constexpr double MAX_TAIL_MS = 20000.0;
            constexpr double MIN_TAIL_MS = 2600.0;
            const double since_end = clock.position() - players[0]->end_time;
            const bool music_running = song_music && audio.is_sound_playing(*song_music);
            if (since_end >= DanBetween::CLOSE_AFTER_NOTES_MS && !between.is_held()) {
                close_doors_over_outro(sd.dan.songs[song_index + 1]);
            }
            if (since_end < MIN_TAIL_MS || (music_running && since_end < MAX_TAIL_MS)) {
                return global_keys();
            }
            song_max_combo = 0;
            song_combo_base = last_combo = players[0]->get_combo();

            prev_good = players[0]->get_good();
            prev_ok = players[0]->get_ok();
            prev_bad = players[0]->get_bad();
            prev_drumroll = players[0]->get_total_drumroll();
            prev_score = players[0]->get_score();

            song_index++;
            song_started = false;
            try {
                change_song();
            } catch (const std::exception& e) {
                spdlog::error("Dan: could not start song {}: {}", song_index + 1, e.what());
                return on_screen_end(Screens::DAN_SELECT);
            }
        }
    }

    return global_keys();
}

// back / restart
std::optional<Screens> DanGameScreen::global_keys() {
    if (check_key_pressed(global_data.config->keys.back_key)) {
        return on_screen_end(Screens::DAN_SELECT);
    }
    if (check_key_pressed(global_data.config->keys.restart_key)) {
        unload_song();
        song_index = 0;
        prev_good = prev_ok = prev_bad = prev_drumroll = prev_score = 0;
        song_stats.clear();
        result_transition = ResultTransition(PlayerNum::DAN);
        audio.stop_playing_sounds(true);
        try {
            init_dan();
        } catch (const std::exception& e) {
            spdlog::error("Dan: could not restart the course: {}", e.what());
            return on_screen_end(Screens::DAN_SELECT);
        }
        audio.play_sound("restart", VolumePreset::SOUND);
    }

    return std::nullopt;
}

void DanGameScreen::push_dan_state() {
    if (!background.has_value() || !background->wants_dan()) {
        return;
    }
    if (!dan_info_cache.has_value()) {
        return;
    }

    if (!dan_state.valid()) {
        dan_state = script_manager.lua->create_table();
    }
    sol::table& st = dan_state;
    const SessionData& sd = global_data.session_data[static_cast<int>(global_data.player_num)];

    st["dan_color"] = dan_color;
    st["dan_title"] = sd.song_title;
    st["song_index"] = song_index;
    st["song_count"] = static_cast<int>(sd.dan.songs.size());
    st["total_notes"] = total_notes;
    st["remaining_notes"] = dan_info_cache->remaining_notes;
    st["gauge"] = dan_gauge ? dan_gauge->get_length() : 0.0f; // 0-100%
    st["gauge_max"] = 100.0f;

    sol::table rows = lua_subtable(st, "exams");
    const auto& exams = sd.dan.exams;
    for (int i = 0; i < std::ssize(dan_info_cache->exam_data); i++) {
        const DanExamInfo& info = dan_info_cache->exam_data[i];
        sol::table row = lua_subtable(rows, i + 1);
        row["type"] = info.exam_type;
        row["range"] = info.exam_range;
        row["red"] = info.red_value;
        row["gold"] =
            (i < std::ssize(exams)) ? exam_for(exams[i], exams[i].gothrough ? -1 : std::min(song_index, 2)).gold : 0;
        if (i < std::ssize(exams) && exams[i].per_song()) {
            sol::table sr = lua_subtable(row, "song_red"), sg = lua_subtable(row, "song_gold");
            for (int j = 0; j < std::ssize(exams[i].song_red); j++) {
                sr[j + 1] = exams[i].song_red[j];
                sg[j + 1] = exam_for(exams[i], j).gold;
            }
        }
        row["value"] = info.counter_value;
        row["progress"] = info.progress;
        row["bar"] = info.bar_texture;
        row["failed"] = (i < std::ssize(exam_failed)) ? exam_failed[i] : false;
    }

    background->handle_dan(global_data.player_num, st);
}

void DanGameScreen::draw() {
    zdon_set_lane3d_pivot();
    if (zdon_lane3d::begin_frame()) { // Z-DON 3D view: each layer on its own plane (zdon_lane3d.h)
        using zdon_lane3d::Layer;
        clear_background(Color::BLACK);
        zdon_lane3d::begin_layer(Layer::BACKGROUND);
        if (background.has_value()) {
            background->draw_back();
        }
        zdon_lane3d::end_layer();
        for (const Layer layer :
             {Layer::LANE, Layer::TARGET, Layer::NOTES, Layer::JUDGMENTS, Layer::HUD, Layer::EFFECTS}) {
            zdon_lane3d::begin_layer(layer);
            if (layer == Layer::LANE) { // as flat: the exam panel, the dan gauge, then the lane
                if (dan_info_cache.has_value() && draw_seq.has_value()) {
                    const SessionData& sd = global_data.session_data[static_cast<int>(global_data.player_num)];
                    draw_seq->draw(*dan_info_cache, exam_failed, song_index, dan_color, sd.dan.rank, get_frame_ms());
                }
                if (dan_gauge) {
                    dan_gauge->draw();
                }
                if (background.has_value()) {
                    background->draw_gauge(PlayerNum::P1);
                }
            }
            if (players.size() == 1) {
                players[0]->draw(clock.position(), 0, 184 * tex.screen_scale);
            }
            zdon_lane3d::end_layer();
        }
        if (background.has_value()) {
            zdon_lane3d::begin_layer(Layer::FOREGROUND);
            background->draw_fore();
            zdon_lane3d::end_layer();
        }
        zdon_lane3d::begin_layer(Layer::OVERLAY);
        draw_overlay_hud(between.song_may_start()); // the title waits for the doors (the arcade's)
        zdon_lane3d::end_layer();
        zdon_lane3d::end_frame();
        between.draw(184 * tex.screen_scale); // the card between songs stays flat, like a transition
        draw_overlay_flat();
        return;
    }
    if (background.has_value()) {
        background->draw_back();
    }
    if (dan_info_cache.has_value() && draw_seq.has_value()) {
        const SessionData& sd = global_data.session_data[static_cast<int>(global_data.player_num)];
        draw_seq->draw(*dan_info_cache, exam_failed, song_index, dan_color, sd.dan.rank, get_frame_ms());
    }
    if (dan_gauge) {
        dan_gauge->draw();
    }
    if (background.has_value()) {
        background->draw_gauge(PlayerNum::P1);
    }
    if (players.size() == 1) {
        players[0]->draw(clock.position(), 0, 184 * tex.screen_scale);
    }
    between.draw(184 * tex.screen_scale);
    if (background.has_value()) {
        background->draw_fore();
    }
    draw_overlay(between.song_may_start());
}

void DanGameScreen::update_skip_dan() {
    if (skip_lane == PlayerNum::ALL) {
        return;
    }
    // as the arcade: from the doors' opening to the song's last note, each song counting afresh
    if (!skipped && !clock.is_paused()) {
        if (between.song_may_start() && !notes_over()) {
            poll_skip_dan();
        } else {
            skip_count = 0;
            skip_last = -1;
            skip_text.reset();
            while (is_l_kat_pressed(skip_lane) || is_r_kat_pressed(skip_lane)) { // not kept for the next song
            }
        }
    }
    push_skip_state();
}

void DanGameScreen::poll_skip_dan() {
    size_t play_hits = 0;
    for (const auto& player : players) {
        if (player) {
            play_hits += player->input_log.size();
        }
    }
    if (play_hits != skip_play_hits) {
        skip_play_hits = play_hits;
        if (skip_count > 0 && skip_count < SKIP_HITS) {
            skip_count = 0;
            skip_last = -1;
            skip_text.reset();
        }
    }

    int value = -1;
    if (is_l_kat_pressed(skip_lane)) {
        value = 1;
    } else if (is_r_kat_pressed(skip_lane)) {
        value = 0;
    }
    while (is_l_kat_pressed(skip_lane) || is_r_kat_pressed(skip_lane)) {
    }
    if (value < 0) {
        return;
    }

    if (skip_count == 0) {
        skip_count = 1;
        skip_last = value;
    } else if (value != skip_last) {
        skip_count++;
        skip_last = value;
    } else {
        return;
    }

    const bool skin_draws = background.has_value() && background->wants_skip();
    const SkinInfo* pos = skin_draws ? nullptr : tex.get_skin_config(SC::SKIP_COUNTER);
    if (pos) {
        skip_text = std::make_unique<OutlinedText>(std::to_string(skip_count) + "/" + std::to_string(SKIP_HITS),
                                                   (pos->font_size > 0 ? pos->font_size : 40), Color::WHITE,
                                                   Color::BLACK, false, 4);
    }

    if (skip_count >= SKIP_HITS) {
        do_skip_dan();
    }
}

void DanGameScreen::do_skip_dan() {
    skipped = true;
    const bool skin_draws = background.has_value() && background->wants_skip();
    const SkinInfo* used = skin_draws ? nullptr : tex.get_skin_config(SC::SKIP_USED_TEXT);
    if (used) {
        skip_text = std::make_unique<OutlinedText>(tex.skin_text("skip_used", global_data.config->general.language, ""),
                                                   (used->font_size > 0 ? used->font_size : 40), Color::WHITE,
                                                   Color::BLACK, false, 4);
    } else {
        skip_text.reset();
    }
    spdlog::info("Dan enso skipped on song {} of {} at {} ms -- ending the whole course", song_index + 1,
                 global_data.session_data[static_cast<int>(global_data.player_num)].dan.songs.size(), clock.position());
    if (players.size() == 1 && players[0]) {
        players[0]->cut_to_end(clock.position(), prev_good, prev_ok, prev_bad);
    }
    trigger_fail_out(get_current_ms());
}
