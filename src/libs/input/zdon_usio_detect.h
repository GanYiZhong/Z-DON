#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

// Z-DON: drum sensor readings -> hits, with the cabinet's lockout (CHN05, a 120 fps game): a don blocks that player's
// drum for one frame, a kat for two. The hit itself is reported on the reading that reaches the threshold, not at the
// next frame. A don also shakes the rims: readings under a floor that starts at half of it (rims: 63%) and fades by
// the same factor each frame are not hits.
namespace zdon_usio {

    constexpr double ARCADE_FRAME_MS = 1000.0 / 120.0;

    // The same lockout for a drum played on keys: after a don that drum ignores its keys for one frame, after a kat for
    // two. Keys that go down together are one hit, a don before a kat.
    class KeyLock {
    public:
        bool take(double now_ms, bool is_don) {
            if (now_ms < locked_until) {
                return false;
            }
            locked_until = now_ms + ((is_don ? 1 : 2) * ARCADE_FRAME_MS);
            return true;
        }

    private:
        double locked_until = -1e18;
    };

    struct DrumHit {
        int pad = -1; // EarlyHitPad: 0 left don, 1 right don, 2 left kat, 3 right kat; -1 = no hit
        int channel = 0;
        int value = 0;
    };

    // one player's four sensors: left kat, left don, right don, right kat
    class DrumDetector {
    public:
        double don_lock_ms = ARCADE_FRAME_MS;
        double kat_lock_ms = 2 * ARCADE_FRAME_MS;

        DrumHit step(double now_ms, const std::array<int, 4>& value, const std::array<int, 4>& threshold) {
            const double frames = std::max(0.0, now_ms - don_ms) / ARCADE_FRAME_MS;
            const double don_floor = don_peak * 0.5 * std::pow(0.5, frames);
            const double kat_floor = don_peak * RIM * std::pow(RIM, frames);
            const bool locked = now_ms < locked_until;
            std::array<bool, 4> ready{};
            for (size_t ch = 0; ch < 4; ch++) {
                const int v = value[ch];
                // a sensor counts again once it fell under its threshold or to half of what it rose to
                if (v < threshold[ch] || v * 2 <= peak[ch]) {
                    armed[ch] = true;
                    peak[ch] = v;
                }
                peak[ch] = std::max(peak[ch], v);
                const bool is_don = ch == 1 || ch == 2;
                ready[ch] = armed[ch] && v >= threshold[ch] && v > (is_don ? don_floor : kat_floor);
                if (v >= threshold[ch] && (locked || ready[ch])) {
                    armed[ch] = false; // a rise during the lock is spent, like one that counted
                }
            }
            // a ringing face keeps its floor up
            if (const int don = std::max(value[1], value[2]); don * 0.5 > don_floor) {
                don_peak = don;
                don_ms = now_ms;
            }
            if (locked) {
                return {};
            }
            // the sensor furthest over its own threshold; a tie goes to the don
            int best = -1;
            for (const int ch : {1, 2, 0, 3}) {
                const auto c = static_cast<size_t>(ch);
                if (ready[c] &&
                    (best < 0 || static_cast<int64_t>(value[c]) * threshold[static_cast<size_t>(best)] >
                                     static_cast<int64_t>(value[static_cast<size_t>(best)]) * threshold[c])) {
                    best = ch;
                }
            }
            if (best < 0) {
                return {};
            }
            constexpr std::array<int, 4> PADS = {2, 0, 1, 3};
            const bool is_don = best == 1 || best == 2;
            locked_until = now_ms + (is_don ? don_lock_ms : kat_lock_ms);
            armed.fill(false); // one stroke, one hit: the sensors it also reached wait for the next rise
            return {PADS[static_cast<size_t>(best)], best, value[static_cast<size_t>(best)]};
        }

    private:
        static constexpr double RIM = 0.6325;
        std::array<bool, 4> armed{true, true, true, true};
        std::array<int, 4> peak{};
        double locked_until = -1e18;
        double don_peak = 0;
        double don_ms = 0;
    };

} // namespace zdon_usio
