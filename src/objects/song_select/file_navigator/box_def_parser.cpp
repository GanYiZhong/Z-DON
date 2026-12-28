#include "box_def_parser.h"

#include <array>
#include <fstream>
#include <optional>
#include <sstream>
#include <string_view>

#include "../../../libs/encoding.h"
#include "../../../libs/zdon_lang.h"
#include "color_utils.h"

// Z-DON: a colour that is not one is skipped with a warning (it threw out of the song scan and closed the game)
static std::optional<Color> parse_box_color(const std::string& value, const fs::path& path) {
    try {
        return parse_hex_color(value);
    } catch (const std::invalid_argument&) {
        spdlog::warn("{}: '{}' is not a colour, ignored", (path / "box.def").string(), value);
        return std::nullopt;
    }
}

static std::vector<Color> parse_color_stops(const std::string& value, const fs::path& path) {
    std::vector<Color> stops;
    std::stringstream ss(value);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item.erase(0, item.find_first_not_of(" \t"));
        item.erase(item.find_last_not_of(" \t") + 1);
        if (const auto color = parse_box_color(item, path)) {
            stops.push_back(*color);
        }
    }
    return stops;
}

BoxDef parse_box_def_file(const fs::path& path, const std::string& language) {
    std::ifstream boxDef(path / "box.def");
    std::string line;
    BoxDef result;
    result.name = path.filename().string();
    result.genre_index = GenreIndex::DEFAULT;
    result.collection = "";
    bool title_localized = false;
    std::array<bool, 3> explanation_localized = {false, false, false};
    int title_rank = 0; // Z-DON: zdon_lang_tag_rank of the localized title / explanation lines taken
    std::array<int, 3> explanation_rank = {0, 0, 0};

    while (std::getline(boxDef, line)) {
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        line = utf8_from_utf8_or_sjis(line); // box.def files from older simulators are Shift-JIS
        line.erase(0, line.find_first_not_of(" \t\r\n"));
        line.erase(line.find_last_not_of(" \t\r\n") + 1);
        auto get_value = [&](const std::string& prefix) -> std::string { return line.substr(prefix.size()); };

        if (line.starts_with("#GENRE:")) {
            std::string genre = get_value("#GENRE:");
            result.genre_index = get_genre_index(genre);
            result.genre_label = genre;
        } else if (line.starts_with("#TITLE:")) {
            if (!title_localized) {
                result.name = get_value("#TITLE:");
            }
        } else if (line.starts_with("#TITLE")) {
            // Z-DON: the tag that fits the language best (zdon_lang.h: TITLEZH_TW over TITLEZH)
            if (const size_t colon = line.find(':'); colon != std::string::npos) {
                const int rank = zdon_lang_tag_rank(std::string_view(line).substr(6, colon - 6), language);
                if (rank > title_rank) {
                    result.name = language == "zh" && rank == 1 ? zdon_lang_traditional_genre(line.substr(colon + 1))
                                                                : line.substr(colon + 1);
                    title_rank = rank;
                    title_localized = true;
                }
            }
        } else if (line.starts_with("#COLLECTION:")) {
            std::string value = get_value("#COLLECTION:");
            if (value == "RECOMMENDED") {
                result.texture_index = TEXTURE_RECOMMENDED;
            } else if (value == "FAVORITE") {
                result.texture_index = TEXTURE_FAVORITE;
            }
            if (value == "COLLAB") {
                result.collab = true;
            } else {
                result.collection = value;
                result.genre_index = get_genre_index(value);
            }
        } else if (line.starts_with("#BOXCOLOR:")) {
            if (auto stops = parse_color_stops(get_value("#BOXCOLOR:"), path); !stops.empty()) {
                result.texture_index = TEXTURE_FLAT;
                result.box_color = std::move(stops);
            }
        } else if (line.starts_with("#BACKCOLOR:")) {
            if (auto stops = parse_color_stops(get_value("#BACKCOLOR:"), path); !stops.empty()) {
                result.texture_index = TEXTURE_FLAT;
                result.back_color = std::move(stops);
            }
        } else if (line.starts_with("#FORECOLOR:")) {
            if (const auto color = parse_box_color(get_value("#FORECOLOR:"), path)) {
                result.fore_color = *color;
            }
        } else if (line.starts_with("#BOXEXPLANATION")) {
            for (int n = 0; n < 3; n++) {
                std::string plain_prefix = "#BOXEXPLANATION" + std::to_string(n + 1) + ":";
                if (line.starts_with(plain_prefix) && !explanation_localized[n]) {
                    result.explanation[n] = get_value(plain_prefix);
                }
            }
            // Z-DON: #BOXEXPLANATION<tag><1-3>: the tag that fits the language best (zdon_lang.h)
            if (const size_t colon = line.find(':'); colon != std::string::npos && colon > 16) {
                const int n = line[colon - 1] - '1';
                const int rank = zdon_lang_tag_rank(std::string_view(line).substr(15, colon - 16), language);
                if (n >= 0 && n < 3 && rank > explanation_rank[n]) {
                    result.explanation[n] = line.substr(colon + 1);
                    explanation_rank[n] = rank;
                    explanation_localized[n] = true;
                }
            }
        }
    }
    return result;
}
