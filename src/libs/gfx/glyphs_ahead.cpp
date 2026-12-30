#include "glyphs_ahead.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <spdlog/spdlog.h>
#include <sstream>
#include <utility>

#include "../jobs.h"
#include "text.h"

namespace fs = std::filesystem;

namespace glyphs_ahead {
    namespace {
        constexpr size_t kMaxPerSize = 400;
        constexpr size_t kMaxGlyphs = 3000;
        constexpr size_t kAtOnce = 2; // the font's lock is held that long: the main thread may wait for it

        using Glyphs = std::map<std::pair<std::string, int>, std::vector<int>>; // (font, size) -> codepoints
        struct State {
            std::string skin;
            Glyphs glyphs;
            size_t count = 0;
            bool dirty = false;
        };
        State& state() {
            static auto* s = new State();
            return *s;
        }

        fs::path file_path(const std::string& skin) {
            return fs::path("cache") / "glyphs" / (skin + ".txt");
        }

        void add(State& s, const std::string& font, int size, int cp) {
            std::vector<int>& list = s.glyphs[{font, size}];
            if (s.count < kMaxGlyphs && list.size() < kMaxPerSize && std::ranges::find(list, cp) == list.end()) {
                list.push_back(cp);
                ++s.count;
                s.dirty = true;
            }
        }

        // a line: size, codepoints (hex), then the font's name
        void read(State& s) {
            std::ifstream in(file_path(s.skin));
            std::string line;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                const size_t tab = line.find('\t');
                const size_t tab2 = tab == std::string::npos ? tab : line.find('\t', tab + 1);
                if (tab2 == std::string::npos || tab2 + 1 >= line.size()) {
                    continue;
                }
                const int size = std::atoi(line.c_str());
                std::istringstream cps(line.substr(tab + 1, tab2 - tab - 1));
                int cp = 0;
                while (size > 0 && size <= 1000 && cps >> std::hex >> cp) {
                    if (cp > 0 && cp <= 0x10FFFF) {
                        add(s, line.substr(tab2 + 1), size, cp);
                    }
                }
            }
            s.dirty = false;
        }
    } // namespace

    void record(const std::string& font, int font_size, const std::vector<int>& codepoints) {
        State& s = state();
        if (font.empty() || s.skin.empty()) {
            return;
        }
        for (const int cp : codepoints) {
            add(s, font, font_size, cp);
        }
    }

    void start(const std::string& skin) {
        flush();
        State& s = state();
        s = State{};
        s.skin = skin;
        read(s);

        struct Work {
            std::shared_ptr<FontManager> font;
            uint64_t generation;
            int size;
            std::vector<int> cps;
        };
        std::vector<Work> work;
        for (const auto& [key, cps] : s.glyphs) {
            if (auto font = font_for_ahead(key.first)) {
                const uint64_t generation = font->cache_generation();
                work.push_back({std::move(font), generation, key.second, cps});
            }
        }
        if (work.empty()) {
            return;
        }
        jobs::submit(jobs::Priority::Background, [work = std::move(work)] {
            const auto begin = std::chrono::steady_clock::now();
            size_t n = 0;
            for (const Work& w : work) {
                for (size_t i = 0; i < w.cps.size(); i += kAtOnce) {
                    const std::vector<int> some(w.cps.begin() + static_cast<std::ptrdiff_t>(i),
                                                w.cps.begin() +
                                                    static_cast<std::ptrdiff_t>(std::min(i + kAtOnce, w.cps.size())));
                    if (!w.font->rasterize_ahead(some, w.size, w.generation)) {
                        return; // another skin by now
                    }
                    n += some.size();
                }
            }
            spdlog::info("Glyphs drawn ahead: {} in {:.0f} ms", n,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
        });
    }

    void flush() {
        State& s = state();
        if (!s.dirty) {
            return;
        }
        s.dirty = false;
        std::ostringstream out;
        for (const auto& [key, cps] : s.glyphs) {
            out << std::dec << key.second << '\t' << std::hex;
            for (const int cp : cps) {
                out << cp << ' ';
            }
            out << '\t' << key.first << '\n';
        }
        // one after the other: two screens may end quickly after each other
        static jobs::Handle last;
        jobs::Handle before = last;
        last = jobs::submit(jobs::Priority::Background, [before, path = file_path(s.skin), text = out.str()]() mutable {
            if (before.valid()) {
                before.wait();
            }
            std::error_code ec;
            fs::create_directories(path.parent_path(), ec);
            fs::path tmp = path;
            tmp += ".tmp";
            {
                std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
                file << text;
                if (!file) {
                    return;
                }
            }
            fs::rename(tmp, path, ec);
        });
    }
} // namespace glyphs_ahead
