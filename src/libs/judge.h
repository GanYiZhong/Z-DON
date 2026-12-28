#pragma once

#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../objects/enums.h"
#include "parsers/tja.h"

namespace Timing {
    constexpr float GOOD = 25.0250015258789f;
    constexpr float OK = 75.0750045776367f;
    constexpr float BAD = 108.441665649414f;
    constexpr float GOOD_EASY = 41.7083358764648f;
    constexpr float OK_EASY = 108.441665649414f;
    constexpr float BAD_EASY = 125.125f;
} // namespace Timing

enum class InputLogType {
    KAT_L = 0,
    DON_L = 1,
    DON_R = 2,
    KAT_R = 3
};

using InputLog = std::vector<std::pair<double, InputLogType>>;

inline DrumType drum_of(InputLogType type) {
    return (type == InputLogType::DON_L || type == InputLogType::DON_R) ? DrumType::DON : DrumType::KAT;
}

// This is for 720p, and should be scaled when needed
namespace Lane {
    constexpr float TRAVEL_DISTANCE = 948.0f;
    constexpr int NOTE_HALF_W = 64;
    constexpr float JUDGE_X = 414.0f;
} // namespace Lane

// Z-DON: which note a drum hit goes to, by the arcade's (CHN05) rule. The unresolved notes are tried oldest first and
// the first that takes the hit gets it: a don / kat of its colour inside the outer window, an open roll (any drum), an
// open balloon or kusudama (don). One that is more than the 可 window old first lets the note right after it have the
// hit, from that note's own 可 window on (a roll or kusudama: from its start), unless its bar begins with a balloon.
struct HitTarget {
    enum class Kind {
        NONE,
        ROLL, // other_notes.front()
        DRUM  // lane[index] of the hit's colour
    };
    Kind kind = Kind::NONE;
    size_t index = 0;
};
HitTarget pick_hit_target(double now, DrumType drum, const std::deque<Note>& don_notes,
                          const std::deque<Note>& kat_notes, const std::deque<Note>& other_notes, bool drumroll_open,
                          bool balloon_open, float ok_window_ms, float bad_window_ms);
void mark_bar_head_balloons(std::deque<Note>& notes); // Note::bar_head_balloon, for pick_hit_target
// a resolved note leaves its lane, which need not be from the front
bool remove_note(std::deque<Note>& lane, const Note& note);

void round_gauge_points(double& good, double& ok, double& bad);
