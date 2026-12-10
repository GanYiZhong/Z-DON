#include "zdon_song_hashes.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <string>
#include <vector>

#include "parsers/song_parser.h"

namespace fs = std::filesystem;

namespace {
    // argv is UTF-8 here (game_main takes it from the wide command line on Windows)
    fs::path path_of(const char* arg) {
        const std::string s(arg);
        return fs::path(std::u8string(s.begin(), s.end()));
    }

    std::string utf8(const fs::path& p) {
        const std::u8string s = p.generic_u8string();
        return {s.begin(), s.end()};
    }

    bool is_tja(const fs::path& p) {
        std::string ext = p.extension().string();
        std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return ext == ".tja";
    }
} // namespace

namespace zdon_song_hashes {

    int run(int argc, char* argv[]) {
        int at = -1;
        for (int i = 1; i < argc; i++) {
            if (std::string(argv[i]) == "--song-hashes") {
                at = i;
            }
        }
        if (at < 0) {
            return -1;
        }
        if (at + 2 >= argc) {
            std::fprintf(stderr, "usage: YataiDON --song-hashes <songs folder> <out.json>\n");
            return 2;
        }
        const fs::path root = path_of(argv[at + 1]);
        const fs::path out = path_of(argv[at + 2]);

        std::vector<fs::path> charts;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file(ec) && is_tja(it->path())) {
                charts.push_back(it->path());
            }
        }
        std::ranges::sort(charts);

        rapidjson::StringBuffer buf;
        rapidjson::Writer<rapidjson::StringBuffer> w(buf);
        w.StartObject();
        int failed = 0;
        for (const fs::path& chart : charts) {
            // the same hashes as LoadingScreen::load_song_hashes for a .tja
            std::array<std::string, 5> hashes;
            try {
                SongParser parser(chart);
                for (const auto& [course, course_data] : parser.metadata.course_data) {
                    if (course >= 0 && course < static_cast<int>(hashes.size())) {
                        hashes[course] = parser.get_diff_hash(course);
                    }
                }
            } catch (const std::exception& e) {
                std::fprintf(stderr, "%s: %s\n", utf8(chart).c_str(), e.what());
                failed++;
                continue;
            }
            const std::string rel = utf8(chart.lexically_relative(root));
            w.Key(rel.c_str(), static_cast<rapidjson::SizeType>(rel.size()));
            w.StartArray();
            for (const std::string& h : hashes) {
                w.String(h.c_str(), static_cast<rapidjson::SizeType>(h.size()));
            }
            w.EndArray();
        }
        w.EndObject();

        std::ofstream f(out, std::ios::binary | std::ios::trunc);
        f.write(buf.GetString(), static_cast<std::streamsize>(buf.GetSize()));
        if (!f) {
            std::fprintf(stderr, "could not write %s\n", utf8(out).c_str());
            return 1;
        }
        std::fprintf(stderr, "%zu charts hashed, %d failed\n", charts.size() - failed, failed);
        return 0;
    }

} // namespace zdon_song_hashes
