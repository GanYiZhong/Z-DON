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

        // The cabinet reads the sensors once a frame. Its reading is the last one of each frame here, and that one
        // alone decides what is blocked. A stroke is reported as soon as a reading in the frame shows it; one that only
        // the frame's last reading shows is reported with the next reading.
        DrumHit step(double now_ms, const std::array<int, 4>& value, const std::array<int, 4>& threshold) {
            DrumHit hit;
            const int64_t now_frame = DrumLock::frame_at(now_ms);
            if (now_frame != frame) {
                const Stroke end = look(last, threshold);
                if (end.channel >= 0) {
                    const bool counts = !lock.locked(frame);
                    lock.touch(frame, is_don(end.channel));
                    if (counts && !reported) {
                        hit = report(end.channel, last);
                    }
                }
                const auto idle = static_cast<double>(std::min<int64_t>(now_frame - frame - 1, 1000));
                don_mask = end.don_mask * std::pow(DON_FADE, idle);
                kat_mask = end.kat_mask * std::pow(RIM, idle);
                sampled = last;
                frame = now_frame;
                reported = false;
            }
            last = value;
            for (size_t ch = 0; ch < 4; ch++) {
                // a sensor counts again once it fell under its threshold or to half of what it rose to
                if (value[ch] < threshold[ch] || value[ch] * 2 <= peak[ch]) {
                    armed[ch] = true;
                    peak[ch] = value[ch];
                }
                peak[ch] = std::max(peak[ch], value[ch]);
            }
            if (hit.pad >= 0 || reported || lock.locked(frame)) {
                return hit;
            }
            if (const int ch = look(value, threshold).channel; ch >= 0 && armed[static_cast<size_t>(ch)]) {
                reported = true;
                hit = report(ch, value);
            }
            return hit;
        }

    private:
        static constexpr double DON_FADE = 0.5;
        static constexpr double RIM = 0.6325;

        struct Stroke {
            int channel = -1;
            double don_mask = 0;
            double kat_mask = 0;
        };

        static bool is_don(int channel) { return channel == 1 || channel == 2; }

        // what the cabinet makes of these readings at this frame's end
        [[nodiscard]] Stroke look(const std::array<int, 4>& value, const std::array<int, 4>& threshold) const {
            // of the sensors above the last frame's reading, the one furthest over its own threshold; a tie is a don
            int best = -1;
            for (const int ch : {1, 2, 0, 3}) {
                const auto c = static_cast<size_t>(ch);
                if (value[c] > sampled[c] &&
                    (best < 0 || static_cast<int64_t>(value[c]) * threshold[static_cast<size_t>(best)] >
                                     static_cast<int64_t>(value[static_cast<size_t>(best)]) * threshold[c])) {
                    best = ch;
                }
            }
            const int level = best >= 0 ? value[static_cast<size_t>(best)] : 0;
            const int don = is_don(best) ? level : 0;
            Stroke s{.don_mask = std::max(don_mask, don * 1.0) * DON_FADE,
                     .kat_mask = std::max(kat_mask, don * 1.0) * RIM};
            if (best >= 0 && level >= threshold[static_cast<size_t>(best)] &&
                level > (is_don(best) ? s.don_mask : s.kat_mask)) {
                s.channel = best;
            }
            return s;
        }

        DrumHit report(int channel, const std::array<int, 4>& value) {
            constexpr std::array<int, 4> PADS = {2, 0, 1, 3};
            armed.fill(false); // one stroke, one hit: the sensors it also reached wait for the next rise
            return {PADS[static_cast<size_t>(channel)], channel, value[static_cast<size_t>(channel)]};
        }

        std::array<bool, 4> armed{true, true, true, true};
        std::array<int, 4> peak{};
        DrumLock lock;
        std::array<int, 4> last{};    // the reading before this one
        std::array<int, 4> sampled{}; // the last reading of the frame before
        int64_t frame = 0;
        bool reported = false; // a stroke of this frame went out already
        double don_mask = 0;
        double kat_mask = 0;
    };

} // namespace zdon_usio
