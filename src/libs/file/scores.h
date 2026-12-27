#pragma once
#include <array>
#include <cassert>
#include <chrono>
#include <mutex>
#include <set>
#include <sqlite3.h>
#include <unordered_map>

#include "../gfx/color_utils.h"
#include "../global_data.h"
#include "../jobs.h"
#include "../parsers/tja.h"

inline int64_t unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

struct PlayerData {
    std::string player_id;
    std::string username;
    std::string title;
    int title_bg = 0;
    int player_board = 3; // song-select board colour, 0-4 (kantan..ura)
    int don_medals = 0;
    int medals_max = 10000;
    int dan = -1; // -1 = no 段位, matches the column default
    bool gold = false;
    bool rainbow = false;
    bool modifier_auto = false;
    int modifier_speed = 10; // 1.0x, in tenths
    bool modifier_display = false;
    bool modifier_inverse = false;
    int modifier_random = 0;
    bool modifier_skip = false;
    bool modifier_equal_speed = false; // Z-DON: in zdon_player_options (key "equal_speed"), not a players column
    int modifier_zdon_fade = 0;        // Z-DON: zdon_player_options "fade" (Modifiers::zdon_fade)
    bool modifier_ghost = false;       // Z-DON: zdon_player_options "ghost"
    int modifier_sudden_death = 0;     // Z-DON: zdon_player_options "sudden_death" (Modifiers::zdon_sudden_death)
    bool modifier_flashlight = false;  // Z-DON: zdon_player_options "flashlight"
    bool modifier_voice = true;        // Z-DON: the combo call-outs' voice, zdon_player_options "voice_off" (inverted)
    int neiro_index = 0;
    Color chara_color_1 = Color{0x68, 0xBF, 0xC0, 0xFF};
    Color chara_color_2 = Color{0xF9, 0x47, 0x28, 0xFF};
    Color chara_color_3 = Color{0xF9, 0xF0, 0xE1, 0xFF};
    int chara_head_index = 0;
    int chara_body_index = 0;
    int chara_cos_index = 0;
    bool chara_is_costume = true;
    int chara_paint_index = 0;
    int chara_face_index = 0;
    int chara_acce_index = 0;
};

// A course exam's best result: the course-wide value and, for per-song exams, each song's.
// -1 = nothing recorded yet.
struct DanExamBest {
    std::string type;
    int value = -1;
    int song[3] = {-1, -1, -1};
};

struct DanRecord {
    int dan_index = -1;
    int rank = 0;
    int score = 0;
    int arrival = 0;
    std::vector<DanExamBest> exam_bests; // by exam index, from the newest attempt
};

inline Rank rank_for_score(int score) {
    if (score >= 1000000) {
        return Rank::_RAINBOW;
    }
    if (score >= 950000) {
        return Rank::_PURPLE;
    }
    if (score >= 900000) {
        return Rank::_PINK;
    }
    if (score >= 800000) {
        return Rank::_GOLD;
    }
    if (score >= 700000) {
        return Rank::_SILVER;
    }
    if (score >= 600000) {
        return Rank::_BRONZE;
    }
    if (score >= 500000) {
        return Rank::_WHITE;
    }
    return Rank::_NONE; // the arcade gives nothing below half
}

// Z-DON: one stored play (recent_plays)
struct PlayRecord {
    int score = 0;
    int crown = 0;
    int good = 0;
    int ok = 0;
    int bad = 0;
    int64_t played_at = 0;
};

struct Score {
    Crown crown;
    Rank rank;
    int score;
    int good;
    int ok;
    int bad;
    int drumroll;
    int max_combo;
};

// What the loading screen needs from a chart file, cached in song_cache so unchanged files
// are not parsed again at the next start (see LoadingScreen::load_song_hashes).
struct SongCacheEntry {
    int64_t mtime = 0;
    int64_t size = 0;
    // FILETIME of the last write as the directory listing gave it; 0 = not recorded (rows written by
    // an older build or upstream, which leave the column out): those are checked against mtime once
    int64_t ft_write = 0;
    std::array<std::string, 5> hashes;
    std::string title;
    std::string subtitle;
    std::vector<std::pair<std::string, std::string>> titles;
    std::vector<std::pair<std::string, std::string>> subtitles;
    std::array<int, 5> levels = {-1, -1, -1, -1, -1};
};

// Bump when get_diff_hash / the parsers produce different hashes or metadata for the same file,
// so every chart is parsed again.
constexpr int SONG_CACHE_VERSION = 5; // 3: Shift-JIS charts read as UTF-8; 4: Z-DON TITLEZH_TW over TITLEZH;
                                      // 5: upstream's title keeps -Old/New Audio-

struct RecordCounts {
    std::array<int, 7> ranks{};  // Rank::_WHITE.._RAINBOW
    std::array<int, 3> crowns{}; // cumulative: a DFC also counts as FC and clear
};

struct RemoteScore;
struct RemoteDan;

// Z-DON: a dan course song's note count (DanNavigator::song_note_count) for one version of its chart
// file (the song_cache mtime and size of the session that counted it)
struct DanNoteCount {
    int64_t mtime = 0;
    int64_t size = 0;
    int notes = 0;
};

class ScoresManager {
public:
    // Z-DON: the writes made while it lives are one commit: each commit waits for the disk. A savepoint, not BEGIN,
    // nests in a transaction another thread may have open on this connection.
    class Batch {
    public:
        // later: the commit (about 13 ms) is made on a worker, for a save while the picture moves
        explicit Batch(ScoresManager& manager, bool later = false)
            : db(manager.db_fsd), commit_job(later ? &manager.commit_job : nullptr) {
            sqlite3_exec(db, "SAVEPOINT zdon_batch;", nullptr, nullptr, nullptr);
        }
        ~Batch();
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;

        // Ends a savepoint. One whose commit failed would stay open and swallow every later write of the session:
        // after the busy timeout and a second try it is given up instead.
        static void release(sqlite3* db, const char* sql);

    private:
        sqlite3* db;
        jobs::Handle* commit_job;
    };

private:
    sqlite3* db_fsd;
    jobs::Handle commit_job; // Z-DON: the last commit made on a worker (Batch)
    sqlite3_stmt* add_song_stmt = nullptr;
    sqlite3_stmt* store_song_cache_stmt = nullptr; // with the song_cache table made once
    sqlite3_stmt* remove_song_cache_stmt = nullptr;
    std::mutex box_record_mutex; // the song select's threads read and write box records
    sqlite3_stmt* get_box_record_stmt = nullptr;
    sqlite3_stmt* store_box_record_stmt = nullptr;
    std::mutex song_meta_mutex;
    std::unordered_map<std::string, SongCacheEntry> song_meta;
    mutable std::mutex maps_mutex;
    std::map<std::pair<std::string, std::string>, int> outfit_cache; // Z-DON: get_outfit, read every frame
    std::unordered_map<fs::path, std::array<std::string, 5>> path_to_hashes;
    std::unordered_map<std::string, fs::path> single_hash_to_path;
    std::unordered_map<std::string, fs::path> diff_hash_to_path;
    std::map<std::tuple<std::string, int, std::string>, Score> score_cache;
    std::map<std::pair<std::string, std::string>, int> play_count_cache; // (diff hash, player_id) -> plays
    void load_score_cache();
    // guest seats (is_guest_id): player data lives here for the credit, scores.db is never touched
    std::unordered_map<std::string, PlayerData> guest_data;
    std::set<std::string> guest_seen; // first_visit for guests: player_id + column

public:
    std::string player_1;
    std::string player_2;
    PlayerData player_1_data;
    PlayerData player_2_data;
    ScoresManager(const fs::path& db_path);
    ~ScoresManager();
    ScoresManager(const ScoresManager&) = delete;
    ScoresManager& operator=(const ScoresManager&) = delete;
    void py_taiko_import(const fs::path& old_db_path);
    void export_to_hiroba(const std::string& access_code, const std::string& player_id);

    int apply_remote_scores(const std::vector<RemoteScore>& scores, const std::string& player_id);
    void apply_remote_dans(const std::vector<RemoteDan>& dans, const std::string& player_id);
    std::optional<Score> get_score(const std::string& hash, int difficulty, const std::string& player_id);
    // Z-DON: the player's last `limit` plays of one chart, oldest first (every play is in `scores`)
    std::vector<PlayRecord> recent_plays(const std::string& hash, int difficulty, const std::string& player_id,
                                         int limit);
    // Z-DON 2D outfits (objects/entry/zdon_outfit_menu.h): a player's outfit per skin, -1 = never picked
    int get_outfit(const std::string& player_id, const std::string& skin);
    // Z-DON per-player options (table zdon_player_options): get / set an integer by key
    int get_zdon_option(const std::string& player_id, const std::string& key, int fallback = 0);
    void set_zdon_option(const std::string& player_id, const std::string& key, int value);
    // Z-DON record counts over the player's charts of difficulty >= min_difficulty (best per chart): [0..6] = ranks
    // white..rainbow, [7..9] = crowns clear / full combo / donder full combo
    std::array<int, 10> get_zdon_record_counts(const std::string& player_id, int min_difficulty);
    // Z-DON AI battle section crowns (table zdon_ai_sections): the best crown per section of a chart, 0 none ..
    // 3 donderful; set keeps the better of the stored and the new one
    std::vector<int> get_zdon_ai_section_crowns(const std::string& player_id, const std::string& hash, int difficulty);
    // the best AI battle play of a chart, per section (table zdon_ai_section_best): score, good, ok, bad,
    // drumroll; total is that play's score. set_ replaces the record when total beats it (returns true then)
    // Z-DON AI battle rank (Green ghost rank): the player's rank points and rank (0, 0 when none yet); a chart
    // and course's first win (add_ returns true only the first time)
    std::pair<int, int> get_zdon_ai_rank(const std::string& player_id);
    void set_zdon_ai_rank(const std::string& player_id, int points, int rank);
    bool add_zdon_ai_first_win(const std::string& player_id, const std::string& hash, int difficulty);
    std::vector<std::array<int, 5>> get_zdon_ai_section_best(const std::string& player_id, const std::string& hash,
                                                             int difficulty, int* total = nullptr);
    bool set_zdon_ai_section_best(const std::string& player_id, const std::string& hash, int difficulty, int total,
                                  const std::vector<std::array<int, 5>>& sections);
    void set_zdon_ai_section_crowns(const std::string& player_id, const std::string& hash, int difficulty,
                                    const std::vector<int>& crowns);
    // Z-DON PB pace (table zdon_ghost): the best play's score over the song, as (chart ms, score) points
    std::vector<std::pair<float, int>> get_zdon_ghost(const std::string& hash, int difficulty,
                                                      const std::string& player_id);
    void set_zdon_ghost(const std::string& hash, int difficulty, const std::string& player_id,
                        const std::vector<std::pair<float, int>>& points);
    void set_outfit(const std::string& player_id, const std::string& skin, int outfit);
    // Best-score ranks and crowns over every chart of player_id with difficulty >= min_difficulty.
    RecordCounts get_record_counts(const std::string& player_id, int min_difficulty, int max_difficulty = 4);
    // diff hash -> number of saved plays for player_id
    std::unordered_map<std::string, int> get_play_counts(const std::string& player_id);
    // out_score_id (optional) receives the new scores row id, or -1 if the insert failed.
    Score save_score(const std::string& hash, int difficulty, const std::string& player_id, Score score,
                     int64_t played_at, const std::string& modifiers_json, int64_t* out_score_id = nullptr);
    void add_path_binding(const fs::path& path, const std::array<std::string, 5>& hashes);
    std::array<std::string, 5> get_hashes(const fs::path& path);
    std::string get_single_hash(const fs::path& path);
    std::optional<fs::path> get_path_by_hash(const std::string& single_hash);
    std::optional<fs::path> get_path_by_diff_hash(const std::string& diff_hash);
    std::vector<std::string> diff_hashes();
    void add_song(const std::array<std::string, 5>& hash, const std::string& title, const std::string& subtitle);
    // Z-DON: the title and subtitle of the song one of whose charts has this hash (empty when unknown)
    std::pair<std::string, std::string> get_song_title(const std::string& diff_hash);
    // song_cache: path -> entry, current SONG_CACHE_VERSION only
    std::unordered_map<std::string, SongCacheEntry> load_song_cache();
    void store_song_cache(const std::string& path, const SongCacheEntry& entry);
    // fills in ft_write of rows that matched by mtime and size
    void set_song_cache_ft_write(const std::vector<std::pair<std::string, int64_t>>& rows);
    void remove_song_cache(const std::string& path);
    // the loading screen's scan result per chart (key: UTF-8 path), for Navigator::preload
    void set_song_meta(const std::string& path, const SongCacheEntry& entry);
    void set_song_meta(const std::string& path, SongCacheEntry&& entry);
    std::optional<SongCacheEntry> get_song_meta(const std::string& path);
    // Z-DON table zdon_dan_note_counts: (UTF-8 path, difficulty) -> count, current SONG_CACHE_VERSION only
    std::map<std::pair<std::string, int>, DanNoteCount> load_dan_note_counts();
    void store_dan_note_counts(const std::vector<std::pair<std::pair<std::string, int>, DanNoteCount>>& rows);
    // Z-DON table zdon_dan_outbox: dan results the server has not confirmed yet (NetworkClient::submit_dan)
    struct DanOutboxRow {
        int64_t id = 0;
        std::string params; // JSON object of strings
    };
    int64_t add_dan_outbox(const std::string& server, const std::string& params); // the row's id, 0 = not stored
    std::optional<DanOutboxRow> next_dan_outbox(const std::string& server, int64_t after_id);
    void remove_dan_outbox(int64_t id);
    // Z-DON table zdon_song_box_records: (UTF-8 path) -> SongParser::box_record. A record is only returned
    // for the version of the chart this session's loading screen saw (its get_song_meta mtime, size and
    // listing write time), else "" (and for a path the loading screen did not see).
    std::vector<std::string> get_song_box_records(const std::vector<std::string>& paths);
    // stored for the version get_song_meta has (a path without one is skipped)
    void store_song_box_records(const std::vector<std::pair<std::string, std::string>>& rows);
    // Best-of view over dan_scores for one course (course_id from dan_course_id).
    std::optional<DanRecord> get_dan_record(const std::string& player_id, const std::string& course_id);
    // Appends one attempt to dan_scores; each song links to its normal scores row (DanResultSong::score_id).
    void save_ai_section_wins(const std::string& hash, int difficulty, const std::string& player_id, int won,
                              int total);
    // exam_bests: the course's exam bests including this attempt (stored on its row)
    void save_dan_score(const std::string& player_id, const std::string& course_id, const DanResultData& rd,
                        int arrival, const std::vector<DanExamBest>& exam_bests = {});
    std::optional<PlayerData> get_player_data(const std::string& player_id);
    // Z-DON: rows written to scores.db since it was opened: while it stays the same, so does what a query returns
    // (guests are not in the database: guest_data)
    long long write_count() const;
    std::vector<std::string> get_player_ids();
    void save_player_data(const PlayerData& player);
    void clear_guests(); // credit over (title)
    void migrate_player_id(const std::string& old_id, const std::string& new_id);
    bool has_scores(const std::string& player_id);
    // true once per player and column (`practice_help_seen`, `reward_info_seen`, `ai_intro_seen`): the first call marks
    // it as seen
    bool first_visit(const std::string& player_id, const char* seen_column);
    bool begin_transaction();
    void rollback(); // no transaction open: nothing
    bool commit();
};

// Chart hash of one dan song (path binding, else parsed from the chart).
std::string dan_song_hash(const DanSongEntry& song);

// Identity of a dan course: sha256 over its songs' chart hashes + difficulties and its exams.
std::string dan_course_id(const std::vector<DanSongEntry>& songs, const std::vector<Exam>& exams);

extern ScoresManager* _scores_manager_ptr;
inline ScoresManager& get_scores_manager() {
    assert(_scores_manager_ptr && "scores_manager used before init_scores_manager()");
    return *_scores_manager_ptr;
}
#define scores_manager get_scores_manager()
void init_scores_manager(bool gen3);

inline Color chara_default_color_1(PlayerNum player_num) {
    return (player_num == PlayerNum::P1) ? Color{104, 191, 192, 255} : Color{249, 71, 40, 255};
}
inline Color chara_default_color_2(PlayerNum player_num) {
    return (player_num == PlayerNum::P1) ? Color{249, 71, 40, 255} : Color{104, 191, 192, 255};
}

inline Modifiers player_data_to_modifiers(const PlayerData& pd) {
    Modifiers m;
    m.auto_play = pd.modifier_auto;
    m.speed = pd.modifier_speed;
    m.display = pd.modifier_display;
    m.inverse = pd.modifier_inverse;
    m.random = pd.modifier_random;
    m.skip = pd.modifier_skip;
    m.equal_speed = pd.modifier_equal_speed;
    m.zdon_fade = pd.modifier_zdon_fade;
    m.zdon_ghost = pd.modifier_ghost;
    m.zdon_sudden_death = pd.modifier_sudden_death;
    m.zdon_flashlight = pd.modifier_flashlight;
    m.zdon_voice = pd.modifier_voice;
    return m;
}
