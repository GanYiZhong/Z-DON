#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <toml++/toml.h>
#include <vector>

#include "../network/online_songs.h"

namespace fs = std::filesystem;

struct Config;
// Platform overrides applied after config.toml is read, and extra keys written when saving
// (implemented per platform; no-ops on most).
void platform_load_config(Config& config, const toml::table& file);
void platform_save_config(const Config& config, toml::table& out);

struct GeneralConfig {
    bool fps_counter = false;
    int audio_offset = 0;
    int visual_offset = 0;
    std::string language = "en";
    // Z-DON: the language follows the system's (detect_system_language) on every start; `language` keeps
    // what it resolved to, so upstream builds still read a language they know
    bool zdon_language_auto = false;
    // Z-DON: the settings screen's choice, "auto" or a language (apply_language_choice)
    std::string zdon_language_choice;
    bool song_timer = false;
    bool judge_counter = false;
    bool show_timing_offset = false;
    bool zdon_hit_timing = true;    // Z-DON: per-hit early / late data for the skin (marks, result graph)
    bool zdon_song_progress = true; // Z-DON: song position / GOGO sections for the skin's progress bar
    // Z-DON: which hits the skin marks FAST / SLOW: "half" (off by more than half the good window),
    // "ok" (outside the good window), "all" (every hit)
    std::string zdon_hit_timing_show = "half";
    // Z-DON: the difficulty folder's "not cleared / FC / DFC" orders list only those songs (off: those first)
    bool zdon_sort_filter = true;
    bool zdon_practice_loop = true; // Z-DON: practice resumed at a jump mark loops to the next mark
    int zdon_ai_level = 5;          // Z-DON AI battle (zdon_ai.h): the AI's skill 1..10, +1 per match won, -1 per loss
    // Z-DON coin mode (default off): the skin shows the cabinet's credit text (COIN(S) n) instead of the free-play
    // text. There is no coin input: zdon_coin_credits is a plain counter the player edits in config.toml.
    bool zdon_coin_mode = false;
    int zdon_coin_credits = 0;
    int zdon_ai_wins = 0; // Z-DON AI battle: matches won so far
    bool offset_bar = false;
    std::string log_level = "info";
    int practice_mode_bar_delay = 1;
    std::string score_method = "shinuchi";
    bool display_bpm = false;
    int webcam_number = -1;
    bool touch_input = false;
    float touch_drum_size = 1.0f;
    bool skin_updater = true;
    bool auto_update = true;
    bool fast_transitions = false;
    bool pause_menu = true;             // Z-DON: Escape / Space open a pause menu during a song (false: Escape leaves)
    bool zdon_early_hitsound = false;   // Z-DON: the input thread plays the hit sound (libs/input/early_hit.h)
    bool zdon_press_time_judge = false; // Z-DON: judge a hit at the press time rather than the frame's time
    bool zdon_key_lock = true; // Z-DON: after a don the drum keys rest one 120 fps frame, after a kat two (CHN05)
    // Z-DON: a branch is decided one measure before its head at any speed (off: when its first note appears)
    bool zdon_branch_by_measure = false;
    bool zdon_lane3d = false; // Z-DON: the lanes on a 3D plane the mouse and skin scripts turn (zdon_lane3d.h)
    bool zdon_remember_difficulty = false; // Z-DON: each song reopens on the difficulty last played on it
    bool zdon_hit_error_bar = false;       // Z-DON: a timing bar under the judge circle with the last hits' offsets
    int zdon_target_score = 0;             // Z-DON: a "target / to go" chip during play (0 = off)
    bool zdon_new_best_chip = false;       // Z-DON: "New best +N" on the result screen when a saved play beats it
    bool zdon_ka_mark = false;             // Z-DON: a white cross on ka notes, so they differ by shape too
    bool zdon_hist_auto_open = false;      // Z-DON: the result screen's hit timing panel starts open
    bool zdon_practice_metronome = false;  // Z-DON: practice mode ticks on every beat
    int zdon_lane3d_preset = 0;            // the view each song starts in: 0 flat, 1 tilt, 2 highway, 3 angle
    bool zdon_lane3d_hint_shown = false;   // the controls' hint was shown once
    bool ignore_account_appearance = true;
    bool discord_rpc = true;
};

struct LimitsConfig {
    bool timer_frozen = true;
    int song_limit = 0;
    int practice_time_limit = 120; // seconds, 0 = unlimited
};

struct CardReaderConfig {
    std::string backend = "serial";
    std::string device;
    bool enabled = false;
    std::string port = "/dev/ttyUSB0";
    int baudrate = 38400;
};

struct NetworkConfig {
    std::string access_code_1;
    std::string access_code_2;
    bool online_play = false;
    bool sync_scores = false;
    bool auto_login = true;
    bool guest_mode = false; // seats joined without a card play as guests: nothing is saved
    // Z-DON: a self-hosted server (server/zdon_server.py); empty = the compiled-in one, if any
    std::string zdon_server_url;
    std::string zdon_server_key;
    // where zdon_update.ps1 and the in-game check look for releases; empty = <zdon_server_url>/update/windows
    std::string zdon_update_url;
    bool zdon_update_check = true;
    // Z-DON: the build's own online song list was added to tja_path once (a player who removes it keeps it removed)
    bool zdon_manifest_offered = false;
    // Z-DON: the TaikoForge login (scenes/zdon_login.h): the server's token for it (not the password) and the email
    std::string forge_token;
    std::string forge_email;
};

struct PathsConfig {
    std::vector<fs::path> tja_path;
    online_songs::Manifests song_manifests; // tja_path entries that are manifest URLs, and the mirror each became
    std::vector<fs::path> listed_plain; // Z-DON: tja_path entries written as plain folders, kept as written when saved
    fs::path start_path; // box folder song select opens in: absolute or relative to a tja_path; empty for the roots
    fs::path skin;
};

struct KeysConfig {
    int exit_key = 0;
    int fullscreen_key = 0;
    int borderless_key = 0;
    int pause_key = 0; // Z-DON: opens the pause menu (upstream 5f369cc dropped it; Escape opens its menu)
    int back_key = 0;
    int uncleared_song_key =
        0;                   // Z-DON: song select jumps to the next song not cleared on this difficulty (0 = unbound)
    int random_song_key = 0; // Z-DON: song select jumps to a random song of the listing (0 = unbound)
    int restart_key = 0;
    // Menus use a fixed gamepad layout instead of the drum bindings (see input.cpp)
    bool gamepad_menu_layout = false;
};

struct DrumBindings {
    std::vector<int> left_kat;
    std::vector<int> left_don;
    std::vector<int> right_don;
    std::vector<int> right_kat;
};

struct MidiConfig {
    // Case-sensitive substring of the MIDI port name; empty disables MIDI.
    std::string device;
    // MIDI channels are exposed to config as 1-16; 0 accepts any channel.
    int channel = 0;
    // Parallel arrays: MIDI note -> gamepad button number.
    std::vector<int> notes;
    std::vector<int> buttons;
};

// Z-DON: a cabinet's USIO board read through the cabinet's own bnusio.dll (libs/input/zdon_usio.cpp, Windows)
struct UsioConfig {
    bool enabled = false;
    std::string dll = "bnusio.dll"; // absolute, or relative to the game folder
    int threshold = 2000;           // analog value (0-65535) a drum sensor must reach to count as a hit
    // per sensor (P1 left kat, left don, right don, right kat, then P2); empty = `threshold` for all
    std::vector<int> thresholds;
    // after a hit that drum ignores its sensors this long: the cabinet's one and two 120 fps frames
    double don_lock_ms = 8.33;
    double kat_lock_ms = 16.67;
    int poll_us = 1000; // between reads: under 1000 keeps a core busy; 0 = again at once
};

struct AudioConfig {
    int device_type = 0;
    std::string device; // Output device name (empty = system default)
    int sample_rate = 44100;
    int buffer_size = 128;
    std::vector<int> asio_channel;
    bool operator==(const AudioConfig&) const = default;
};

struct VolumeConfig {
    float global = 1.0f;
    float sound = 1.0f;
    float music = 0.8f;
    float voice = 1.0f;
    float hitsound = 1.0f;
    float attract_mode = 1.0f;
    bool operator==(const VolumeConfig&) const = default;
};

struct VideoConfig {
    bool fullscreen = false;
    bool borderless = false;
    int target_fps = -1;
    bool vsync = false;
    std::string renderer = "auto";
    bool zdon_texture_compression = true; // Z-DON: skin textures as BC7 (texture_bc7.h)
    // Z-DON (Windows, raylib): borderless is a window one pixel taller than the monitor, which keeps DWM composing
    bool zdon_composited_fullscreen = false;
    bool zdon_fps_auto_applied = false; // Z-DON (Windows): target_fps went back to -1 once (config.cpp)
    bool song_videos = true;
};

struct Config {
    GeneralConfig general;
    LimitsConfig limits;
    CardReaderConfig card_reader;
    NetworkConfig network;
    PathsConfig paths;
    KeysConfig keys;
    DrumBindings keys_1p;
    DrumBindings keys_2p;
    DrumBindings gamepad_1p;
    DrumBindings gamepad_2p;
    MidiConfig midi;
    UsioConfig usio;
    AudioConfig audio;
    VolumeConfig volume;
    VideoConfig video;
};

std::string getKeyString(int key_code);

std::vector<int> parseIntArray(const toml::array& arr);

Config get_config();

// Z-DON: the first of the system's preferred languages the game has (en, ja, zh, ko; any Chinese is zh),
// else ja
std::string detect_system_language();

// Z-DON: the settings screen's language choice into the config ("auto": detect it now)
void apply_language_choice(Config& config);

// Z-DON: true while the config in memory differs from the player's on purpose (a recording, zdon_record.h):
// save_config writes nothing
inline bool zdon_config_read_only = false;

void save_config(const Config& config);

// Writes a default config.toml (or dev-config.toml) when none exists yet, so
// the game ships without a bundled config and generates one on first boot.
void ensure_config_file(const Config& config);
