#include "judge.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <ranges>
#include <spdlog/spdlog.h>
#include <sstream>
#include <utility>

void mark_bar_head_balloons(std::deque<Note>& notes) {
    bool first = true, balloon = false;
    for (Note& note : notes) {
        if (note.type == NoteType::BARLINE) {
            if (note.bar_start) {
                first = true;
                balloon = false;
            }
            continue;
        }
        if (note.type == NoteType::TAIL) {
            continue;
        }
        if (first) {
            balloon = note.type == NoteType::BALLOON_HEAD;
            first = false;
        }
        note.bar_head_balloon = balloon;
    }
}

HitTarget pick_hit_target(double now, DrumType drum, const std::deque<Note>& don_notes,
                          const std::deque<Note>& kat_notes, const std::deque<Note>& other_notes, bool drumroll_open,
                          bool balloon_open, float ok_window_ms, float bad_window_ms) {
    enum Lane {
        DON,
        KAT,
        OTHER
    };
    struct Entry {
        const Note* note = nullptr;
        Lane lane = DON;
        size_t index = 0;
    };
    const std::deque<Note>* const lanes[] = {&don_notes, &kat_notes, &other_notes};
    size_t at[3] = {0, 0, 0};
    // the unresolved notes of the three queues in chart order
    auto next_note = [&] {
        while (at[OTHER] < other_notes.size() && other_notes[at[OTHER]].type == NoteType::TAIL) {
            at[OTHER]++;
        }
        Entry best;
        for (const Lane lane : {DON, KAT, OTHER}) {
            if (at[lane] >= lanes[lane]->size()) {
                continue;
            }
            const Note& note = (*lanes[lane])[at[lane]];
            if (!best.note || note.hit_ms < best.note->hit_ms ||
                (note.hit_ms == best.note->hit_ms && note.index < best.note->index)) {
                best = {&note, lane, at[lane]};
            }
        }
        if (best.note) {
            at[best.lane]++;
        }
        return best;
    };
    const Lane wanted = drum == DrumType::DON ? DON : KAT;
    auto takes = [&](const Entry& e) {
        if (e.lane == OTHER) {
            return e.index == 0 && now >= e.note->hit_ms && (drumroll_open || (balloon_open && drum == DrumType::DON));
        }
        return e.lane == wanted && std::abs(now - e.note->hit_ms) <= bad_window_ms;
    };
    auto target = [](const Entry& e) {
        return HitTarget{e.lane == OTHER ? HitTarget::Kind::ROLL : HitTarget::Kind::DRUM, e.index};
    };

    for (Entry entry = next_note(); entry.note;) {
        if (entry.note->hit_ms - bad_window_ms > now) {
            break; // too early for this one and all after it
        }
        const Entry following = next_note();
        if (following.note && now > entry.note->hit_ms + ok_window_ms && !entry.note->bar_head_balloon) {
            const NoteType type = following.note->type;
            const bool from_start =
                type == NoteType::ROLL_HEAD || type == NoteType::ROLL_HEAD_L || type == NoteType::KUSUDAMA;
            if (now > following.note->hit_ms - (from_start ? 0.0f : ok_window_ms) && takes(following)) {
                return target(following);
            }
        }
        if (takes(entry)) {
            return target(entry);
        }
        entry = following;
    }
    return {};
}

bool remove_note(std::deque<Note>& lane, const Note& note) {
    const auto it = std::ranges::find(lane, note);
    if (it == lane.end()) {
        return false;
    }
    lane.erase(it);
    return true;
}

// arcade charts carry whole numbers per note (out of 10000); a note never weighs nothing on very long charts
void round_gauge_points(double& good, double& ok, double& bad) {
    if (good < 1.0) {
        return;
    }
    ok = std::round(ok);
    bad = std::round(bad);
    good = std::round(good);
}
