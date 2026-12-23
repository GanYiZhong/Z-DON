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

    // The cabinet looks at a drum once a frame. A don blocks that drum for the next frame, a kat for the next two, so
    // what counts is the frame a hit falls in: dons are 8.3-16.7 ms apart at least, 16.7-25 ms after a kat. A hit that
    // is blocked blocks again itself. What falls in one frame is one hit; it is reported at once, not at the frame's
    // end.
    class DrumLock {
    public:
        int don_frames = 1;
        int kat_frames = 2;

        static int64_t frame_at(double now_ms) { return static_cast<int64_t>(std::floor(now_ms / ARCADE_FRAME_MS)); }

        // a stroke in this frame, counted or not
        void touch(int64_t at, bool is_don) {
            enter(at);
            don_seen = don_seen || is_don; // with a don in the frame it costs what a don does
            blocked_through = std::max(carried, frame + (don_seen ? don_frames : kat_frames));
        }

        bool locked(int64_t at) {
            enter(at);
            return frame <= carried || (taken && blocked_through >= frame);
        }

        // true: the stroke counts
        bool take(int64_t at, bool is_don) {
            const bool counts = !locked(at);
            touch(at, is_don);
            taken = taken || counts;
            return counts;
        }

    private:
        void enter(int64_t at) {
            if (at > frame) {
                frame = at;
                carried = blocked_through;
                don_seen = false;
                taken = false;
            }
        }

        int64_t frame = INT64_MIN / 2;
        int64_t blocked_through = INT64_MIN / 2;
        int64_t carried = INT64_MIN / 2; // blocked_through as the frames before this one left it
        bool don_seen = false;
        bool taken = false;
    };

    struct DrumHit {
        int pad = -1; // EarlyHitPad: 0 left don, 1 right don, 2 left kat, 3 right kat; -1 = no hit
        int channel = 0;
        int value = 0;
    };

    // one player's four sensors: left kat, left don, right don, right kat
    class DrumDetector {
    public:
        // whole 120 fps frames, as the cabinet counts them; 0 = no lock
        void set_lock(double don_lock_ms, double kat_lock_ms) {
            lock.don_frames = static_cast<int>(std::lround(don_lock_ms / ARCADE_FRAME_MS));
            lock.kat_frames = static_cast<int>(std::lround(kat_lock_ms / ARCADE_FRAME_MS));
        }

        DrumHit step(double now_ms, const std::array<int, 4>& value, const std::array<int, 4>& threshold) {
            const double frames = std::max(0.0, now_ms - don_ms) / ARCADE_FRAME_MS;
            const double don_floor = don_peak * 0.5 * std::pow(0.5, frames);
            const double kat_floor = don_peak * RIM * std::pow(RIM, frames);
            const int64_t frame = DrumLock::frame_at(now_ms);
            if (frame != sampled_frame) {
                // the reading the cabinet takes at a frame's end: a face still rising then blocks on
                std::array<int, 2> rising{}; // rims, faces
                for (size_t ch = 0; ch < 4; ch++) {
                    const bool is_don = ch == 1 || ch == 2;
                    if (last[ch] > sampled[ch] && last[ch] >= threshold[ch] &&
                        last[ch] > (is_don ? don_floor : kat_floor)) {
                        rising[is_don ? 1 : 0] = std::max(rising[is_don ? 1 : 0], last[ch]);
                    }
                }
                if (frame == sampled_frame + 1 && (rising[0] > 0 || rising[1] > 0)) {
                    lock.touch(sampled_frame, rising[1] > rising[0]);
                }
                sampled = last;
                sampled_frame = frame;
            }
            last = value;
            const bool locked = lock.locked(frame);
            int blocked = -1; // the loudest of the rises the lock swallows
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
                // above the last frame's reading, as the cabinet asks: a sensor still ringing down is no stroke
                ready[ch] = armed[ch] && v >= threshold[ch] && v > sampled[ch] && v > (is_don ? don_floor : kat_floor);
                if (locked && ready[ch] && (blocked < 0 || v > value[static_cast<size_t>(blocked)])) {
                    blocked = static_cast<int>(ch);
                }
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
                if (blocked >= 0) {
                    lock.touch(frame, blocked == 1 || blocked == 2);
                }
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
            lock.take(frame, is_don);
            armed.fill(false); // one stroke, one hit: the sensors it also reached wait for the next rise
            return {PADS[static_cast<size_t>(best)], best, value[static_cast<size_t>(best)]};
        }

    private:
        static constexpr double RIM = 0.6325;
        std::array<bool, 4> armed{true, true, true, true};
        std::array<int, 4> peak{};
        DrumLock lock;
        std::array<int, 4> last{};    // the reading before this one
        std::array<int, 4> sampled{}; // the last reading of the frame before
        int64_t sampled_frame = INT64_MIN / 2;
        double don_peak = 0;
        double don_ms = 0;
    };

} // namespace zdon_usio
