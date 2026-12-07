#pragma once

// Z-DON: vblank-locked frame pacing (Windows).
//
// Uncapped without vsync, the frame the compositor picks at each refresh started at a different
// phase every time, so the content step between shown frames jittered by up to a frame (measured:
// std 1.17 ms on a 120 Hz screen). With pacing, frames start on a grid locked to the display's
// vblank (read from DWM): one frame starts a fixed lead before every vblank (the one that is
// shown; the lead is at least 6 ms, or 3/4 of a refresh with set_early_start, and longer when the
// frames take longer), and before it extra frames about 2 ms apart,
// as many as are expected to finish in time. Input is still handled at frame times, so fewer
// frames mean coarser input steps (at 165 Hz with ~2.5 ms frames: about one frame per refresh).
// The frame clock of a frame that woke on time is its grid time, so the shown frames advance by
// exactly one refresh period. The lead is also how late the picture is against that clock, so the
// notes are drawn that much ahead (display_lead_ms).
//
// On by default, with vsync on too (one frame per refresh, see init()). ZDON_VBLANK_PACING=0 turns it off,
// =<n> allows at most n frames per refresh (unset or =auto: automatic).
//
// With target_fps and vsync on, the same grid paces the target when this monitor's refresh gives it evenly:
// at or above the refresh rate every refresh shows a frame (target / refresh frames run per refresh); at a
// whole fraction (60 on 120 or 180 Hz) every n-th refresh does. A timer beside the driver's vsync instead
// drifts against the refresh, so frames show for one refresh too many or too few. Other targets cannot be
// even on a fixed-rate display: the plain limiter runs them (right for G-Sync / FreeSync, as is
// ZDON_PACING_TARGET=0, which uses the limiter for every target).
// ZDON_PACING_LOG=<file> writes a per-frame CSV (frame clock, wake, present end, vblank grid).
//
// Tear-free (default; ZDON_PACING_TEARFREE=0 = the old behavior): the design assumed DWM composes the
// window, so only the newest frame at each refresh is seen. Drivers may instead flip the window
// directly (independent flip; NVIDIA "layered on DXGI" GL) and then every swap without vsync tears,
// at the scanline where it lands: measured mid-screen, through the note lane. So only the shown frame
// of each refresh is presented, with the driver's vsync on; the extra frames still run input, update
// and judging, and draw into the back buffer, but do not swap.

#ifdef _WIN32
namespace vblank_pacing {
    void init(bool vsync, double target_fps);
    // the target frame rate changed while running (0 or less: unlimited)
    void set_target(double target_fps);
    // hits are judged and sounded without waiting for a frame (the input thread does both): the shown frame
    // may start much earlier, which misses fewer refreshes
    void set_early_start(bool allowed);
    // the grid paces the target frame rate: the plain limiter must not run as well
    bool paces_target();
    bool active();
    // the refresh period measured from DWM while pacing is active, else 0
    double refresh_period_ms();
    // the frame clock for a frame that starts at `now_ms` (get_current_ms timebase)
    double frame_ms(double now_ms);
    // how long after this frame's clock its picture reaches the screen: the time to the refresh it is presented
    // for, 0 unless the grid presents only the shown frames. For drawing what moves; never for judging or sound.
    double display_lead_ms();
    // after present: sleeps until the next frame's grid time
    void wait_next();
    // tear-free mode: whether the frame now running is the one shown at the coming refresh (true when
    // pacing is off or tear-free is off: every frame is presented)
    bool present_this_frame();
    // tear-free mode turns the driver's vsync on after the window exists
    bool wants_vsync();
    // call right before the swap: the frame's work ends here (a vsync wait in the swap is not work)
    void before_present();
} // namespace vblank_pacing
#else
namespace vblank_pacing {
    inline void init(bool, double) {}
    inline void set_target(double) {}
    inline void set_early_start(bool) {}
    inline bool paces_target() {
        return false;
    }
    inline bool active() {
        return false;
    }
    inline double refresh_period_ms() {
        return 0.0;
    }
    inline double frame_ms(double now_ms) {
        return now_ms;
    }
    inline double display_lead_ms() {
        return 0.0;
    }
    inline void wait_next() {}
    inline bool present_this_frame() {
        return true;
    }
    inline bool wants_vsync() {
        return false;
    }
    inline void before_present() {}
} // namespace vblank_pacing
#endif
