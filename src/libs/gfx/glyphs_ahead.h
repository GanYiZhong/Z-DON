#pragma once

// Z-DON: the glyphs the main thread had to rasterize while a frame waited (a screen's labels, a menu opened for the
// first time: 3-16 ms, once per launch), remembered per skin in cache/glyphs/<skin>.txt. The next launch draws them
// into the font caches on a background job as soon as the skin is loaded. Main thread only.

#include <string>
#include <vector>

namespace glyphs_ahead {
    // font: FontManager::ahead_name
    void record(const std::string& font, int font_size, const std::vector<int>& codepoints);
    void start(const std::string& skin); // the skin's fonts are ready
    void flush();                        // writes what is new, on a job
} // namespace glyphs_ahead
