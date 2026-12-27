#include "tja.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <numbers>
#include <optional>
#include <ranges>
#include <spdlog/spdlog.h>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

#include "../../platform/platform.h"
#include "../encoding.h"
#include "../fixed_step.h"
#include "../gfx/sdl_compat.h"
#include "../gfx/text.h"
#include "../math/md5.h"
#include "../profiler.h"
#include "../zdon_lang.h"
#include "platform/platform_windows.h"

double get_ms_per_measure(double bpm_val, double time_sig) {
    if (bpm_val == 0) {
        return 0;
    }
    return 60000 * (time_sig * 4) / bpm_val;
}

namespace {
    bool is_digit(char c) {
        return c >= '0' && c <= '9';
    }
    // ends of [+-]?[0-9]*\.?[0-9]+ (sign_required: [+-][0-9]*\.?[0-9]+) from pos, in backtracking order
    void number_ends(std::string_view s, size_t pos, bool sign_required, std::vector<size_t>& out) {
        auto tail = [&](size_t r) { // [0-9]+, longest first
            size_t m = 0;
            while (r + m < s.size() && is_digit(s[r + m])) {
                m++;
            }
            for (size_t b = m; b >= 1; b--) {
                out.push_back(r + b);
            }
        };
        auto after_sign = [&](size_t p) {
            size_t k = 0;
            while (p + k < s.size() && is_digit(s[p + k])) {
                k++;
            }
            for (size_t a = k + 1; a-- > 0;) { // [0-9]*, longest first
                const size_t q = p + a;
                if (q < s.size() && s[q] == '.') { // \.?, with the dot first
                    tail(q + 1);
                }
                tail(q);
            }
        };
        const bool sign = pos < s.size() && (s[pos] == '+' || s[pos] == '-');
        if (sign) {
            after_sign(pos + 1);
        }
        if (!sign_required) {
            after_sign(pos);
        }
    }
    struct ComplexGroups {
        size_t g1b = 0, g1e = 0, g2b = 0, g2e = 0;
        bool g1 = false, g2 = false;
    };
    bool complex_match(std::string_view s, ComplexGroups& g) {
        auto tail_ok = [&](size_t q) { // j? and then the end
            return q == s.size() || (q + 1 == s.size() && s[q] == 'j');
        };
        std::vector<size_t> e1, e2;
        auto rest = [&](size_t p, ComplexGroups& out) {
            e2.clear();
            number_ends(s, p, true, e2);
            for (size_t e : e2) {
                if (tail_ok(e)) {
                    out.g2 = true;
                    out.g2b = p;
                    out.g2e = e;
                    return true;
                }
            }
            if (tail_ok(p)) {
                out.g2 = false;
                return true;
            }
            return false;
        };
        number_ends(s, 0, false, e1);
        for (size_t e : e1) {
            ComplexGroups t;
            if (rest(e, t)) {
                g = t;
                g.g1 = true;
                g.g1b = 0;
                g.g1e = e;
                return true;
            }
        }
        ComplexGroups t;
        if (rest(0, t)) {
            g = t;
            g.g1 = false;
            return true;
        }
        return false;
    }

    // part[n] goes on with a command name ("#N" in "#NEXTSONG")
    bool continues_name(std::string_view part, size_t n) {
        if (n >= part.size()) {
            return false;
        }
        const char c = part[n];
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
    }

    // OpenTaiko note letters that play as an existing note: the digit it plays as, else 0
    char extended_note(char c) {
        switch (c) {
        // A / B (big don / ka for two players) are not mapped here since merge 0ed42ec: add_note keeps them as
        // big notes with note.partner set (upstream's partner notes)
        case 'D': // fuse roll: a balloon that would explode if not popped; it takes a BALLOON count
            return '7';
        default:
            return 0;
        }
    }

    // The last note (not barline) of the list is a roll or balloon that an 8 ends
    bool ends_long_note(const std::deque<Note>& notes) {
        for (const auto& note : std::views::reverse(notes)) {
            if (note.type == NoteType::BARLINE) {
                continue;
            }
            return note.type == NoteType::ROLL_HEAD || note.type == NoteType::ROLL_HEAD_L ||
                   note.type == NoteType::BALLOON_HEAD || note.type == NoteType::KUSUDAMA;
        }
        return false;
    }

    // NAME: value inside a course's notes (EXAM4: after #NEXTSONG in dan charts): not note data
    bool is_header_line(std::string_view line) {
        if (line.empty() || !((line[0] >= 'A' && line[0] <= 'Z') || (line[0] >= 'a' && line[0] <= 'z'))) {
            return false;
        }
        for (char c : line) {
            if (c == ':') {
                return true;
            }
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || is_digit(c) || c == '_')) {
                return false;
            }
        }
        return false;
    }
} // namespace

// trim() of a part of a line without copying the part first
static std::string trim_view(std::string_view str) {
    auto start = std::ranges::find_if(str, [](unsigned char ch) { return !std::isspace(ch); });
    auto end =
        std::ranges::find_if(std::views::reverse(str), [](unsigned char ch) { return !std::isspace(ch); }).base();
    return (start < end) ? std::string(start, end) : std::string();
}

// notes_at(i) is the i-th note of the sequence that is scored, n its length
template<typename At>
static int base_score_of(size_t n, At notes_at) {
    int total_notes = 0;
    int balloon_count = 0;
    double drumroll_msec = 0.0f;

    for (size_t i = 0; i < n; i++) {
        const Note& note = notes_at(i);

        if (note.color.has_value()) { // is drumroll
            for (size_t j = i + 1; j < n; j++) {
                if (notes_at(j).type == NoteType::TAIL) {
                    drumroll_msec += notes_at(j).hit_ms - note.hit_ms;
                    break;
                }
            }
        } else if (note.count.has_value()) { // is balloon
            balloon_count += std::min(100, note.count.value());
        } else {
            if (note.type == NoteType::TAIL) {
                continue;
            }
            if (NoteType::DON <= note.type && note.type <= NoteType::KAT_L) {
                total_notes += 1;
            }
        }
    }

    if (total_notes == 0) {
        return 1000000;
    }

    double calculation =
        (1000000.0f - (balloon_count * 100.0f) - (16.920079999994086f * drumroll_msec / 1000.0f * 100.0f)) /
        total_notes / 10.0f;
    return static_cast<int>(std::ceil(calculation)) * 10;
}

int calculate_base_score(const NoteList& notes) {
    return base_score_of(notes.notes.size(), [&](size_t i) -> const Note& { return notes.notes[i]; });
}

int calculate_base_score(std::span<const Note* const> notes) {
    return base_score_of(notes.size(), [&](size_t i) -> const Note& { return *notes[i]; });
}

inline std::filesystem::path get_proper_path(const std::string& path, const std::string& encoding,
                                             const std::filesystem::path& base_path) {
#ifdef _WIN32
    return win32_path_from_encoded(path, encoding, base_path);
#else
    return base_path / path;
#endif
}

static std::vector<std::string> split_lines(std::string_view raw, size_t start) {
    std::vector<std::string> lines;
    for (size_t nl; (nl = raw.find('\n', start)) != std::string_view::npos; start = nl + 1) {
        lines.emplace_back(raw.substr(start, nl - start));
    }
    if (start < raw.size()) {
        lines.emplace_back(raw.substr(start));
    }
    return lines;
}

// The text after the BOM; an unpaired surrogate becomes U+FFFD
static std::string utf8_from_utf16(std::string_view raw, bool little_endian) {
    std::string out;
    out.reserve(raw.size());
    const auto unit = [&](size_t i) -> uint32_t {
        const auto a = static_cast<unsigned char>(raw[i]);
        const auto b = static_cast<unsigned char>(raw[i + 1]);
        return little_endian ? (b << 8 | a) : (a << 8 | b);
    };
    for (size_t i = 2; i + 1 < raw.size(); i += 2) {
        uint32_t cp = unit(i);
        if (cp >= 0xD800 && cp < 0xDC00 && i + 3 < raw.size() && (unit(i + 2) & 0xFC00) == 0xDC00) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (unit(i + 2) - 0xDC00);
            i += 2;
        } else if (cp >= 0xD800 && cp < 0xE000) {
            cp = 0xFFFD;
        }
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    return out;
}

// One open per chart: on Windows the open is most of the cost of reading a chart's metadata. The
// encoding comes from the BOM, lines are split like std::getline on '\n' (a UTF-8 BOM is skipped).
static std::vector<std::string> read_lines_once(const std::filesystem::path& path, std::string& encoding) {
    std::string raw;
    std::vector<unsigned char> bytes;
    const auto utf8_path = path.u8string();
    if (platform_read_file(reinterpret_cast<const char*>(utf8_path.c_str()), bytes)) {
        raw.assign(bytes.begin(), bytes.end());
    } else {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open()) {
            encoding = "";
            throw std::runtime_error("Could not open file: " + path.string());
        }
        file.seekg(0, std::ios::end);
        const std::streamoff size = file.tellg();
        file.seekg(0, std::ios::beg);
        raw.resize(size > 0 ? static_cast<size_t>(size) : 0);
        if (!raw.empty()) {
            file.read(raw.data(), static_cast<std::streamsize>(raw.size()));
        }
        raw.resize(static_cast<size_t>(file.gcount() > 0 ? file.gcount() : 0));
    }

    const auto byte = [&](size_t i) { return i < raw.size() ? static_cast<unsigned char>(raw[i]) : 0u; };
    if (byte(0) == 0xEF && byte(1) == 0xBB && byte(2) == 0xBF) {
        encoding = "utf-8-sig";
    } else if ((byte(0) == 0xFF && byte(1) == 0xFE) || (byte(0) == 0xFE && byte(1) == 0xFF)) {
        raw = utf8_from_utf16(raw, byte(0) == 0xFF); // Z-DON: it was only noticed, and the chart read as noise
        encoding = "utf-8";
    } else {
        // No BOM: UTF-8 or Shift-JIS. Shift-JIS is converted here, so titles and file names are
        // UTF-8 from here on either way (it used to stay Shift-JIS and showed as '?')
        encoding = "utf-8";
        if (!is_valid_utf8(raw)) {
            raw = utf8_from_utf8_or_sjis(raw);
        }
    }

    return split_lines(raw, (encoding == "utf-8-sig") ? 3 : 0);
}

TJAParser::TJAParser(std::filesystem::path path, int start_delay, int player_num)
    : file_path(std::move(path)), start_ms(static_cast<double>(start_delay)),
      current_ms(static_cast<double>(start_delay)), player_num(player_num) {
    PROFILE_SCOPE();
    parse(read_lines_once(file_path, encoding));
}

TJAParser TJAParser::from_text(std::string_view text, int start_delay, int player_num) {
    TJAParser parser;
    parser.start_ms = parser.current_ms = static_cast<double>(start_delay);
    parser.player_num = player_num;
    parser.encoding = "utf-8";
    parser.parse(split_lines(text, 0));
    return parser;
}

void TJAParser::parse(const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        std::string cleaned;
        size_t comment_pos = line.find("//");
        if (comment_pos == std::string::npos) {
            cleaned = line;
        } else if (comment_pos > 0) {
            std::string prefix = line.substr(0, comment_pos);
            auto non_space = std::ranges::find_if(prefix, [](unsigned char c) { return !std::isspace(c); });
            if (non_space != prefix.end()) {
                cleaned = std::move(prefix);
            }
        }

        size_t start = cleaned.find_first_not_of(" \t\r\n");
        if (start == std::string::npos) {
            continue;
        }
        size_t end = cleaned.find_last_not_of(" \t\r\n");
        data.push_back(cleaned.substr(start, end - start + 1));
    }

    try {
        get_metadata();
    } catch (const std::exception& e) {
        spdlog::error("Failed to parse TJA metadata: " + std::string(e.what()));
    }
}

void TJAParser::get_metadata() {
    struct NumericField {
        std::string_view keyword;
        double TJAMetadata::* member;
    };

    static constexpr NumericField numeric_fields[] = {
        {"BPM", &TJAMetadata::bpm},
        {"OFFSET", &TJAMetadata::offset},
        {"DEMOSTART", &TJAMetadata::demostart},
        {"MOVIEOFFSET", &TJAMetadata::movieoffset},
    };

    int current_diff = -1;
    // A course can hold one chart per STYLE (Single / Double), each with its own BALLOON,
    // SCOREINIT and SCOREDIFF. A chart uses the values in effect at its #START, where a STYLE
    // section starts again from the course's values before the first STYLE line (TJAPlayer3
    // drops the STYLE sections it does not play).
    struct StartValues {
        int diff;
        CourseData values;
    };
    std::map<size_t, StartValues> start_values;
    std::map<int, CourseData> style_base;
    // Z-DON: the rank of the tag each title / subtitle came from (zdon_lang.h: TITLEZH_TW over TITLEZH)
    std::map<std::string, int> title_rank, subtitle_rank;
    // the per-chart values of a course; level and is_branching stay the course's
    auto take_chart_values = [](CourseData& to, const CourseData& from) {
        to.balloon = from.balloon;
        to.branch_balloon = from.branch_balloon;
        to.scoreinit = from.scoreinit;
        to.scorediff = from.scorediff;
    };

    for (size_t i = 0; i < data.size(); i++) {
        const std::string& item = data[i];
        if (item.starts_with("#START") && current_diff != -1) {
            start_values[i] = {current_diff, metadata.course_data[current_diff]};
        }
        if (item.starts_with("#BRANCH") && current_diff != -1) {
            metadata.course_data[current_diff].is_branching = true;
        } else if (item.starts_with("#PAPAMAMA") && current_diff != -1) {
            metadata.course_data[current_diff].papamama = true;
        } else if (item[0] == '#' || std::isdigit(static_cast<unsigned char>(item[0]))) {
            continue;
        } else if (item.starts_with("SUBTITLE")) {
            std::string region_code = "en";
            int rank = 1;
            if (item.size() > 8 && item[8] != ':') {
                std::tie(region_code, rank) = zdon_lang_region(item.substr(8, item.find(':') - 8));
            }
            if (rank < subtitle_rank[region_code]) {
                continue; // Z-DON: a Traditional subtitle is already there
            }
            subtitle_rank[region_code] = rank;
            std::string value = split_after_colon(item);
            if (value.starts_with("++")) {
                metadata.subtitle_full_display = true;
                value = value.substr(2);
            } else if (value.starts_with("/ ")) {
                metadata.subtitle_full_display = true;
                value = value.substr(2);
            } else if (value.starts_with("--")) {
                metadata.subtitle_full_display = false;
                value = value.substr(2);
            }
            metadata.subtitle[region_code] = value;

            if (metadata.subtitle.contains("ja") && metadata.subtitle["ja"].contains("限定")) {
                ex_data.limited_time = true;
            }
        } else if (item.starts_with("TITLE")) {
            std::string region_code = "en";
            int rank = 1;
            if (item.size() > 5 && item[5] != ':') {
                std::tie(region_code, rank) = zdon_lang_region(item.substr(5, item.find(':') - 5));
            }
            if (rank < title_rank[region_code]) {
                continue; // Z-DON: a Traditional title is already there
            }
            title_rank[region_code] = rank;
            metadata.title[region_code] = split_after_colon(item);
        } else if (const auto field = std::ranges::find_if(
                       numeric_fields, [&](const NumericField& field) { return item.starts_with(field.keyword); });
                   field != std::end(numeric_fields)) {
            std::string data_str = split_after_colon(item);
            auto& value = metadata.*(field->member);
            if (data_str.empty()) {
                value = 0.0f;
            } else {
                try {
                    value = std::stof(data_str);
                } catch (const std::exception&) {
                    spdlog::warn("Invalid {} value '{}' in {}", field->keyword, data_str, file_path.string());
                    value = 0.0f;
                }
            }
        } else if (item.starts_with("WAVE")) {
            std::string data_str = trim(split_after_colon(item));

            fs::path wave_path = get_proper_path(data_str, encoding, file_path.parent_path());
            metadata.wave = wave_path;
        } else if (item.starts_with("BGMOVIE")) {
            std::string data_str = split_after_colon(item);
            if (data_str.empty()) {
                spdlog::warn("Invalid BGMOVIE value in TJA file: {}", file_path.string());
                metadata.bgmovie = std::filesystem::path();
            } else {
                metadata.bgmovie = get_proper_path(trim(data_str), encoding, file_path.parent_path());
            }
        } else if (item.starts_with("PREIMAGE")) {
            std::string data_str = split_after_colon(item);
            if (data_str.empty()) {
                metadata.preimage = std::filesystem::path();
            } else {
                metadata.preimage = get_proper_path(trim(data_str), encoding, file_path.parent_path());
            }
        } else if (item.starts_with("SCENEPRESET")) {
            metadata.scene_preset = split_after_colon(item);
        } else if (item.starts_with("COMPAT")) { // Z-DON: OpenTaiko's compatibility modes
            const std::string mode = to_lower(trim(split_after_colon(item)));
            static const std::pair<std::string_view, TjaCompat> modes[] = {{"oos", TjaCompat::OOS},
                                                                           {"jiro1", TjaCompat::JIRO1},
                                                                           {"jiro2", TjaCompat::JIRO2},
                                                                           {"tmg", TjaCompat::TMG},
                                                                           {"tjap3", TjaCompat::TJAP3}};
            const auto* found = std::ranges::find(modes, mode, &std::pair<std::string_view, TjaCompat>::first);
            if (found != std::end(modes)) {
                metadata.compat = found->second;
            } else {
                spdlog::warn("Unknown COMPAT '{}' in {}", mode, file_path.string());
            }
        } else if (item.starts_with("COURSE")) {
            std::string course = to_lower(trim(split_after_colon(item)));

            struct CourseAlias {
                std::string_view name;
                int difficulty;
            };

            static constexpr CourseAlias course_aliases[] = {
                {"0", 0}, {"easy", 0}, {"1", 1},   {"normal", 1}, {"2", 2},     {"hard", 2}, {"3", 3},   {"oni", 3},
                {"4", 4}, {"edit", 4}, {"ura", 4}, {"5", 5},      {"tower", 5}, {"6", 6},    {"dan", 6},
            };

            const auto alias = std::ranges::find(course_aliases, course, &CourseAlias::name);
            current_diff = alias != std::end(course_aliases) ? alias->difficulty : -1;

            if (current_diff == -1) {
                spdlog::warn("Unrecognized COURSE value '{}' in {}", course, file_path.string());
            }

            if (current_diff != -1) {
                metadata.course_data[current_diff] = CourseData();
                style_base.erase(current_diff);
            }
        } else if (current_diff != -1) {
            CourseData& course = metadata.course_data[current_diff];
            if (item.starts_with("LEVEL")) {
                std::string data_str = split_after_colon(item);
                if (data_str.empty()) {
                    metadata.course_data[current_diff].level = 0;
                } else {
                    try {
                        metadata.course_data[current_diff].level = static_cast<int>(std::stof(data_str));
                    } catch (const std::exception&) {
                        spdlog::warn("Invalid LEVEL value '{}' in {}", data_str, file_path.string());
                        metadata.course_data[current_diff].level = 0;
                    }
                }
            } else if (item.starts_with("STYLE")) {
                take_chart_values(course, style_base.try_emplace(current_diff, course).first->second);
            } else if (item.starts_with("BALLOON")) {
                // BALLOONNOR/EXP/MAS: each branch's own list; BALLOON: the list without branches
                struct BalloonRule {
                    std::string_view keyword;
                    int branch;
                    bool clear_without_colon;
                };

                static constexpr BalloonRule rules[] = {
                    {.keyword = "BALLOONNOR", .branch = 0, .clear_without_colon = false},
                    {.keyword = "BALLOONEXP", .branch = 1, .clear_without_colon = false},
                    {.keyword = "BALLOONMAS", .branch = 2, .clear_without_colon = false},
                    {.keyword = "BALLOON", .branch = -1, .clear_without_colon = true},
                };

                const auto rule = std::ranges::find_if(
                    rules, [&](const BalloonRule& rule) { return item.starts_with(rule.keyword); });

                auto& balloons = rule->branch < 0 ? course.balloon : course.branch_balloon[rule->branch];
                if (rule->clear_without_colon && !item.contains(':')) {
                    balloons.clear();
                    continue;
                }

                std::string balloon_data = split_after_colon(item);
                if (!balloon_data.empty()) {
                    try {
                        balloons = parse_balloon_data(balloon_data);
                    } catch (const std::exception& e) {
                        spdlog::warn("Invalid {} value '{}' in {}: {}", rule->keyword, balloon_data, file_path.string(),
                                     e.what());
                    }
                }
            } else if (item.starts_with("SCOREINIT")) {
                std::string score_init = split_after_colon(item);
                if (!score_init.empty()) {
                    try {
                        course.scoreinit = parse_balloon_data(score_init);
                    } catch (const std::exception& e) {
                        spdlog::warn("Failed to parse SCOREINIT: " + std::string(e.what()));
                        course.scoreinit = {0, 0};
                    }
                }
            } else if (item.starts_with("SCOREDIFF")) {
                std::string score_diff = split_after_colon(item);
                if (!score_diff.empty()) {
                    try {
                        course.scorediff = static_cast<int>(std::stof(score_diff));
                    } catch (const std::exception&) {
                        spdlog::warn("Invalid SCOREDIFF value '{}' in {}", score_diff, file_path.string());
                    }
                }
            }
        }
    }

    // The values of the chart this player plays, not of a later STYLE section or of header
    // lines between its notes
    for (auto& [diff, course] : metadata.course_data) {
        const int start = find_chart(diff).start;
        auto it = start > 0 ? start_values.find(static_cast<size_t>(start - 1)) : start_values.end();
        if (it != start_values.end() && it->second.diff == diff) {
            take_chart_values(course, it->second.values);
            course.level = it->second.values.level; // a course written twice: the block that is played
        }
        // Z-DON COMPAT:jiro1 / jiro2: BALLOON with BALLOONEXP / BALLOONMAS but no BALLOONNOR is TaikoJiro's common
        // list for every branch (TJAPlayer3 and OpenTaiko take BALLOON as the normal branch's, as without COMPAT)
        if ((metadata.compat == TjaCompat::JIRO1 || metadata.compat == TjaCompat::JIRO2) &&
            course.branch_balloon[0].empty() && !course.balloon.empty() &&
            (!course.branch_balloon[1].empty() || !course.branch_balloon[2].empty())) {
            for (auto& list : course.branch_balloon) {
                list.clear();
            }
        }
    }

    for (auto& [region_code, title] : metadata.title) {
        const bool audio_tagged = title.contains("-New Audio-") || title.contains("-新曲-") ||
                                  title.contains("-Old Audio-") || title.contains("-旧曲-");
        if (audio_tagged && region_code == "en") {
            metadata.audio_tagged_title = title;
        }
        if (title.contains("-New Audio-") || title.contains("-新曲-")) {
            replace_all(title, "-New Audio-", "");
            replace_all(title, "-新曲-", "");
            ex_data.new_audio = true;
        } else if (title.contains("-Old Audio-") || title.contains("-旧曲-")) {
            replace_all(title, "-Old Audio-", "");
            replace_all(title, "-旧曲-", "");
            ex_data.old_audio = true;
        } else if (title.contains("限定")) {
            ex_data.limited_time = true;
        }
    }

    // A custom chart may leave TITLE or SUBTITLE out; every reader indexes these maps.
    if (metadata.title.empty()) {
        metadata.title["en"] = file_path.stem().string();
    }
    if (metadata.subtitle.empty()) {
        metadata.subtitle["en"] = "";
    }
}

// every balloon and kusudama of a chart's bars, all branches (repeated 9s are one)
static size_t count_balloons(const auto& bars) {
    size_t count = 0;
    char last = 0;
    for (const auto& bar : bars) {
        for (const auto& part : bar) {
            if (!part.empty() && part[0] == '#') {
                if (part == "#N" || part == "#E" || part == "#M") {
                    last = 0;
                }
                continue;
            }
            for (char item : part) {
                if (const char mapped = extended_note(item); mapped != 0) {
                    item = mapped;
                }
                if ((item < '1' || item > '9') && item != 'A' && item != 'B') {
                    continue;
                }
                if (item == '7' || (item == '9' && last != '9')) {
                    count++;
                }
                last = item;
            }
        }
    }
    return count;
}

std::tuple<NoteList, std::deque<NoteList>, std::deque<NoteList>, std::deque<NoteList>>
TJAParser::notes_to_position(int diff) {
    PROFILE_SCOPE();
    if (!metadata.course_data.contains(diff)) {
        return std::make_tuple(NoteList(), std::deque<NoteList>(), std::deque<NoteList>(), std::deque<NoteList>());
    }
    last_diff = diff;
    current_ms = start_ms;
    master_notes = NoteList();
    branch_m = std::deque<NoteList>();
    branch_e = std::deque<NoteList>();
    branch_n = std::deque<NoteList>();
    if (cached_cmds.empty() || cached_cmds_owner != this) {
        cached_cmds_owner = this;
        auto cmds = build_command_registry();
        cached_cmds = std::vector<std::pair<std::string, CommandHandler>>(cmds.begin(), cmds.end());
        std::ranges::sort(cached_cmds,
                          [](const auto& a, const auto& b) { return a.first.length() > b.first.length(); });
        cmd_buckets.assign(256, {}); // rebuilt for a copied parser: drop the previous owner's indices
        for (size_t i = 0; i < cached_cmds.size(); i++) {
            const std::string& cmd = cached_cmds[i].first;
            if (cmd.size() < 2) { // never: they are all '#NAME'
                for (auto& bucket : cmd_buckets) {
                    bucket.push_back(static_cast<unsigned short>(i));
                }
            } else {
                cmd_buckets[static_cast<unsigned char>(cmd[1])].push_back(static_cast<unsigned short>(i));
            }
        }
    }
    auto notes = data_to_notes(diff);

    ParserState state;
    state.bpm = metadata.bpm;
    state.compat_last_bpm_ms = current_ms;
    state.balloons = metadata.course_data[diff].balloon;
    state.route_balloons = metadata.course_data[diff].branch_balloon;
    // The charts here write BALLOON in the order of the file: #N's balloons, then #E's, then #M's. A list too short
    // for that is read as one that each branch starts from the same place.
    state.balloons_in_file_order =
        metadata.compat != TjaCompat::JIRO1 && metadata.compat != TjaCompat::JIRO2 &&
        std::ranges::all_of(state.route_balloons, [](const auto& list) { return list.empty(); }) &&
        count_balloons(notes) <= state.balloons.size();
    state.curr_note_list = &master_notes.notes;
    state.curr_timeline = &master_notes.timeline;
    master_notes.tempo_map.points = {{current_ms, 0.0, metadata.bpm}};
    master_notes.tempo_map.lead_bpm = metadata.bpm;

    // Process each bar
    for (const auto& bar : notes) {
        // Calculate bar length (sum of non-command parts)
        int bar_length = 0;
        for (const auto& part : bar) {
            if (part.empty() || part[0] != '#') {
                bar_length += part.length();
            }
        }

        state.barline_added = false;

        // Process each part of the bar
        for (const auto& part : bar) {
            // Handle commands (lines starting with #)
            if (!part.empty() && part[0] == '#') {
                const auto& bucket = cmd_buckets[part.size() > 1 ? static_cast<unsigned char>(part[1]) : 0];
                for (unsigned short i : bucket) {
                    const auto& [cmd_prefix, handler] = cached_cmds[i];
                    // The whole name must match: #NEXTSONG / #NOTATIONOFF are not #N, #EXAM is not
                    // #E (a value may follow without a space, as in "#SCROLL0.5")
                    if (part.starts_with(cmd_prefix) && !continues_name(part, cmd_prefix.size())) {
                        std::string value = trim_view(std::string_view(part).substr(cmd_prefix.length()));
                        handler(value, state);
                        break;
                    }
                }
                continue;
            }

            // Add barline
            double ms_per_measure = get_ms_per_measure(state.bpm, state.time_signature);
            Note barline = add_bar(state);
            state.curr_note_list->push_back(barline);
            state.barline_added = true;
            state.index++;

            // Calculate time increment per note
            double increment;
            if (part.empty()) {
                current_ms += ms_per_measure;
                increment = 0.0f;
            } else {
                increment = (bar_length > 0) ? ms_per_measure / static_cast<double>(bar_length) : 0.0;
            }

            // Process each note character; every character takes its slot, whatever it is
            for (char item : part) {
                // OpenTaiko's letters: A/B (partner big notes) stay as they are for add_note, D (fuse roll) plays
                // as a balloon; C (mine) and E-I are left out like a 0
                const char mapped = extended_note(item);
                if (mapped != 0) {
                    item = mapped;
                } else if (item >= 'C' && item <= 'I') {
                    if (!state.warned_note[static_cast<unsigned char>(item)]) {
                        state.warned_note[static_cast<unsigned char>(item)] = true;
                        spdlog::warn("Unsupported note '{}' left out in {}", item, file_path.string());
                    }
                    state.dropped_note = true;
                    current_ms += increment;
                    continue;
                }
                // Skip empty notes (0) and non-digits
                // A / B reach add_note as themselves (upstream: partner notes, note.partner)
                const unsigned char byte = static_cast<unsigned char>(item);
                const bool digit =
                    (byte >= '1' && byte <= '9') || (byte >= 0x80 && std::isdigit(byte)) || item == 'A' || item == 'B';
                if (item == '0' || !digit) {
                    if (item != '0' && !state.warned_note[byte]) {
                        state.warned_note[byte] = true;
                        spdlog::warn("Unrecognized note '{}' in {}", item, file_path.string());
                    }
                    current_ms += increment;
                    continue;
                }

                // An 8 that would end a left-out note (an OpenTaiko roll) is left out with it
                if (item == '8' && state.dropped_note && !ends_long_note(*state.curr_note_list)) {
                    current_ms += increment;
                    continue;
                }
                state.dropped_note = false;

                // Repeated 9s are one kusudama, even with barlines between them
                if (item == '9') {
                    auto notes_back = std::views::reverse(*state.curr_note_list);
                    auto last_note = std::ranges::find_if(
                        notes_back, [](const Note& note) { return note.type != NoteType::BARLINE; });
                    if (last_note != notes_back.end() && last_note->type == NoteType::KUSUDAMA) {
                        current_ms += increment;
                        continue;
                    }
                }

                // A roll or balloon that starts before the last one's 8 ends it there (two 7s stay one balloon)
                if ((item == '5' || item == '6' || item == '7' || item == '9') &&
                    ends_long_note(*state.curr_note_list)) {
                    auto notes_back = std::views::reverse(*state.curr_note_list);
                    const auto last_note = std::ranges::find_if(
                        notes_back, [](const Note& note) { return note.type != NoteType::BARLINE; });
                    if (static_cast<int>(last_note->type) == item - '0' && item != '7') {
                        current_ms += increment; // 5555...8: one roll
                        continue;
                    }
                    if (item != '7' || last_note->type != NoteType::BALLOON_HEAD) {
                        state.curr_note_list->push_back(add_note('8', state));
                        state.index++;
                    }
                }

                // Create and add note
                Note note = add_note(item, state);
                current_ms += increment;
                state.curr_note_list->push_back(note);
                state.index++;
            }
            // Z-DON COMPAT:jiro1: a measure with a tempo change ends on a whole ms after that change
            if (metadata.compat == TjaCompat::JIRO1 && state.compat_bpm_changed) {
                current_ms = state.compat_last_bpm_ms + std::trunc(current_ms - state.compat_last_bpm_ms);
                state.compat_last_bpm_ms = current_ms;
                state.compat_bpm_changed = false;
            }
        }
    }
    master_notes.scroll_type = state.scroll_type;
    // Z-DON test hook: ZDON_CHART_DUMP=<file> appends every parsed note (route, type, hit ms, bpm, balloon count)
    if (const char* dump = std::getenv("ZDON_CHART_DUMP"); dump && *dump) {
        if (std::ofstream out(dump, std::ios::app); out) {
            out << std::format("# {} diff {} compat {}\n", file_path.filename().string(), diff,
                               static_cast<int>(metadata.compat));
            auto write = [&](const char* route, const NoteList& list) {
                for (const Note& n : list.notes) {
                    out << std::format("{} {} {:.4f} {:.3f} {}\n", route, static_cast<int>(n.type), n.hit_ms, n.bpm,
                                       n.count.value_or(-1));
                }
            };
            write("M", master_notes);
            for (const auto& [route, lists] : {std::pair{"N", &branch_n}, {"E", &branch_e}, {"X", &branch_m}}) {
                for (const NoteList& l : *lists) {
                    write(route, l);
                }
            }
        }
    }
    // the members only live while this runs (reset at the top): handed over, not copied
    return {std::move(master_notes), std::move(branch_m), std::move(branch_e), std::move(branch_n)};
}

std::string TJAParser::to_lower(const std::string& str) {
    std::string result = str;
    std::ranges::transform(result, result.begin(), [](unsigned char c) { return std::tolower(c); });
    return result;
}

std::string TJAParser::split_after_colon(const std::string& str) {
    size_t pos = str.find(':');
    if (pos == std::string::npos) {
        return "";
    }
    return str.substr(pos + 1);
}

void TJAParser::replace_all(std::string& str, const std::string& from, const std::string& to) {
    size_t pos = 0;
    while ((pos = str.find(from, pos)) != std::string::npos) {
        str.replace(pos, from.length(), to);
        pos += to.length();
    }
}

std::string TJAParser::trim(const std::string& str) {
    auto start = std::ranges::find_if(str, [](unsigned char ch) { return !std::isspace(ch); });
    auto end =
        std::ranges::find_if(std::views::reverse(str), [](unsigned char ch) { return !std::isspace(ch); }).base();
    return (start < end) ? std::string(start, end) : std::string();
}

std::vector<int> TJAParser::parse_balloon_data(const std::string& data) {
    std::vector<int> result;
    std::string cleaned = data;
    replace_all(cleaned, ".", ",");

    std::stringstream ss(cleaned);
    std::string token;

    while (std::getline(ss, token, ',')) {
        if (!token.empty()) {
            int parsed_token;
            try {
                parsed_token = std::stoi(token);
            } catch (const std::invalid_argument&) {
                throw std::invalid_argument("Invalid balloon data: " + token);
            } catch (const std::out_of_range&) {
                spdlog::error("Balloon data out of range: {}", token);
                parsed_token = std::numeric_limits<int>::max();
            }
            result.push_back(parsed_token);
        }
    }

    return result;
}

TJAParser::ChartRange TJAParser::find_chart(int diff) {
    std::string diff_name;
    auto it = DIFFS.find(diff);
    if (it != DIFFS.end()) {
        diff_name = to_lower(it->second);
    }

    int note_start = -1;
    int note_end = -1;
    int p1_start = -1;
    int p2_start = -1;
    bool target_found = false;
    ScrollType scroll_type = ScrollType::NMSCROLL;

    for (size_t i = 0; i < data.size(); i++) {
        const std::string& line = data[i];

        if (line.starts_with("COURSE:")) {
            // P1/P2 charts may follow the Single chart, so keep looking until the course ends
            if (target_found && note_start != -1) {
                break;
            }
            std::string course_value = to_lower(trim(line.substr(7)));

            bool is_digit = !course_value.empty() &&
                            std::ranges::all_of(course_value, [](unsigned char c) { return std::isdigit(c) != 0; });

            // get_metadata also accepts COURSE:Ura for the Edit course
            target_found = (is_digit && std::stoi(course_value) == diff) || course_value == diff_name ||
                           (course_value == "ura" && diff_name == "edit");
        } else if (target_found) {
            if (line == "#START" && note_start == -1) {
                note_start = i + 1;
            } else if (line == "#START P1" && p1_start == -1) {
                p1_start = i + 1;
            } else if (line == "#START P2" && p2_start == -1) {
                p2_start = i + 1;
            }
            // Like Taiko-san Jiro, the scroll mode only counts before #START
            bool started = note_start != -1 || p1_start != -1 || p2_start != -1;
            for (const auto& [tag, type] : {std::pair<const char*, ScrollType>{"#NMSCROLL", ScrollType::NMSCROLL},
                                            {"#BMSCROLL", ScrollType::BMSCROLL},
                                            {"#HBSCROLL", ScrollType::HBSCROLL}}) {
                if (line.contains(tag)) {
                    if (!started) {
                        scroll_type = type;
                    }
                    break;
                }
            }
        }
    }

    if (player_num == 1 && p1_start != -1) {
        note_start = p1_start;
    } else if (player_num == 2 && p2_start != -1) {
        note_start = p2_start;
    } else if (note_start == -1 && player_num == 0) {
        note_start = p1_start != -1 ? p1_start : p2_start;
    }

    // The chart ends at the first #END after its #START: a P1/P2 chart can come before the #START
    // whose #END stopped the search above
    if (note_start != -1) {
        note_end = -1;
        for (size_t i = note_start; i < data.size(); i++) {
            if (data[i] == "#END") {
                note_end = i;
                break;
            }
        }
    }

    if (note_start == -1 || note_end == -1) {
        return {};
    }
    return {note_start, note_end, scroll_type};
}

std::vector<std::vector<std::string_view>> TJAParser::data_to_notes(int diff) {
    const ChartRange range = find_chart(diff);
    if (range.start == -1 || range.end == -1) {
        return {};
    }
    const int note_start = range.start;
    const int note_end = range.end;
    const ScrollType scroll_type = range.scroll_type;

    std::vector<std::vector<std::string_view>> notes;
    std::vector<std::string_view> bar;

    if (scroll_type == ScrollType::NMSCROLL) {
        bar.emplace_back("#NMSCROLL");
    } else if (scroll_type == ScrollType::BMSCROLL) {
        bar.emplace_back("#BMSCROLL");
    } else if (scroll_type == ScrollType::HBSCROLL) {
        bar.emplace_back("#HBSCROLL");
    }

    for (int i = note_start; i < note_end; i++) {
        const std::string& line = data[i];

        if (line[0] == '#') {
            if (line.starts_with("#NMSCROLL") || line.starts_with("#BMSCROLL") || line.starts_with("#HBSCROLL")) {
                continue;
            }
            bar.push_back(line);
        } else if (is_header_line(line)) {
            continue;
        } else if (line == ",") {
            if (bar.empty() || std::ranges::all_of(bar, [](std::string_view item) { return item[0] == '#'; })) {
                bar.emplace_back("");
            }
            notes.push_back(std::move(bar));
            bar.clear();
        } else {
            if (!line.empty() && line.back() == ',') {
                bar.push_back(std::string_view(line).substr(0, line.length() - 1));
                notes.push_back(std::move(bar));
                bar.clear();
            } else {
                bar.push_back(line);
            }
        }
    }

    if (!bar.empty()) {
        notes.push_back(std::move(bar));
    }

    return notes;
}

#define REGISTER_HANDLER(name)                                                                                         \
    registry["#" #name] = [this](const std::string& v, ParserState& s) { handle_##name(v, s); };

std::map<std::string, TJAParser::CommandHandler> TJAParser::build_command_registry() {
    std::map<std::string, CommandHandler> registry;

    REGISTER_HANDLER(BPMCHANGE)
    REGISTER_HANDLER(MEASURE)
    REGISTER_HANDLER(SCROLL)
    REGISTER_HANDLER(GOGOSTART)
    REGISTER_HANDLER(GOGOEND)
    REGISTER_HANDLER(DELAY)
    REGISTER_HANDLER(BARLINEOFF)
    REGISTER_HANDLER(BARLINEON)
    REGISTER_HANDLER(BRANCHSTART)
    REGISTER_HANDLER(BRANCHEND)
    REGISTER_HANDLER(N)
    REGISTER_HANDLER(E)
    REGISTER_HANDLER(M)
    REGISTER_HANDLER(SECTION)
    REGISTER_HANDLER(NMSCROLL)
    REGISTER_HANDLER(BMSCROLL)
    REGISTER_HANDLER(HBSCROLL)
    REGISTER_HANDLER(SUDDEN)
    REGISTER_HANDLER(JPOSSCROLL)
    REGISTER_HANDLER(LYRIC)

    register_extended_commands(registry);
    return registry;
}

#undef REGISTER_HANDLER

// TJAPlayer3-Extended commands
void TJAParser::register_extended_commands(std::map<std::string, CommandHandler>& registry) {
    auto split = [](const std::string& v) {
        std::vector<std::string> out;
        std::istringstream iss(v);
        std::string tok;
        while (std::getline(iss, tok, ',')) {
            out.push_back(trim(tok));
        }
        return out;
    };
    auto push = [this](ParserState& s, CameraEvent ev) -> TimelineObject* {
        TimelineObject t = TimelineObject();
        t.start_time = t.end_time = this->current_ms;
        t.cam = ev;
        s.curr_timeline->push_back(t);
        return &s.curr_timeline->back(); // deque: stays valid across later push_back
    };
    auto num = [this](const std::string& cmd, const std::vector<std::string>& a, size_t n, std::vector<double>& out) {
        if (a.size() < n) {
            spdlog::warn("Malformed {} in {}", cmd, file_path.string());
            return false;
        }
        try {
            for (size_t i = 0; i < n; i++) {
                out.push_back(std::stod(a[i]));
            }
        } catch (const std::exception&) {
            spdlog::warn("Invalid {} values in {}", cmd, file_path.string());
            return false;
        }
        return true;
    };

    struct Prop {
        const char* name;
        CamProp prop;
    };
    for (auto [name, prop] : {Prop{"HOFFSET", CamProp::H_OFFSET},
                              {"VOFFSET", CamProp::V_OFFSET},
                              {"ZOOM", CamProp::ZOOM},
                              {"ROTATION", CamProp::ROTATION},
                              {"HSCALE", CamProp::H_SCALE},
                              {"VSCALE", CamProp::V_SCALE}}) {
        std::string cmd = std::string("#CAM") + name;
        registry[cmd] = [=](const std::string& v, ParserState& s) {
            std::vector<double> d;
            if (!num(cmd, split(v), 1, d)) {
                return;
            }
            CameraEvent ev;
            ev.prop = prop;
            ev.to = d[0];
            push(s, ev);
        };
        // HOFFSET/VOFFSET have no eased form upstream; they are #CAMHMOVE/#CAMVMOVE
        std::string base = prop == CamProp::H_OFFSET ? "#CAMHMOVE" : prop == CamProp::V_OFFSET ? "#CAMVMOVE" : cmd;
        registry[base + "START"] = [=](const std::string& v, ParserState& s) {
            auto a = split(v);
            std::vector<double> d;
            if (!num(base + "START", a, 2, d)) {
                return;
            }
            static const std::map<std::string, EaseDir> dirs = {
                {"IN", EaseDir::IN_}, {"OUT", EaseDir::OUT_}, {"IN_OUT", EaseDir::IN_OUT}};
            static const std::map<std::string, EaseCalc> calcs = {{"CUBIC", EaseCalc::CUBIC},
                                                                  {"QUARTIC", EaseCalc::QUARTIC},
                                                                  {"QUINTIC", EaseCalc::QUINTIC},
                                                                  {"SINUSOIDAL", EaseCalc::SINUSOIDAL},
                                                                  {"EXPONENTIAL", EaseCalc::EXPONENTIAL},
                                                                  {"CIRCULAR", EaseCalc::CIRCULAR},
                                                                  {"LINEAR", EaseCalc::LINEAR}};
            CameraEvent ev;
            ev.prop = prop;
            ev.from = d[0];
            ev.to = d[1];
            ev.ease = true;
            if (a.size() > 2 && dirs.contains(a[2])) {
                ev.dir = dirs.at(a[2]);
            }
            if (a.size() > 3 && calcs.contains(a[3])) {
                ev.calc = calcs.at(a[3]);
            }
            s.open_cam[prop] = push(s, ev);
        };
        registry[base + "END"] = [=, this](const std::string&, ParserState& s) {
            auto it = s.open_cam.find(prop);
            if (it == s.open_cam.end()) {
                return;
            }
            it->second->end_time = this->current_ms;
            s.open_cam.erase(it);
        };
    }
    registry["#CAMRESET"] = [=](const std::string&, ParserState& s) {
        CameraEvent ev;
        ev.prop = CamProp::RESET;
        push(s, ev);
    };
    registry["#BORDERCOLOR"] = [=](const std::string& v, ParserState& s) {
        std::vector<double> d;
        if (!num("#BORDERCOLOR", split(v), 3, d)) {
            return;
        }
        CameraEvent ev;
        ev.prop = CamProp::BORDER_COLOR;
        ev.from = d[0];
        ev.to = d[1];
        ev.extra = d[2];
        push(s, ev);
    };
    // Dan charts in one file (TJAPlayer3): each #NEXTSONG starts the next song with its own audio.
    // Not supported (dan play uses dan.json); the songs are read on as one chart. Every other
    // command that is not registered (#SENOTECHANGE, #DIRECTION, #BGAON, ...) is ignored.
    registry["#NEXTSONG"] = [this](const std::string&, ParserState&) {
        if (!warned_nextsong) {
            warned_nextsong = true;
            spdlog::warn("#NEXTSONG (dan course in one file) is not supported: {}", file_path.string());
        }
    };
    // Z-DON: the route being played stays for the rest of the song. Written inside #N/#E/#M it lands on that
    // route's timeline, so it only counts for a player on that route.
    registry["#LEVELHOLD"] = [this](const std::string&, ParserState& s) {
        TimelineObject hold;
        hold.start_time = this->current_ms;
        hold.level_hold = true;
        s.curr_timeline->push_back(hold);
    };
    registry["#ENABLEDORON"] = [](const std::string&, ParserState& s) { s.doron = true; };
    registry["#DISABLEDORON"] = [](const std::string&, ParserState& s) { s.doron = false; };
}

void TJAParser::handle_MEASURE(const std::string& value, ParserState& state) {
    size_t slash_pos = value.find('/');
    if (slash_pos != std::string::npos) {
        try {
            double num = std::stof(value.substr(0, slash_pos));
            double den = std::stof(value.substr(slash_pos + 1));
            // #BMSCROLL / #HBSCROLL charts pair a negative measure with a negative BPM (time
            // still moves forward while the beat count runs back), or use a zero-length measure
            // and space its notes with #DELAY
            bool beat_scroll = state.scroll_type != ScrollType::NMSCROLL;
            if (den != 0.0f && (num > 0.0f || beat_scroll)) {
                state.time_signature = num / den;
            } else {
                spdlog::warn("Ignoring degenerate #MEASURE {} in {}", value, file_path.string());
            }
        } catch (const std::exception&) {
            spdlog::warn("Invalid #MEASURE value '{}' in {}", value, file_path.string());
        }
    }
}

void TJAParser::handle_SCROLL(const std::string& value, ParserState& state) {
    if (state.scroll_type == ScrollType::BMSCROLL) {
        return;
    }
    if (scroll_disabled) {
        return;
    }

    if (value.empty()) {
        spdlog::warn("Empty #SCROLL value in {}", file_path.string());
        return;
    }

    // Polar form (TaikoManyGimmicks): #SCROLL <speed>, <rotation-lower>, <rotation-upper>, the
    // speed rotated rotation-upper/rotation-lower turns counterclockwise
    if (value.contains(',') && !value.contains('i')) {
        std::vector<double> parts;
        std::stringstream ss(value);
        std::string part;
        try {
            while (std::getline(ss, part, ',')) {
                parts.push_back(std::stod(trim(part)));
            }
        } catch (const std::exception&) {
            parts.clear();
        }
        if (parts.size() != 3 || parts[1] == 0.0) {
            spdlog::warn("Invalid polar #SCROLL value '{}' in {}", value, file_path.string());
            return;
        }
        double angle = 2.0 * std::numbers::pi * parts[2] / parts[1];
        state.scroll_x_modifier = parts[0] * std::cos(angle);
        state.scroll_y_modifier = parts[0] * std::sin(angle);
        return;
    }

    if (value.contains('i')) {
        std::string normalized = value;
        replace_all(normalized, ".i", "j");
        replace_all(normalized, "i", "j");
        replace_all(normalized, ",", "");

        // regex_match with ([+-]?[0-9]*\.?[0-9]+)?([+-][0-9]*\.?[0-9]+)?j? (complex_match: the same match)
        ComplexGroups match;

        if (complex_match(normalized, match)) {
            const std::string g1 = normalized.substr(match.g1b, match.g1e - match.g1b);
            const std::string g2 = normalized.substr(match.g2b, match.g2e - match.g2b);
            double real = 0.0f;
            double imag = 0.0f;
            try {
                if (g1.length() > 0 && g1.back() != 'j') {
                    real = std::stof(g1);
                }
                if (g2.length() > 0) {
                    imag = std::stof(g2);
                } else if (g1.length() > 0 && normalized.back() == 'j') {
                    imag = std::stof(g1);
                    real = 0.0f;
                }
            } catch (const std::exception&) {
                spdlog::warn("Invalid #SCROLL complex value '{}' in {}", value, file_path.string());
                return;
            }
            state.scroll_x_modifier = real;
            state.scroll_y_modifier = imag;
        } else {
            spdlog::warn("Malformed #SCROLL complex value '{}' in {}", value, file_path.string());
        }
    } else {
        try {
            state.scroll_x_modifier = std::stof(value);
            state.scroll_y_modifier = 0.0f;
        } catch (const std::exception&) {
            spdlog::warn("Invalid #SCROLL value '{}' in {}", value, file_path.string());
        }
    }
}

void TJAParser::handle_BPMCHANGE(const std::string& value, ParserState& state) {
    if (value.empty()) {
        spdlog::warn("Empty #BPMCHANGE value in {}", file_path.string());
        return;
    }
    double parsed_bpm;
    try {
        parsed_bpm = std::stof(value);
    } catch (const std::exception&) {
        spdlog::warn("Invalid #BPMCHANGE value '{}' in {}", value, file_path.string());
        return;
    }

    // Z-DON COMPAT:jiro1: TaikoJiro 1 truncates the time since the last tempo change to whole ms here
    // (https://note.com/lime_5137/n/n672c0a41495d, as OpenTaiko's CTja)
    if (metadata.compat == TjaCompat::JIRO1) {
        this->current_ms = state.compat_last_bpm_ms + std::trunc(this->current_ms - state.compat_last_bpm_ms);
        state.compat_last_bpm_ms = this->current_ms;
        state.compat_bpm_changed = true;
    }

    TimelineObject timeline_obj;
    timeline_obj.start_time = this->current_ms;
    timeline_obj.bpm = parsed_bpm;
    state.bpm = parsed_bpm;
    state.curr_timeline->push_back(timeline_obj);
    add_tempo_point(parsed_bpm);
}

// Branches rewind current_ms; their repeated tempo changes land before the last point and are
// skipped, so the beat map follows the first branch.
void TJAParser::add_tempo_point(double bpm) {
    auto& points = master_notes.tempo_map.points;
    if (current_ms < points.back().ms) {
        return;
    }
    if (current_ms == points.back().ms) {
        points.back().bpm = bpm;
        return;
    }
    points.push_back({current_ms, master_notes.tempo_map.beat_at(current_ms), bpm});
}

static void push_gogo(ParserState& state, double ms, bool on) {
    TimelineObject timeline_obj;
    timeline_obj.start_time = ms;
    timeline_obj.gogo_time = on;
    state.curr_timeline->push_back(timeline_obj);
}

void TJAParser::handle_GOGOSTART(const std::string& value, ParserState& state) {
    push_gogo(state, current_ms, true);
}

void TJAParser::handle_GOGOEND(const std::string& value, ParserState& state) {
    push_gogo(state, current_ms, false);
}

void TJAParser::handle_DELAY(const std::string& value, ParserState& state) {
    if (value.empty()) {
        spdlog::warn("Empty #DELAY value in {}", file_path.string());
        return;
    }
    double delay_ms;
    try {
        delay_ms = std::stof(value) * 1000;
    } catch (const std::exception&) {
        spdlog::warn("Invalid #DELAY value '{}' in {}", value, file_path.string());
        return;
    }
    if (metadata.compat == TjaCompat::JIRO1 || metadata.compat == TjaCompat::JIRO2) {
        delay_ms = std::trunc(delay_ms); // Z-DON COMPAT: TaikoJiro delays by whole ms
    }
    if (delay_ms > 0) {
        // The beat count stands still through a delay (seen with #BMSCROLL / #HBSCROLL)
        add_tempo_point(0.0);
        this->current_ms += delay_ms;
        add_tempo_point(state.bpm);
    } else {
        this->current_ms += delay_ms;
    }
}

void TJAParser::handle_BARLINEOFF(const std::string& value, ParserState& state) {
    state.barline_display = false;
}

void TJAParser::handle_BARLINEON(const std::string& value, ParserState& state) {
    state.barline_display = true;
}

void TJAParser::handle_BRANCHSTART(const std::string& value, ParserState& state) {
    state.start_branch_ms = this->current_ms;
    state.start_branch_compat_last_bpm_ms = state.compat_last_bpm_ms;
    state.start_branch_bpm = state.bpm;
    state.start_branch_time_sig = state.time_signature;
    state.start_branch_x_scroll = state.scroll_x_modifier;
    state.start_branch_y_scroll = state.scroll_y_modifier;
    state.start_branch_barline = state.barline_display;
    state.start_branch_judge_pos_x = state.judge_pos_x;
    state.start_branch_judge_pos_y = state.judge_pos_y;
    state.branch_balloon_index = state.balloon_index;
    state.branch_balloon_cursor = state.balloon_cursor;

    TimelineObject branch_obj;
    double two_measures = get_ms_per_measure(state.bpm, state.time_signature) * 2.0;
    if (state.section_bar.has_value()) {
        branch_obj.start_time = state.section_bar.value().hit_ms - two_measures;
        state.section_bar.reset();
    } else {
        branch_obj.start_time = this->current_ms - two_measures;
    }
    branch_obj.branch_params = value;
    branch_obj.branch_decide_ms = this->current_ms - 240000.0 / std::max(1.0, std::abs(static_cast<double>(state.bpm)));
    state.curr_timeline->push_back(branch_obj);

    for (auto* branch : {&branch_m, &branch_e, &branch_n}) {
        if (!branch->empty()) {
            branch->back().timeline.push_back(branch_obj);
        }
    }
}

void TJAParser::handle_BRANCHEND(const std::string& value, ParserState& state) {
    state.curr_note_list = &master_notes.notes;
    state.curr_timeline = &master_notes.timeline;
    state.is_branching = false;
    state.branch = -1;
}

void TJAParser::handle_LYRIC(const std::string& value, ParserState& state) {
    TimelineObject timeline_obj = TimelineObject();
    timeline_obj.start_time = this->current_ms;
    timeline_obj.lyric = value;
    state.curr_timeline->push_back(timeline_obj);
}

void TJAParser::handle_JPOSSCROLL(const std::string& part, ParserState& state) {
    std::istringstream iss(part);
    std::vector<std::string> parts;
    std::string token;

    while (iss >> token) {
        parts.push_back(token);
    }

    if (parts.size() < 3) {
        spdlog::warn("Malformed #JPOSSCROLL (expected 3 arguments) in {}", file_path.string());
        return;
    }
    double duration_ms;
    int direction;
    try {
        duration_ms = std::stof(parts[0]) * 1000;
        direction = std::stoi(parts[2]);
    } catch (const std::exception&) {
        spdlog::warn("Invalid #JPOSSCROLL values in {}", file_path.string());
        return;
    }
    std::string distance_str = parts[1];
    replace_all(distance_str, ",", "");

    // A component is pixels ("-94") or, as in TaikoManyGimmicks, a fraction of the default note
    // field width ("3/5"); the distance is one component or a complex "x+yi" / "x-yi" / "yi"
    auto component = [&](std::string c, double& out) -> bool {
        if (c.empty() || c == "+" || c == "-") {
            c += '1';
        }
        size_t slash = c.find('/');
        try {
            if (slash == std::string::npos) {
                out = std::stod(c);
            } else {
                double den = std::stod(c.substr(slash + 1));
                if (den == 0.0) {
                    return false;
                }
                out = std::stod(c.substr(0, slash)) / den * jpos_field_width;
            }
        } catch (const std::exception&) {
            return false;
        }
        return true;
    };

    double delta_x = 0.0;
    double delta_y = 0.0;
    bool valid;
    if (!distance_str.empty() && distance_str.back() == 'i') {
        std::string body = distance_str.substr(0, distance_str.size() - 1);
        size_t split = std::string::npos;
        for (size_t k = body.size(); k-- > 1;) {
            char prev = body[k - 1];
            if ((body[k] == '+' || body[k] == '-') && prev != 'e' && prev != 'E' && prev != '/') {
                split = k;
                break;
            }
        }
        if (split == std::string::npos) {
            valid = component(body.empty() ? "1" : body, delta_y);
        } else {
            valid = component(body.substr(0, split), delta_x) && component(body.substr(split), delta_y);
        }
    } else {
        valid = component(distance_str, delta_x);
    }
    if (!valid) {
        spdlog::warn("Invalid #JPOSSCROLL distance '{}' in {}", distance_str, file_path.string());
        return;
    }

    if (direction == 0) {
        delta_x = -delta_x;
        delta_y = -delta_y;
    }

    // Iterate in reverse through curr_timeline
    for (auto it = state.curr_timeline->rbegin(); it != state.curr_timeline->rend(); ++it) {
        TimelineObject& obj = *it;
        if (!obj.delta_x.has_value() || !obj.delta_y.has_value()) {
            continue;
        }
        if (obj.end_time > this->current_ms) {
            double available_time = this->current_ms - obj.start_time;
            double total_duration = obj.end_time - obj.start_time;
            double ratio = (total_duration > 0) ? std::min(1.0, available_time / total_duration) : 1.0;

            state.judge_pos_x -= obj.delta_x.value() * (1.0 - ratio);
            state.judge_pos_y -= obj.delta_y.value() * (1.0 - ratio);

            obj.delta_x.value() *= ratio;
            obj.delta_y.value() *= ratio;
            obj.end_time = this->current_ms;
            break;
        }
    }

    TimelineObject jpos_scroll;
    jpos_scroll.start_time = this->current_ms;
    jpos_scroll.end_time = this->current_ms + duration_ms;
    jpos_scroll.judge_pos_x = state.judge_pos_x;
    jpos_scroll.judge_pos_y = state.judge_pos_y;
    jpos_scroll.delta_x = delta_x;
    jpos_scroll.delta_y = delta_y;
    jpos_scroll.seq = static_cast<int>(state.curr_timeline->size());

    state.curr_timeline->push_back(jpos_scroll);

    state.judge_pos_x += delta_x;
    state.judge_pos_y += delta_y;
}

// Starts a branch variant: a new list that begins where the branch began
static void enter_branch(std::deque<NoteList>& branch, int route, ParserState& state, double& current_ms) {
    branch.emplace_back();
    state.curr_note_list = &branch.back().notes;
    state.curr_timeline = &branch.back().timeline;
    current_ms = state.start_branch_ms;
    state.compat_last_bpm_ms = state.start_branch_compat_last_bpm_ms;
    state.compat_bpm_changed = false;
    state.bpm = state.start_branch_bpm;
    state.time_signature = state.start_branch_time_sig;
    state.scroll_x_modifier = state.start_branch_x_scroll;
    state.scroll_y_modifier = state.start_branch_y_scroll;
    state.barline_display = state.start_branch_barline;
    state.judge_pos_x = state.start_branch_judge_pos_x;
    state.judge_pos_y = state.start_branch_judge_pos_y;
    state.balloon_index = state.branch_balloon_index;
    if (!state.balloons_in_file_order) {
        state.balloon_cursor = state.branch_balloon_cursor;
    }
    state.is_branching = true;
    state.branch = route;
}

void TJAParser::handle_N(const std::string& value, ParserState& state) {
    enter_branch(branch_n, 0, state, current_ms);
}

void TJAParser::handle_E(const std::string& value, ParserState& state) {
    enter_branch(branch_e, 1, state, current_ms);
}

void TJAParser::handle_M(const std::string& value, ParserState& state) {
    enter_branch(branch_m, 2, state, current_ms);
}

void TJAParser::handle_SECTION(const std::string& value, ParserState& state) {
    state.is_section_start = true;
    TimelineObject section;
    section.start_time = this->current_ms;
    section.section_reset = true;
    state.curr_timeline->push_back(section);
}

void TJAParser::handle_NMSCROLL(const std::string& value, ParserState& state) {
    state.scroll_type = ScrollType::NMSCROLL;
}

void TJAParser::handle_BMSCROLL(const std::string& value, ParserState& state) {
    state.scroll_type = ScrollType::BMSCROLL;
}

void TJAParser::handle_HBSCROLL(const std::string& value, ParserState& state) {
    state.scroll_type = ScrollType::HBSCROLL;
}

void TJAParser::handle_SUDDEN(const std::string& value, ParserState& state) {
    std::istringstream iss(value);
    std::vector<std::string> parts;
    std::string token;

    while (iss >> token) {
        parts.push_back(token);
    }

    if (parts.size() >= 2) {
        double appear_duration, moving_duration;
        try {
            appear_duration = std::stof(parts[0]);
            moving_duration = std::stof(parts[1]);
        } catch (const std::exception&) {
            spdlog::warn("Invalid #SUDDEN values in {}", file_path.string());
            return;
        }
        state.sudden_appear = appear_duration * 1000;
        state.sudden_moving = moving_duration * 1000;

        if (state.sudden_appear == 0) {
            state.sudden_appear = std::numeric_limits<float>::infinity();
        }
        if (state.sudden_moving == 0) {
            state.sudden_moving = std::numeric_limits<float>::infinity();
        }
    }
}

Note TJAParser::add_bar(ParserState& state) {
    Note bar_line = Note();

    bar_line.hit_ms = this->current_ms;
    bar_line.type = NoteType::BARLINE;
    bar_line.display = state.barline_display;
    bar_line.bar_start = !state.barline_added;
    bar_line.bpm = state.bpm;
    bar_line.index = state.index;
    bar_line.scroll_x = state.scroll_x_modifier;
    bar_line.scroll_y = state.scroll_y_modifier;

    if (state.barline_added) {
        bar_line.display = false;
    }

    if (state.is_branching) {
        bar_line.is_branch_start = true;
        state.is_branching = false;
    }

    if (state.is_section_start) {
        state.section_bar = bar_line;
        state.is_section_start = false;
    }

    return bar_line;
}

Note TJAParser::add_note(char item, ParserState& state) {
    Note note = Note();
    note.hit_ms = this->current_ms;
    note.display = !state.doron;
    note.partner = item == 'A' || item == 'B';
    note.type = item == 'A' ? NoteType::DON_L : item == 'B' ? NoteType::KAT_L : NoteType(item - '0');
    note.index = state.index;
    note.bpm = state.bpm;
    note.scroll_x = state.scroll_x_modifier;
    note.scroll_y = state.scroll_y_modifier;

    if (state.sudden_appear > 0 || state.sudden_moving > 0) {
        note.sudden_appear_ms = state.sudden_appear;
        note.sudden_moving_ms = state.sudden_moving;
    }

    if (note.type == NoteType::ROLL_HEAD || note.type == NoteType::ROLL_HEAD_L) {
        note.color = 255;
    } else if (note.type == NoteType::BALLOON_HEAD || note.type == NoteType::KUSUDAMA) {
        state.balloon_index++;
        // own route list if set, else BALLOON; a balloon outside the branches advances every route
        const size_t route = std::max(state.branch, 0);
        const auto& own = state.route_balloons[route];
        const size_t cursor = own.empty() ? state.balloon_cursor : state.route_cursor[route];
        const auto& list = own.empty() ? state.balloons : own;
        // left out of the list, or a 0 (it could never pop): 5 hits, as TJAPlayer3
        note.count = cursor < list.size() && list[cursor] > 0 ? list[cursor] : 5;
        if (state.branch == -1) {
            for (size_t& i : state.route_cursor) {
                i++;
            }
        } else {
            state.route_cursor[route]++;
        }
        state.balloon_cursor++;
    }

    return note;
}

const std::map<int, std::string> TJAParser::DIFFS = {{0, "easy"}, {1, "normal"}, {2, "hard"}, {3, "oni"},
                                                     {4, "edit"}, {5, "tower"},  {6, "dan"}};

void modifier_speed(NoteList& notes, float value) {
    for (auto& note : notes.notes) {
        note.scroll_x *= (value / 10.0f);
    }
}

void modifier_display(NoteList& notes) {
    for (auto& note : notes.notes) {
        if (note.type != NoteType::BARLINE) { // Z-DON: the arcade keeps the bar lines
            note.display = false;
        }
    }
}

// Swaps don and kat (small and big alike); every other type stays
static NoteType flip_don_kat(NoteType type) {
    switch (type) {
    case NoteType::DON:
        return NoteType::KAT;
    case NoteType::KAT:
        return NoteType::DON;
    case NoteType::DON_L:
        return NoteType::KAT_L;
    case NoteType::KAT_L:
        return NoteType::DON_L;
    default:
        return type;
    }
}

void modifier_inverse(NoteList& notes) {
    for (auto& note : notes.notes) {
        note.type = flip_don_kat(note.type);
    }
}

void modifier_random(NoteList& notes, int value, uint32_t seed) {
    // value: 1 == kimagure, 2 == detarame

    if (value == 0 || notes.notes.empty()) {
        return;
    }

    // the arcade's: each note on its own, 20% / 50%. The draw comes from the note's time and colour, so the same note
    // on another branch of the chart turns out the same
    const uint64_t chance = value == 1 ? 20 : 50;
    const uint64_t base = fixed_step::on() ? fixed_step::seed() : seed;
    for (Note& note : notes.notes) {
        uint64_t x =
            (base << 32) ^ (static_cast<uint64_t>(std::llround(note.hit_ms)) << 5) ^ static_cast<uint64_t>(note.type);
        x += 0x9E3779B97F4A7C15ULL; // splitmix64
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
        x ^= x >> 31;
        if (x % 100 < chance) {
            note.type = flip_don_kat(note.type);
        }
    }
}

void modifier_moji(NoteList& notes) {
    static const std::map<NoteType, int> se_notes = {
        {NoteType::DON, 0},          {NoteType::KAT, 3},       {NoteType::DON_L, 5},
        {NoteType::KAT_L, 6},        {NoteType::ROLL_HEAD, 7}, {NoteType::ROLL_HEAD_L, 8},
        {NoteType::BALLOON_HEAD, 9}, {NoteType::TAIL, 10},     {NoteType::KUSUDAMA, 11}};

    for (Note& note : notes.notes) {
        auto it = se_notes.find(note.type);
        if (it != se_notes.end()) {
            note.moji = it->second;
        }
    }

    std::vector<Interval> intervals = {Interval::EIGHTH, Interval::TWELFTH, Interval::SIXTEENTH, Interval::TWENTYFOURTH,
                                       Interval::THIRTYSECOND};

    for (const auto& interval : intervals) {
        auto streams = find_streams(notes.notes, interval);
        for (const auto& [start, length] : streams) {
            for (int i = start; i < start + length - 1; ++i) {
                if (notes.notes[i].type == NoteType::DON) {
                    notes.notes[i].moji = 1;
                } else if (notes.notes[i].type == NoteType::KAT) {
                    notes.notes[i].moji = 4;
                }
            }
            if (length == 3 && notes.notes[start + 0].type == NoteType::DON &&
                notes.notes[start + 1].type == NoteType::DON && notes.notes[start + 2].type == NoteType::DON) {
                notes.notes[start + 1].moji = 2;
            }
        }
    }
}

void apply_modifiers(NoteList& notes, const Modifiers& modifiers) {
    if (modifiers.display) {
        modifier_display(notes);
    }

    if (modifiers.inverse) {
        modifier_inverse(notes);
    }

    if (modifiers.random > 0) {
        modifier_random(notes, modifiers.random, modifiers.seed);
    }

    if (modifiers.zdon_subdiff_yono) {
        zdon_modifier_difficulty_yono(notes, modifiers.subdiff);
    } else {
        modifier_difficulty(notes, modifiers.subdiff);
    }

    for (Note& note : notes.notes) {
        if (note.type == NoteType::KUSUDAMA &&
            (modifiers.no_kusudama ||
             (modifiers.shared_kusudamas && !modifiers.shared_kusudamas->contains(std::llround(note.hit_ms))))) {
            note.type = NoteType::BALLOON_HEAD;
        }
    }

    if (modifiers.equal_speed && modifiers.equal_speed_bpm > 0) {
        // Z-DON constant speed: #BPMCHANGE / #SCROLL no longer change how fast a note comes, and a #BMSCROLL /
        // #HBSCROLL chart scrolls as a normal one (the timing does not change: hit_ms stays)
        notes.scroll_type = ScrollType::NMSCROLL;
        for (auto& note : notes.notes) {
            note.bpm = modifiers.equal_speed_bpm;
            note.scroll_x = 1.0;
            note.scroll_y = 0.0;
        }
    }

    modifier_speed(notes, modifiers.speed);

    modifier_moji(notes);
}

Interval get_note_interval_type(double interval_ms, double bpm, double time_sig) {
    if (bpm == 0) {
        return Interval::UNKNOWN;
    }

    double ms_per_measure = get_ms_per_measure(bpm, time_sig) / time_sig;
    double tolerance = 15.0; // ms tolerance for timing classification

    double eighth_note = ms_per_measure / 8.0;
    double sixteenth_note = ms_per_measure / 16.0;
    double twelfth_note = ms_per_measure / 12.0;
    double twentyfourth_note = ms_per_measure / 24.0;
    double thirtysecond_note = ms_per_measure / 32.0;
    double quarter_note = ms_per_measure / 4.0;

    if (std::abs(interval_ms - eighth_note) < tolerance) {
        return Interval::EIGHTH;
    }

    if (std::abs(interval_ms - sixteenth_note) < tolerance) {
        return Interval::SIXTEENTH;
    }

    if (std::abs(interval_ms - twelfth_note) < tolerance) {
        return Interval::TWELFTH;
    }

    if (std::abs(interval_ms - twentyfourth_note) < tolerance) {
        return Interval::TWENTYFOURTH;
    }

    if (std::abs(interval_ms - thirtysecond_note) < tolerance) {
        return Interval::THIRTYSECOND;
    }

    if (std::abs(interval_ms - quarter_note) < tolerance) {
        return Interval::QUARTER;
    }
    return Interval::UNKNOWN;
}

std::vector<std::pair<int, int>> find_streams(const std::deque<Note>& modded_notes, Interval interval_type) {
    std::vector<std::pair<int, int>> streams;
    size_t i = 0;

    if (modded_notes.size() < 2) {
        return streams;
    }

    auto is_roll_or_balloon = [](NoteType t) {
        return t == NoteType::ROLL_HEAD || t == NoteType::ROLL_HEAD_L || t == NoteType::BALLOON_HEAD ||
               t == NoteType::KUSUDAMA;
    };

    while (i < modded_notes.size() - 1) {
        if (is_roll_or_balloon(modded_notes[i].type)) {
            i++;
            continue;
        }

        int stream_start = i;
        int stream_length = 1;

        while (i < modded_notes.size() - 1) {
            if (is_roll_or_balloon(modded_notes[i + 1].type)) {
                break;
            }

            double interval = modded_notes[i + 1].hit_ms - modded_notes[i].hit_ms;
            Interval note_type = get_note_interval_type(interval, modded_notes[i].bpm);

            if (note_type == interval_type) {
                stream_length++;
                i++;
            } else {
                break;
            }
        }

        if (stream_length >= 2) {
            streams.emplace_back(stream_start, stream_length);
        }

        i++;
    }

    return streams;
}

// AI battle support levels. The notes are grouped by the gap to the next note (at
// most 8 notes a group); a level thins the groups of a gap or a shorter one and can turn a group into one colour.

namespace {
    // Each value is the notes per whole note, so a larger gap value is a shorter gap.
    enum class Gap : int {
        NONE = 0, // another gap, or after a roll
        WHOLE = 1,
        HALF = 2,
        THIRD = 3,
        QUARTER = 4,
        SIXTH = 6,
        EIGHTH = 8,
        TWELFTH = 12,
        SIXTEENTH = 16,
        TWENTYFOURTH = 24,
        THIRTYSECOND = 32,
        FORTYEIGHTH = 48,
    };

    constexpr std::array GAPS = {Gap::WHOLE,        Gap::HALF,         Gap::THIRD,      Gap::QUARTER,
                                 Gap::SIXTH,        Gap::EIGHTH,       Gap::TWELFTH,    Gap::SIXTEENTH,
                                 Gap::TWENTYFOURTH, Gap::THIRTYSECOND, Gap::FORTYEIGHTH};

    constexpr size_t MAX_GROUP_NOTES = 8;

    // Drop the off-beat notes of the groups of `from` or a shorter gap holding at least `min_notes`.
    struct ThinRule {
        Gap from = Gap::NONE;
        size_t min_notes = 0;
    };

    // One colour for the groups from `from` to `to` (or any shorter gap when NONE) holding at least `min_notes`.
    struct ColorRule {
        Gap from = Gap::NONE;
        Gap to = Gap::NONE;
        size_t min_notes = 0;
    };

    struct SupportLevel {
        int level;
        ThinRule thin;
        ThinRule thin_runs; // reaches longer gaps than `thin`, for runs only
        ColorRule color;
    };

    // The lowest level of a course is the simplest.
    constexpr std::array<SupportLevel, 9> SUPPORT_LEVELS = {{
        {2, {Gap::THIRD}, {}, {Gap::THIRD}},
        {3, {Gap::SIXTH}, {Gap::THIRD, 2}, {}},
        {4, {Gap::SIXTH}, {}, {Gap::SIXTH}},
        {6, {Gap::TWELFTH}, {Gap::SIXTH, 2}, {Gap::SIXTH}},
        {7, {Gap::TWELFTH}, {Gap::SIXTH, 4}, {}},
        {8, {Gap::TWELFTH}, {}, {}},
        {10, {Gap::TWELFTH}, {}, {Gap::TWELFTH}},
        {11, {Gap::TWENTYFOURTH}, {Gap::TWELFTH, 2}, {Gap::TWELFTH, Gap::SIXTEENTH}},
        {12, {Gap::TWENTYFOURTH}, {Gap::TWELFTH, 4}, {Gap::TWELFTH, Gap::SIXTEENTH, 3}},
    }};

    struct SupportGroup {
        Gap gap = Gap::NONE;
        std::vector<size_t> notes;
    };

    bool is_roll_or_balloon(const Note& note) {
        return note.type == NoteType::ROLL_HEAD || note.type == NoteType::ROLL_HEAD_L ||
               note.type == NoteType::BALLOON_HEAD || note.type == NoteType::KUSUDAMA;
    }

    double whole_ms(const Note& note) {
        return get_ms_per_measure(note.bpm, 1.0);
    }

    bool near_grid(double off_ms, double whole) {
        const double tolerance = whole / 64.0;
        return off_ms >= -tolerance && off_ms < tolerance;
    }

    Gap gap_between(double gap_ms, double whole) {
        for (const Gap gap : GAPS) {
            if (near_grid(whole / static_cast<int>(gap) - gap_ms, whole)) {
                return gap;
            }
        }
        return Gap::NONE;
    }

    // Each note's distance in ms from the start of its bar.
    std::vector<double> bar_positions(const std::deque<Note>& notes) {
        std::vector<double> positions;
        positions.reserve(notes.size());
        std::optional<double> bar_start;
        for (const Note& note : notes) {
            if (note.type == NoteType::BARLINE && (note.bar_start || !bar_start)) {
                bar_start = note.hit_ms;
            }
            positions.push_back(note.hit_ms - bar_start.value_or(note.hit_ms));
        }
        return positions;
    }

    // A note joins the group of the gap to the note after it; a roll or balloon ends the group.
    std::vector<SupportGroup> group_notes(const std::deque<Note>& notes) {
        std::vector<SupportGroup> groups;
        SupportGroup current;
        std::optional<size_t> prev;
        for (size_t i = 0; i < notes.size(); ++i) {
            if (notes[i].type == NoteType::BARLINE || notes[i].type == NoteType::TAIL) {
                continue;
            }
            if (prev) {
                const bool after_roll = is_roll_or_balloon(notes[*prev]);
                const Gap gap =
                    after_roll ? Gap::NONE : gap_between(notes[i].hit_ms - notes[*prev].hit_ms, whole_ms(notes[*prev]));
                if (gap != current.gap || current.notes.size() >= MAX_GROUP_NOTES) {
                    groups.push_back(std::move(current));
                    current = {gap, {}};
                }
                if (!after_roll) {
                    current.notes.push_back(*prev);
                }
            }
            prev = i;
        }
        groups.push_back(std::move(current));
        return groups;
    }

    // `pos` within its whole note (a TJA bar can be longer than 4/4); just under a whole note is the next one's start
    std::optional<int> grid_slot(double pos, double whole, int divisions) {
        for (int slot = 0; slot <= divisions; ++slot) {
            if (near_grid(slot * whole / divisions - pos, whole)) {
                return slot % divisions;
            }
        }
        return std::nullopt;
    }

    // `slot` is the group's first note on the gap's grid; `i` counts from that note.
    bool drops_note(Gap gap, int slot, int i, int count) {
        const int p = slot + i;
        if (std::has_single_bit(static_cast<unsigned>(gap))) {
            return p % 2 == 1 && i >= std::min(count / 2, 2); // a run keeps its opening notes
        }
        if (gap == Gap::SIXTH || gap == Gap::TWELFTH) {
            if (count >= 3) {
                return i > 0 && p % 3 == 1;
            }
            return (count == 1 || i > 0) && p % 3 != 0; // a pair keeps only its first note
        }
        return p % 3 != 0;
    }

    void thin_group(const std::deque<Note>& notes, const std::vector<double>& bar_pos, const SupportGroup& group,
                    const ThinRule& rule, std::vector<bool>& removed) {
        if (rule.from == Gap::NONE || group.gap < rule.from || group.notes.size() < rule.min_notes) {
            return;
        }
        const size_t first = group.notes.front();
        const double whole = whole_ms(notes[first]);
        // Half notes and longer, or a group off the grid, all go.
        std::optional<int> slot;
        if (group.gap >= Gap::QUARTER) {
            slot = grid_slot(std::fmod(bar_pos[first], whole), whole, static_cast<int>(group.gap));
        }
        const int count = static_cast<int>(group.notes.size());
        for (int i = 0; i < count; ++i) {
            if (!slot || drops_note(group.gap, *slot, i, count)) {
                removed[group.notes[i]] = true;
            }
        }
    }

    void make_single_color(std::deque<Note>& notes, const SupportGroup& group, const ColorRule& rule) {
        if (rule.from == Gap::NONE || group.gap < rule.from || (rule.to != Gap::NONE && group.gap > rule.to) ||
            group.notes.size() < rule.min_notes) {
            return;
        }
        int don_count = 0;
        int kat_count = 0;
        for (const size_t i : group.notes) {
            don_count += notes[i].type == NoteType::DON || notes[i].type == NoteType::DON_L;
            kat_count += notes[i].type == NoteType::KAT || notes[i].type == NoteType::KAT_L;
        }
        const bool don = don_count >= kat_count;
        for (const size_t i : group.notes) {
            if (notes[i].type == NoteType::DON || notes[i].type == NoteType::KAT) {
                notes[i].type = don ? NoteType::DON : NoteType::KAT;
            } else if (notes[i].type == NoteType::DON_L || notes[i].type == NoteType::KAT_L) {
                notes[i].type = don ? NoteType::DON_L : NoteType::KAT_L;
            }
        }
    }
} // namespace

void modifier_difficulty(NoteList& notes, int level) {
    const auto support = std::ranges::find(SUPPORT_LEVELS, level, &SupportLevel::level);
    if (support == SUPPORT_LEVELS.end()) {
        return;
    }
    std::deque<Note>& chart = notes.notes;
    const std::vector<double> bar_pos = bar_positions(chart);
    std::vector<bool> removed(chart.size(), false);
    for (const SupportGroup& group : group_notes(chart)) {
        thin_group(chart, bar_pos, group, support->thin, removed);
        thin_group(chart, bar_pos, group, support->thin_runs, removed);
        make_single_color(chart, group, support->color);
    }
    std::deque<Note> kept;
    for (size_t i = 0; i < chart.size(); ++i) {
        if (!removed[i]) {
            kept.push_back(std::move(chart[i]));
        }
    }
    chart = std::move(kept);
}

std::string hash_notes(const std::deque<Note>& notes) {
    std::vector<unsigned char> buffer;
    for (const Note& n : notes) {
        auto h = n.hash();
        const unsigned char* bytes = reinterpret_cast<const unsigned char*>(&h);
        buffer.insert(buffer.end(), bytes, bytes + sizeof(h));
    }
    return md5_hexdigest(buffer);
}

static void absorb_notes_into(std::vector<unsigned char>& buffer, const NoteList& note_list) {
    auto absorb = [&](const void* data, size_t size) {
        const unsigned char* bytes = static_cast<const unsigned char*>(data);
        buffer.insert(buffer.end(), bytes, bytes + size);
    };
    for (const Note& note : note_list.notes) {
        absorb(&note.bpm, sizeof(note.bpm));
        absorb(&note.hit_ms, sizeof(note.hit_ms));
        absorb(&note.scroll_x, sizeof(note.scroll_x));
        absorb(&note.scroll_y, sizeof(note.scroll_y));
        int t = static_cast<int>(note.type);
        absorb(&t, sizeof(t));
    }
}

static void absorb_all_into(std::vector<unsigned char>& buffer, const NoteList& notes,
                            const std::deque<NoteList>& branch_m, const std::deque<NoteList>& branch_e,
                            const std::deque<NoteList>& branch_n) {
    absorb_notes_into(buffer, notes);
    for (const auto* branches : {&branch_m, &branch_e, &branch_n}) {
        for (const NoteList& nl : *branches) {
            absorb_notes_into(buffer, nl);
        }
    }
}

std::string TJAParser::get_song_hash() {
    std::vector<unsigned char> buffer;
    for (const auto& [course, course_data] : metadata.course_data) {
        auto [notes, branch_m, branch_e, branch_n] = notes_to_position(course);
        absorb_all_into(buffer, notes, branch_m, branch_e, branch_n);
    }
    return md5_hexdigest(buffer);
}

std::string TJAParser::get_diff_hash(int difficulty) {
    auto [notes, branch_m, branch_e, branch_n] = notes_to_position(difficulty);
    auto total_notes = notes.notes.size();
    for (const NoteList& nl : branch_m) {
        total_notes += nl.notes.size();
    }
    for (const NoteList& nl : branch_e) {
        total_notes += nl.notes.size();
    }
    for (const NoteList& nl : branch_n) {
        total_notes += nl.notes.size();
    }

    if (total_notes == 0) {
        return "";
    }

    std::vector<unsigned char> buffer;
    buffer.reserve(total_notes * (4 * sizeof(double) + sizeof(int))); // what absorb_notes_into adds per note
    absorb_all_into(buffer, notes, branch_m, branch_e, branch_n);
    return md5_hexdigest(buffer);
}
