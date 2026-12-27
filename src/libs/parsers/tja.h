#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <span>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;

struct Modifiers {
    bool auto_play = false;
    int speed = 10;
    bool display = false;
    bool inverse = false;
    int random = 0;
    uint32_t seed = 0;
    int subdiff = 0;
    bool skip = false;
    // Z-DON constant speed (song option): every note moves at equal_speed_bpm (the song's #BPM), straight left,
    // whatever #BPMCHANGE / #SCROLL / #BMSCROLL / #HBSCROLL say
    bool equal_speed = false;
    double equal_speed_bpm = 0.0;
    // Z-DON hidden / sudden (song option): 0 off, 1-3 hidden 25 / 50 / 75 % of the lane, 4-6 sudden 25 / 50 / 75 %
    int zdon_fade = 0;
    bool zdon_ghost = false; // Z-DON: the player's best play's score at the same moment, shown as +/- (game.cpp)
    // Z-DON sudden death (song option): 0 off, 1 the play ends on the first 不可, 2 on the first 可 or 不可
    int zdon_sudden_death = 0;
    // Z-DON flashlight (song option): only the lane near the judge circle shows, closing in at 100 and 200 combo
    bool zdon_flashlight = false;
    // Z-DON voice (song option, the arcade's): off = the combo call-outs show without their voice
    bool zdon_voice = true;
    bool no_kusudama = false;
    bool zdon_subdiff_yono = false; // Z-DON recording: upstream's earlier simplification (zdon_subdiff_yono.cpp)
    // 2P: kusudamas only stay where both charts have one (llround(hit_ms)); the rest become balloons
    std::optional<std::map<long long, int>> shared_kusudamas;
};

enum class NoteType : int {
    BARLINE = 0,
    DON = 1,
    KAT = 2,
    DON_L = 3,
    KAT_L = 4,
    ROLL_HEAD = 5,
    ROLL_HEAD_L = 6,
    BALLOON_HEAD = 7,
    TAIL = 8,
    KUSUDAMA = 9
};

enum class ScrollType : int {
    NMSCROLL = 0,
    BMSCROLL = 1,
    HBSCROLL = 2
};

// TJAPlayer3-Extended camera commands
enum class CamProp : int {
    H_OFFSET,
    V_OFFSET,
    ZOOM,
    ROTATION,
    H_SCALE,
    V_SCALE,
    RESET,
    BORDER_COLOR
};
enum class EaseDir : int {
    IN_,
    OUT_,
    IN_OUT
};
enum class EaseCalc : int {
    CUBIC,
    QUARTIC,
    QUINTIC,
    SINUSOIDAL,
    EXPONENTIAL,
    CIRCULAR,
    LINEAR
};

struct CameraEvent {
    CamProp prop = CamProp::RESET;
    double from = 0.0;  // ease start; BORDER_COLOR: r
    double to = 0.0;    // value to set / ease end; BORDER_COLOR: g
    double extra = 0.0; // BORDER_COLOR: b
    bool ease = false;
    EaseDir dir = EaseDir::IN_;
    EaseCalc calc = EaseCalc::LINEAR;
};

struct TimelineObject {
    double start_time = 0.0;
    double end_time = 0.0; // was left uninitialized by events without a duration (e.g. GOGOSTART)

    std::optional<double> bpm;
    std::optional<std::string> branch_params;
    std::optional<double> branch_decide_ms; // Z-DON: #BRANCHSTART: four beats before the branch's head
    std::optional<bool> gogo_time;
    std::optional<bool> section_reset;
    std::optional<bool> level_hold; // Z-DON: #LEVELHOLD

    std::optional<double> judge_pos_x;
    std::optional<double> judge_pos_y;
    std::optional<double> delta_x;
    std::optional<double> delta_y;
    int seq = 0;

    std::optional<std::string> lyric;
    std::optional<CameraEvent> cam; // eased events run start_time -> end_time
};

class Note {
public:
    NoteType type{NoteType::BARLINE};
    double hit_ms{0.0f};
    double load_ms{0.0f};
    double unload_ms{0.0f};
    double bpm{0.0f};
    double scroll_x{0.0f};
    double scroll_y{0.0f};
    std::optional<double> sudden_appear_ms;
    std::optional<double> sudden_moving_ms;
    bool display{true};
    bool bar_start{false};        // BARLINE: first of its bar; commands inside a bar add more
    bool bar_head_balloon{false}; // Z-DON: its bar begins with a balloon (pick_hit_target; mark_bar_head_balloons)
    int index{0};
    int moji{0};
    bool is_branch_start{false};
    bool partner{false};
    // Drumroll specific
    std::optional<int> color;
    float roll_intensity = 0.0f;
    // Balloon specific
    std::optional<int> count;
    std::optional<bool> popped;

    Note() = default;

    bool operator<(const Note& other) const { return hit_ms < other.hit_ms; }
    bool operator<=(const Note& other) const { return hit_ms <= other.hit_ms; }
    bool operator>(const Note& other) const { return hit_ms > other.hit_ms; }
    bool operator>=(const Note& other) const { return hit_ms >= other.hit_ms; }
    bool operator==(const Note& other) const { return hit_ms == other.hit_ms && index == other.index; }

    size_t hash() const {
        size_t h = 0;
        auto combine = [&](size_t v) { h ^= v + 0x9e3779b9 + (h << 6) + (h >> 2); };
        combine(std::hash<double>{}(bpm));
        combine(std::hash<double>{}(hit_ms));
        combine(std::hash<double>{}(scroll_x));
        combine(std::hash<double>{}(scroll_y));
        combine(std::hash<int>{}(static_cast<int>(type)));
        return h;
    }
};

namespace std {
    template<>
    struct hash<Note> {
        size_t operator()(const Note& note) const { return note.hash(); }
    };
} // namespace std

struct TempoPoint {
    double ms;
    double beat;
    double bpm; // 0 while a #DELAY holds the beat still
};

// Chart time to beat count, for #BMSCROLL / #HBSCROLL where notes scroll by beat
struct TempoMap {
    std::vector<TempoPoint> points;
    // Tempo before the first point (the BPM: header), so notes come on screen before the chart
    // starts at that tempo even when the chart opens with a near-zero #BPMCHANGE; 0 = the first
    // point's tempo
    double lead_bpm = 0.0;

    double beat_at(double ms) const {
        if (points.empty()) {
            return 0.0;
        }
        auto it = std::ranges::upper_bound(points, ms, {}, &TempoPoint::ms);
        if (it == points.begin()) {
            return points.front().beat + (ms - points.front().ms) * lead() / 60000.0;
        }
        const TempoPoint& p = *std::prev(it);
        return p.beat + (ms - p.ms) * p.bpm / 60000.0;
    }

    // First and last chart time at which the beat count is within [lo, hi]. A negative BPM runs
    // the beat count back, so a chart can pass the same beat many times; like Taiko-san Jiro, a
    // note is drawn on every pass until it is hit.
    std::pair<double, double> ms_within(double lo, double hi) const {
        constexpr double inf = std::numeric_limits<double>::infinity();
        double first = inf, last = -inf;
        // One linear stretch of the beat count: through (ms, beat) at bpm, over [from, to]
        auto stretch = [&](double ms, double beat, double bpm, double from, double to) {
            double enter, leave;
            if (bpm == 0.0) {
                if (beat < lo || beat > hi) {
                    return;
                }
                enter = from;
                leave = to;
            } else {
                double a = ms + (lo - beat) * 60000.0 / bpm;
                double b = ms + (hi - beat) * 60000.0 / bpm;
                enter = std::max(std::min(a, b), from);
                leave = std::min(std::max(a, b), to);
                if (enter > leave) {
                    return;
                }
            }
            first = std::min(first, enter);
            last = std::max(last, leave);
        };
        if (points.empty()) {
            return {first, last};
        }
        stretch(points.front().ms, points.front().beat, lead(), -inf, points.front().ms);
        for (size_t i = 0; i < points.size(); i++) {
            const TempoPoint& p = points[i];
            stretch(p.ms, p.beat, p.bpm, p.ms, i + 1 < points.size() ? points[i + 1].ms : inf);
        }
        return {first, last};
    }

private:
    double lead() const { return lead_bpm != 0.0 ? lead_bpm : points.front().bpm; }
};

struct NoteList {
    std::deque<Note> notes;
    std::deque<TimelineObject> timeline;
    ScrollType scroll_type = ScrollType::NMSCROLL;
    TempoMap tempo_map;

    NoteList& operator+=(const NoteList& other) {
        notes.insert(notes.end(), other.notes.begin(), other.notes.end());

        timeline.insert(timeline.end(), other.timeline.begin(), other.timeline.end());
        return *this;
    }
};

struct CourseData {
    double level = 0;
    std::vector<int> balloon;
    // BALLOONNOR/EXP/MAS: balloons along each branch's route; empty: BALLOON is used
    std::array<std::vector<int>, 3> branch_balloon;
    std::vector<int> scoreinit;
    double scorediff = 0;
    bool is_branching = false;
    bool papamama = false;
    bool is_nameless = false; // osu, a single fumen file: stored as course 0, judged as Oni
};

// Z-DON: the TJA header COMPAT: (OpenTaiko's names) - whose timing rules the chart was written for. NONE (no header)
// and OOS keep the parser's own behaviour.
enum class TjaCompat : uint8_t {
    NONE,
    OOS,
    JIRO1,
    JIRO2,
    TMG,
    TJAP3
};

struct TJAMetadata {
    std::map<std::string, std::string> title = {{"en", ""}};
    std::map<std::string, std::string> subtitle = {{"en", ""}};
    std::string audio_tagged_title; // en title before -Old/New Audio- is stripped; same-hash variants differ only here
    bool subtitle_full_display = false;
    std::string genre;
    fs::path wave;
    double demostart = 0.0f;
    double offset = 0.0f;
    double bpm = 120.0f;
    fs::path bgmovie;
    double movieoffset = 0.0f;
    fs::path preimage;
    std::string scene_preset;
    TjaCompat compat = TjaCompat::NONE; // Z-DON
    std::map<int, CourseData> course_data;
};

struct TJAEXData {
    bool new_audio = false;
    bool old_audio = false;
    bool limited_time = false;
};

struct ParserState {
    double time_signature = 4.0f / 4.0f;
    double bpm = 120.0f;
    double scroll_x_modifier = 1.0f;
    double scroll_y_modifier = 0.0f;
    ScrollType scroll_type = ScrollType::NMSCROLL;
    bool barline_display = true;
    std::deque<Note>* curr_note_list = nullptr;
    std::deque<TimelineObject>* curr_timeline = nullptr;
    double index = 0;
    std::vector<int> balloons;
    size_t balloon_cursor = 0;
    double balloon_index = 0;
    size_t branch_balloon_cursor = 0;
    bool balloons_in_file_order = false;            // BALLOON lists #N's, #E's and #M's balloons one after another
    std::array<std::vector<int>, 3> route_balloons; // normal, expert, master
    std::array<size_t, 3> route_cursor{};
    int branch = -1; // 0 #N, 1 #E, 2 #M; -1 outside the branches
    bool barline_added = false;
    double sudden_appear = 0.0f;
    double sudden_moving = 0.0f;
    double judge_pos_x = 0.0f;
    double judge_pos_y = 0.0f;
    bool is_branching = false;
    bool is_section_start = false;
    bool doron = false;                          // #ENABLEDORON: notes created while set are invisible
    std::map<CamProp, TimelineObject*> open_cam; // eased camera events awaiting their *END
    double start_branch_ms = 0.0f;
    double start_branch_bpm = 120.0f;
    double start_branch_time_sig = 4.0f / 4.0f;
    double start_branch_x_scroll = 1.0f;
    double start_branch_y_scroll = 0.0f;
    bool start_branch_barline = false;
    double start_branch_judge_pos_x = 0.0;
    double start_branch_judge_pos_y = 0.0;
    double branch_balloon_index = 0;
    std::optional<Note> section_bar;
    bool dropped_note = false; // an unsupported note letter was left out since the last note
    // Z-DON COMPAT:jiro1: TaikoJiro 1 truncates the time since the last tempo change to whole ms at a change and at
    // the end of a measure that had one
    double compat_last_bpm_ms = 0.0;
    double start_branch_compat_last_bpm_ms = 0.0;
    bool compat_bpm_changed = false;
    std::array<bool, 256> warned_note{}; // note characters already warned about
};

enum class Interval {
    UNKNOWN = 0,
    QUARTER = 1,
    EIGHTH = 2,
    TWELFTH = 3,
    SIXTEENTH = 4,
    TWENTYFOURTH = 6,
    THIRTYSECOND = 8
};

class TJAParser {
public:
    static const std::map<int, std::string> DIFFS;

    TJAParser() = default;

    TJAParser(std::filesystem::path path, int start_delay = 0, int player_num = 0);
    static TJAParser from_text(std::string_view text, int start_delay = 0, int player_num = 0);

    std::filesystem::path file_path;
    TJAMetadata metadata;
    TJAEXData ex_data;
    bool scroll_disabled = false;
    // Width of the default note field in base (unscaled) pixels, for #JPOSSCROLL distances given
    // as a fraction of it (TaikoManyGimmicks). Set by the game screen before charts are parsed.
    static inline double jpos_field_width = 0.0;

    void get_metadata();
    std::string get_difficulty_name() {
        auto it = DIFFS.find(last_diff);
        return it != DIFFS.end() ? it->second : "";
    }

    using CommandHandler = std::function<void(const std::string&, ParserState&)>;

    std::tuple<NoteList, std::deque<NoteList>, std::deque<NoteList>, std::deque<NoteList>> notes_to_position(int diff);
    std::string get_song_hash();
    std::string get_diff_hash(int difficulty);

private:
    double start_ms;
    double current_ms;
    int last_diff = -1;
    NoteList master_notes;
    int player_num;
    std::string encoding;
    std::vector<std::string> data;
    std::deque<NoteList> branch_m;
    std::deque<NoteList> branch_e;
    std::deque<NoteList> branch_n;
    bool warned_nextsong = false;

    void parse(const std::vector<std::string>& lines);

    static std::string to_lower(const std::string& str);
    static std::string split_after_colon(const std::string& str);
    static void replace_all(std::string& str, const std::string& from, const std::string& to);
    static std::string trim(const std::string& str);
    static std::vector<int> parse_balloon_data(const std::string& data);

    // the bars of a course as views of `data` (and of string literals)
    // The lines of the chart this player plays in a course: #START at start - 1, #END at end
    struct ChartRange {
        int start = -1;
        int end = -1;
        ScrollType scroll_type = ScrollType::NMSCROLL;
    };
    ChartRange find_chart(int diff);
    std::vector<std::vector<std::string_view>> data_to_notes(int diff);

    void add_tempo_point(double bpm);

    std::map<std::string, CommandHandler> build_command_registry();
    void register_extended_commands(std::map<std::string, CommandHandler>& registry);
    std::vector<std::pair<std::string, CommandHandler>> cached_cmds;
    // cached_cmds indices by the command's second character (every command is '#' + a letter...), in
    // cached_cmds order: a line can only start with the commands of its own bucket. 256 buckets, made with
    // cached_cmds (a parser that never reads notes, as the song select's, stays without them: 6 KB inline)
    std::vector<std::vector<unsigned short>> cmd_buckets;
    // handlers capture `this`, so a copied or moved parser must not reuse the original's
    const TJAParser* cached_cmds_owner = nullptr;

    void handle_MEASURE(const std::string& value, ParserState& state);
    void handle_SCROLL(const std::string& value, ParserState& state);
    void handle_BPMCHANGE(const std::string& value, ParserState& state);
    void handle_GOGOSTART(const std::string& value, ParserState& state);
    void handle_GOGOEND(const std::string& value, ParserState& state);
    void handle_DELAY(const std::string& value, ParserState& state);
    void handle_BARLINEOFF(const std::string& value, ParserState& state);
    void handle_BARLINEON(const std::string& value, ParserState& state);
    void handle_BRANCHSTART(const std::string& value, ParserState& state);
    void handle_BRANCHEND(const std::string& value, ParserState& state);
    void handle_N(const std::string& value, ParserState& state);
    void handle_E(const std::string& value, ParserState& state);
    void handle_M(const std::string& value, ParserState& state);
    void handle_SECTION(const std::string& value, ParserState& state);
    void handle_NMSCROLL(const std::string& value, ParserState& state);
    void handle_BMSCROLL(const std::string& value, ParserState& state);
    void handle_HBSCROLL(const std::string& value, ParserState& state);
    void handle_SUDDEN(const std::string& value, ParserState& state);
    void handle_JPOSSCROLL(const std::string& part, ParserState& state);
    void handle_LYRIC(const std::string& value, ParserState& state);

    Note add_bar(ParserState& state);
    Note add_note(char item, ParserState& state);
};

double get_ms_per_measure(double bpm_val, double time_sig);
int calculate_base_score(const NoteList& notes);
// the same over a sequence of notes that are not in one list
int calculate_base_score(std::span<const Note* const> notes);
// MD5 over the note hashes, for parsers whose notes come from a single list
std::string hash_notes(const std::deque<Note>& notes);

Interval get_note_interval_type(double interval_ms, double bpm, double time_sig = 4.0);
std::vector<std::pair<int, int>> find_streams(const std::deque<Note>& modded_notes, Interval interval_type);
void modifier_moji(NoteList& notes);
void modifier_speed(NoteList& notes, float value);
void modifier_display(NoteList& notes);
void modifier_inverse(NoteList& notes);
void modifier_random(NoteList& notes, int value, uint32_t seed);
void modifier_difficulty(NoteList& notes, int level);
void zdon_modifier_difficulty_yono(NoteList& notes, int level);
void apply_modifiers(NoteList& notes, const Modifiers& modifiers);
