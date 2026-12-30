#include "title.h"

#include <algorithm>
#include <array>
#include <random>

#include "../libs/file/config.h"
#include "../libs/file/filesystem.h"
#include "../libs/fixed_step.h"
#include "../libs/global_data.h"
#include "../libs/input/input.h"
#include "../libs/jobs.h"
#include "../libs/network/network.h"
#include "../libs/network/updater.h"
#include "../libs/spare_thread.h"
#include "../libs/zdon_quit.h"

#ifdef CARD_READER_ENABLED
#include "../libs/optional/card_reader.h"
static std::unique_ptr<card_reader::Reader> g_card_reader;
static double g_next_card_start_ms = 0;
#endif

// Z-DON: with a USIO board and coin mode on, starting takes a credit (a coin or service press adds one)
static bool zdon_take_credit() {
    auto& c = *global_data.config;
    if (!c.usio.enabled || !c.general.zdon_coin_mode) {
        return true;
    }
    if (c.general.zdon_coin_credits <= 0) {
        audio.play_sound("error", VolumePreset::ATTRACT_MODE);
        return false;
    }
    c.general.zdon_coin_credits--;
    save_config(c);
    return true;
}

// Z-DON: the glyphs of the entry screen's boards, drawn into the font cache by a job (5 ms of that screen's start)
static void entry_labels_ahead() {
    std::string labels;
    for (const char* key :
         {"entry_game", "entry_waiwai", "entry_dan", "entry_practice", "entry_ai_battle", "entry_enso_battle",
          "entry_record", "entry_online", "entry_costume", "entry_shop", "entry_settings"}) {
        if (font_manager.get_text_info(key) != nullptr) {
            labels += font_manager.get_text_label(key);
        }
    }
    if (const SkinInfo* box = tex.get_skin_config(SC::ENTRY_BOX_TEXT); box != nullptr && !labels.empty()) {
        jobs::submit(jobs::Priority::Normal,
                     [labels, size = box->font_size] { font_manager.register_text(labels, static_cast<int>(size)); });
    }
}

void TitleScreen::on_screen_start() {
    Screen::on_screen_start();
    entry_labels_ahead();
    kinotake_indicator = KinotakeIndicator("attract");
    announce_mode.clear();
    announce_campaigns.clear();
    reset_attract_objects();
    load_videos();
    network.popular_songs(); // asked for now, so the first loop has them
    state = TitleState::OP_VIDEO;
    prepare_video(state);
    // A skin without this key just draws nothing rather than dereferencing a null SkinInfo.
    if (const SkinInfo* hit_taiko_info = font_manager.get_text_info("hit_taiko_to_start")) {
        hit_taiko_text =
            std::make_unique<OutlinedText>(font_manager.get_text_label("hit_taiko_to_start"), hit_taiko_info->font_size,
                                           Color::WHITE, Color::BLACK, false, 4);
    }
    fade_out = tex.require_animation<FadeAnimation>(13);
    text_overlay_fade = tex.require_animation<FadeAnimation>(14);
    text_overlay_fade->start();
    t_caution = tex.has_texture("tournament/caution") ? tex.get_texture("tournament/caution") : nullptr;

    // Session over: undo card-login access code overrides
    for (int i = 0; i < 2; i++) {
        if (!global_data.card.overridden[i]) {
            continue;
        }
        (i == 0 ? global_data.config->network.access_code_1 : global_data.config->network.access_code_2) =
            global_data.card.prev_code[i];
        global_data.card.overridden[i] = false;
    }
    scores_manager.clear_guests();
    set_song_list_account("");
    global_data.credit.guest = false;
    scores_manager.player_1 = global_data.config->network.access_code_1;
    scores_manager.player_2 = global_data.config->network.access_code_2;
    global_data.card.reader_valid = false;
    global_data.card.reader_hex.clear();

#ifdef CARD_READER_ENABLED
    g_next_card_start_ms = 0;
    // Card reader only matters when online (case 4: offline scan does nothing)
    // Opened on a worker thread; update() starts polling once it is ready
    if (global_data.config && global_data.config->network.online_play && global_data.config->card_reader.enabled) {
        card_reader::reader_opener().request(
            global_data.config->card_reader.port, global_data.config->card_reader.baudrate,
            global_data.config->card_reader.backend, global_data.config->card_reader.device);
    }
#endif

    // Re-check for skin updates every time the title screen opens.
    if (global_data.config && global_data.config->general.skin_updater) {
        skin_updater.start();
    }
}

static void scan_mp4_folder(const char* folder, std::vector<fs::path>& out) {
    try {
        fs::path path = resolve_skin_path(std::string("Videos/") + folder);
        if (fs::exists(path)) {
            for (const auto& entry : fs::recursive_directory_iterator(path)) {
                if (entry.path().extension() == ".mp4") {
                    out.push_back(entry.path());
                }
            }
        } else {
            spdlog::warn("{} folder not found", folder);
        }
    } catch (const fs::filesystem_error& e) {
        spdlog::warn("Failed to scan {} folder: {}", folder, e.what());
    }
}

static std::string movie_language() {
    const std::string& language = global_data.config->general.language;
    if (language.starts_with("zh")) {
        return "cn_tw";
    }
    if (language.starts_with("ko")) {
        return "kor";
    }
    return language.starts_with("ja") ? "jpn" : "en_us";
}

void TitleScreen::load_videos() {
    op_video_list.clear();
    attract_video_list.clear();
    scan_mp4_folder("op_videos", op_video_list);
    scan_mp4_folder("attract_videos", attract_video_list);

    // Movies named ..._<language> exist once per language: only this language's are shown, as on the arcade
    static constexpr std::array<std::string_view, 4> kLanguages = {"_jpn", "_en_us", "_cn_tw", "_kor"};
    const std::string wanted = "_" + movie_language();
    std::erase_if(attract_video_list, [&](const fs::path& path) {
        const std::string stem = path.stem().string();
        return !stem.ends_with(wanted) &&
               std::ranges::any_of(kLanguages, [&](std::string_view language) { return stem.ends_with(language); });
    });
    // of these the how-to-play demo is shown every loop
    attract_demo.reset();
    std::erase_if(attract_video_list, [&](const fs::path& path) {
        if (!path.stem().string().starts_with("attractdemo_")) {
            return false;
        }
        attract_demo = path;
        return true;
    });
    std::ranges::sort(attract_video_list);
}

static size_t random_index(size_t count) {
    std::mt19937 rng(fixed_step::seed());
    return std::uniform_int_distribution<size_t>(0, count - 1)(rng);
}

// The arcade plays all its movies in number order in one loop; a skin has far more of them, so each loop shows the next
// one. The first is random: it would always be the same one after a start of the game.
static const fs::path& next_attract_video(const std::vector<fs::path>& list) {
    static std::optional<size_t> index;
    index = (index ? *index + 1 : random_index(list.size())) % list.size();
    return list[*index];
}

bool TitleScreen::has_video(TitleState in_state) const {
    switch (in_state) {
    case TitleState::OP_VIDEO:
        return !op_video_list.empty();
    case TitleState::ATTRACT_DEMO:
        return attract_demo.has_value();
    case TitleState::ATTRACT_VIDEO:
        return !attract_video_list.empty();
    default:
        return false;
    }
}

void TitleScreen::prepare_video(TitleState for_state) {
    next_video = {};
    next_video_state = for_state;
    if (!has_video(for_state)) {
        return;
    }
    const fs::path path = for_state == TitleState::OP_VIDEO       ? op_video_list[random_index(op_video_list.size())]
                          : for_state == TitleState::ATTRACT_DEMO ? *attract_demo
                                                                  : next_attract_video(attract_video_list);
    next_video = spare_thread::async([path] { return std::make_unique<VideoPlayer>(path); });
    fixed_step::wait(next_video);
}

// for the first state after this one that shows a movie
void TitleScreen::prepare_next_video() {
    TitleState s = state;
    do {
        s = next_state(s);
        if (has_video(s)) {
            prepare_video(s);
            return;
        }
    } while (s != state);
}

void TitleScreen::reset_attract_objects() {
    next_video = {};
    op_video.reset();
    attract_video.reset();
    warning_board.reset();
    attract_scene.reset();
    tournament.reset();
    network_msg.hide();
    gacha_busy = false;
    gacha_waiting = false;
    gacha_puchichara.reset();
    msg_until_ms = 0.0;
}

Screens TitleScreen::on_screen_end(Screens next_screen) {
    reset_attract_objects();

#ifdef CARD_READER_ENABLED
    // Clean up card reader
    if (g_card_reader) {
        g_card_reader->stop_polling();
        g_card_reader->led_reset();
        g_card_reader.reset();
    }
#endif

    // Z-DON: a check that ran past the loading screen (or the one above) replaced skin files. What is loaded is of
    // the old files, what loads from here on of the new ones, and textures, their numbers and scripts would no
    // longer fit each other: load the skin again before the next screen, while no one is waiting on a song.
    if (skin_updater.take_reload()) {
        spdlog::info("Skin files were updated; loading the skin again");
        global_data.skin_reload_pending = true;
    }

    return Screen::on_screen_end(next_screen);
}

// Skins with zdon_attract_caution_last (Nijiiro) run the current cabinet's loop: title, demo, songs, movie, caution
TitleState TitleScreen::next_state(TitleState from) const {
    const bool caution_last = tex.skin_config_by_name.contains("zdon_attract_caution_last");
    const TitleState loop_end = network.is_tournament() ? TitleState::TOURNAMENT : TitleState::OP_VIDEO;
    switch (from) {
    case TitleState::OP_VIDEO:
        return caution_last ? TitleState::ATTRACT_DEMO : TitleState::WARNING;
    case TitleState::WARNING:
        return caution_last ? loop_end : TitleState::ATTRACT_DEMO;
    case TitleState::ATTRACT_DEMO:
        return caution_last ? TitleState::ATTRACT_CAMERA : TitleState::ATTRACT_VIDEO;
    case TitleState::ATTRACT_VIDEO:
        return caution_last ? TitleState::WARNING : TitleState::ATTRACT_CAMERA;
    case TitleState::ATTRACT_CAMERA:
        return caution_last ? TitleState::ATTRACT_VIDEO : loop_end;
    case TitleState::TOURNAMENT:
        break;
    }
    return TitleState::OP_VIDEO;
}

bool TitleScreen::run_video_state(std::unique_ptr<VideoPlayer>& video, double current_ms) {
    if (!video) {
        if (!has_video(state)) {
            return false;
        }
        if (!next_video.valid() || next_video_state != state) {
            prepare_video(state);
        }
        if (next_video.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            return true; // still opening
        }
        video = next_video.get();
        video->set_volume(global_data.config->volume.attract_mode);
        video->start(current_ms);
        prepare_next_video();
    }
    video->update(current_ms);
    if (!video->is_finished()) {
        return true;
    }
    video->stop();
    video.reset();
    return false;
}

bool TitleScreen::run_state(double current_ms) {
    switch (state) {
    case TitleState::OP_VIDEO:
        return run_video_state(op_video, current_ms);
    case TitleState::WARNING:
        if (!warning_board) {
            warning_board.emplace(current_ms);
        }
        warning_board->update(current_ms);
        if (warning_board->is_finished()) {
            warning_board.reset();
            return false;
        }
        return true;
    case TitleState::ATTRACT_DEMO:
    case TitleState::ATTRACT_VIDEO:
        return run_video_state(attract_video, current_ms);
    case TitleState::ATTRACT_CAMERA:
        if (!attract_scene) {
            // no songs (offline, or the list is still on its way): the scene would be an empty background
            const auto* songs = network.popular_songs();
            if (songs == nullptr || songs->empty()) {
                return false;
            }
            attract_scene.emplace();
        }
        attract_scene->update(current_ms);
        if (attract_scene->is_finished()) {
            attract_scene.reset();
            return false;
        }
        return true;
    case TitleState::TOURNAMENT:
        if (!tournament) {
            tournament.emplace(current_ms);
        }
        tournament->update(current_ms);
        if (tournament->is_finished() && !gacha_busy) {
            tournament.reset();
            return false;
        }
        return true;
    }
    return false;
}

void TitleScreen::scene_manager(double current_ms) {
    if (fade_out->is_started) {
        return;
    }
    // a state with nothing to show is passed in the same frame; at most one round
    constexpr int kStates = 6;
    for (int i = 0; i < kStates && !run_state(current_ms); i++) {
        state = next_state(state);
    }
}

void TitleScreen::silence_attract() {
    for (auto* video : {&op_video, &attract_video}) {
        if (*video) {
            (*video)->set_volume(0.0f);
        }
    }
    for (const char* name : {"error", "bachi_hit", "bachi_swipe", "warning_voiceover", "camera"}) {
        if (audio.is_sound_playing(name)) {
            audio.stop_sound(name);
        }
    }
}

void TitleScreen::update_announce(double current_ms) {
    auto campaigns = network.active_campaigns();
    std::erase(campaigns, "kinotake");
    std::string mode;
    if (!campaigns.empty()) {
        mode = network.is_tournament() ? "tournament" : kinotake_on ? "" : "campaign";
    }
    if (mode != announce_mode || campaigns != announce_campaigns) {
        announce_mode = mode;
        announce_campaigns = campaigns;
        if (!mode.empty()) {
            announce = AttractAnnounce(mode, campaigns);
        }
    }
    if (!announce_mode.empty()) {
        announce.update(current_ms);
    }
}

std::optional<Screens> TitleScreen::update() {
    if (auto next = Screen::update()) {
        return next;
    }
    double current_ms = get_current_ms();

    text_overlay_fade->update(current_ms);
    fade_out->update(current_ms);
    allnet_indicator.update(current_ms);
    kinotake_on = kinotake_indicator.refresh();
    kinotake_indicator.update(current_ms);
    update_announce(current_ms);
    entry_overlay.update(current_ms);

    if (fade_out->is_finished) {
        return on_screen_end(Screens::ENTRY);
    }

#ifdef CARD_READER_ENABLED
    if (!g_card_reader) {
        if (auto opened = card_reader::reader_opener().take()) {
            g_card_reader = std::move(*opened);
            if (!g_card_reader) {
                spdlog::warn("Failed to initialize card reader");
            }
        }
    }
    if (g_card_reader && !g_card_reader->is_polling() && !fade_out->is_started && current_ms >= g_next_card_start_ms) {
        if (g_card_reader->start_polling()) {
            g_card_reader->set_led_color(255, 255, 255); // White for polling
            spdlog::info("Card reader polling started");
        }

        g_next_card_start_ms = get_current_ms() + 1000;
    }

    if (g_card_reader && g_card_reader->is_polling()) {
        const bool accepts_card = !fade_out->is_started;
        g_card_reader->set_accepting_cards(accepts_card);
        if (auto event = g_card_reader->take_event(); accepts_card && event) {
            global_data.card.reader_hex = event->card.card_id;
            global_data.card.reader_valid = true;

            spdlog::info("Card detected, transitioning to entry screen");
            g_card_reader->set_led_color(0, 255, 0);
            g_card_reader->stop_polling();

            if (!fade_out->is_started && zdon_take_credit()) {
                silence_attract();
                fade_out->start();
                tex.list_ahead("entry");
                fade_out->unlock_input();
                audio.play_sound("don", VolumePreset::HITSOUND);
            }
        }
    }
#endif

    // Z-DON: the back key (Esc) on the title screen quits, like the quit key
    if (!fade_out->is_started && check_key_pressed(global_data.config->keys.back_key)) {
        zdon_quit_requested = true;
        return std::nullopt;
    }

    scene_manager(current_ms);
    if (!update_gacha(current_ms) && menu_confirm_pressed()) {
        start_entry();
    }
    return std::nullopt;
}

void TitleScreen::start_entry() {
    if (!fade_out->is_started && !zdon_take_credit()) {
        return;
    }
    if (!fade_out->is_started) {
        silence_attract();
        fade_out->start();
        tex.list_ahead("entry");
    }
    fade_out->unlock_input();
    audio.play_sound("don", VolumePreset::HITSOUND);
}

bool TitleScreen::update_gacha(double current_ms) {
    network_msg.update(current_ms);
    float msg_wait_ms = 2000;
    if (state != TitleState::TOURNAMENT || !tournament.has_value()) {
        return false;
    }

    if (auto result = network.take_gacha_result()) {
        gacha_waiting = false;
        if (result->puchichara >= 0) {
            gacha_puchichara = result->puchichara;
            network_msg.show("clear_reading_ok");
        } else {
            network_msg.show("error_" + result->error);
            audio.play_sound("error", VolumePreset::ATTRACT_MODE);
        }
        msg_until_ms = current_ms + msg_wait_ms;
    }
    if (msg_until_ms > 0.0 && current_ms >= msg_until_ms) {
        msg_until_ms = 0.0;
        network_msg.hide();
        if (gacha_puchichara.has_value()) {
            tournament->spin(*gacha_puchichara);
            gacha_puchichara.reset();
        }
    }
    if (gacha_busy && !gacha_waiting && msg_until_ms == 0.0 && tournament->can_spin()) {
        gacha_busy = false;
    }
    if (gacha_busy) {
        return true;
    }

    if (!network.is_tournament() || !tournament->can_spin() || !key_pressed(SDL_SCANCODE_RETURN)) {
        return false;
    }
    gacha_busy = true;
    audio.play_sound("don", VolumePreset::HITSOUND);
    const std::string& code = global_data.config->network.access_code_1;
    if (code.empty() || code == "0" || code == "1") {
        network_msg.show("error_not_play");
        audio.play_sound("error", VolumePreset::ATTRACT_MODE);
        msg_until_ms = current_ms + msg_wait_ms;
    } else {
        gacha_waiting = true;
        network.spin_gacha(code);
        network_msg.show("clear_reading");
    }
    return true;
}

void TitleScreen::draw() {
    if (state == TitleState::OP_VIDEO && op_video) {
        op_video->draw();
    } else if (state == TitleState::WARNING && warning_board) {
        warning_board->draw();
    } else if ((state == TitleState::ATTRACT_DEMO || state == TitleState::ATTRACT_VIDEO) && attract_video) {
        attract_video->draw();
    } else if (state == TitleState::ATTRACT_CAMERA && attract_scene) {
        attract_scene->draw();
    } else if (state == TitleState::TOURNAMENT && tournament) {
        tournament->draw();
        network_msg.draw();
    }
    if (t_caution && state != TitleState::TOURNAMENT && (network.is_tournament() || network.tournament_offline())) {
        tex.draw_texture(t_caution, {.frame = network.is_tournament() ? 0 : 1});
    }

    if (state != TitleState::OP_VIDEO && state != TitleState::TOURNAMENT) {
        if (kinotake_on) {
            kinotake_indicator.draw();
        }
        if (!announce_mode.empty()) {
            announce.draw();
        }
    }
    draw_rectangle(0, 0, tex.screen_width, tex.screen_height, fade(Color::WHITE, fade_out->attribute));
    coin_overlay.draw();
    allnet_indicator.draw();
    entry_overlay.draw(true);

    if (const SkinInfo* hit_taiko_info = font_manager.get_text_info("hit_taiko_to_start");
        hit_taiko_info && hit_taiko_text) {
        hit_taiko_text->draw({.x = static_cast<float>(tex.screen_width * 0.25 - hit_taiko_text->width / 2),
                              .y = hit_taiko_info->y,
                              .fade = text_overlay_fade->attribute});
        hit_taiko_text->draw({.x = static_cast<float>(tex.screen_width * 0.75 - hit_taiko_text->width / 2),
                              .y = hit_taiko_info->y,
                              .fade = text_overlay_fade->attribute});
    }
}
