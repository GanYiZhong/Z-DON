// Z-DON: vblank-locked frame pacing (see vblank_pacing.h).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <print>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>
#include <vector>
// clang-format off
#include <windows.h>
#include <dwmapi.h> // must follow windows.h
// clang-format on

#include "../libs/time.h"
#include "platform_windows.h"
#include "vblank_pacing.h"

namespace vblank_pacing {
    namespace {

        using DwmTimingFn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);

        // The few D3DKMT calls used (gdi32; MinGW has no d3dkmthk.h): the scan line of one monitor.
        struct KmtOpenAdapter {
            WCHAR device[32];
            UINT adapter;
            LUID luid;
            UINT source;
        };
        struct KmtCloseAdapter {
            UINT adapter;
        };
        struct KmtScanLine {
            UINT adapter;
            UINT source;
            BOOLEAN in_vblank;
            UINT line;
        };
        using KmtOpenFn = LONG(APIENTRY*)(KmtOpenAdapter*);
        using KmtCloseFn = LONG(APIENTRY*)(const KmtCloseAdapter*);
        using KmtScanFn = LONG(APIENTRY*)(KmtScanLine*);

        // The refresh of the monitor the game's window is on: its mode and its scan line.
        struct MonitorGrid {
            HWND window = nullptr;
            HMONITOR monitor = nullptr; // the one the rest describes
            double mode_read_ms = -1e18;
            UINT adapter = 0;
            UINT source = 0;
            double period_ms = 0.0; // 0: not usable on this monitor
            double active_lines = 0.0;
            double total_lines = 0.0;
        };

        // The least the shown frame starts before its vblank. A present made later does not always make that
        // refresh: with the old 2.5-4 ms a picture was missed every 2-3 s on a 120 Hz screen. With hits judged
        // and sounded on the input thread the frame may start 3/4 of a refresh early (no miss in three runs each
        // at 60 and 120 Hz, and the best under CPU load); else the main thread's idle time before the vblank
        // delays both, so no more than kLeadFloorMs then.
        constexpr double kEarlyLeadOfPeriod = 0.75;
        constexpr double kLeadFloorMs = 6.0;
        constexpr double kLeadFloorOfPeriod = 0.72;
        constexpr double kSlotTargetMs = 2.0; // spacing of the extra (input) frames within a refresh
        constexpr double kOnTimeMs = 0.5;     // a wake this close after the grid time takes the grid time
        // The timer wakes late (here 0.03-0.6 ms, p50 0.32: a 0.5 ms tick even for high-resolution timers). A
        // wake up to kOnTimeMs late still takes the grid time, so only the tail past that is spun away: the
        // spin is the 99th percentile of the lateness - kOnTimeMs + kSpinMarginMs, within the limits below.
        constexpr double kSpinMaxMs = 0.5; // also the spin until enough wakes were measured
        constexpr double kSpinMinMs = 0.05;
        constexpr double kSpinMarginMs = 0.1;

        struct State {
            bool active = false;
            int fixed_frames = 0;    // frames per refresh; 0 = automatic
            int env_frames = 0;      // ZDON_VBLANK_PACING=<n>
            double target_fps = 0.0; // 0: unlimited
            bool vsync = false;      // config [video] vsync
            bool swap_waits = false; // the driver's vsync is on
            bool target_grid = true; // ZDON_PACING_TARGET=0: the plain limiter for every target
            bool grid = true;        // the grid paces (false: the main loop's limiter does)
            bool early = false;      // hits do not wait for the frame (set_early_start)
            int every = 1;           // refreshes per shown frame
            DwmTimingFn dwm_timing = nullptr;
            KmtOpenFn kmt_open = nullptr;
            KmtCloseFn kmt_close = nullptr;
            KmtScanFn kmt_scan = nullptr;
            MonitorGrid monitor;
            double qpc_to_ms = 0.0;
            // vblank grid, in the get_current_ms timebase
            double vblank_ms = 0.0;
            double period_ms = 0.0;
            double last_query_ms = -1e18;
            // the shown frame starts `lead_ms` before each vblank
            double lead_ms = 2.5;
            double work_est = 1.75;   // a frame's work (start -> present end), 99.5th percentile
            std::vector<double> work; // samples for work_est and the lead
            double spin_ms = kSpinMaxMs;
            std::vector<double> late; // timer wake lateness samples for spin_ms
            bool precise_timer = true;
            double scheduled_ms = -1.0;
            double shown_vblank_ms = 0.0; // the vblank whose shown frame was scheduled last
            double wake_ms = 0.0;
            double last_frame_ms = 0.0;
            double display_lead_ms = 0.0; // of the last shown frame (see display_lead_ms())
            bool tear_free = true;        // ZDON_PACING_TEARFREE=0: present every frame, without vsync
            bool next_shown = true;       // the frame wait_next scheduled is the refresh's shown frame
            bool cur_shown = true;        // ... for the frame now running
            double work_end_ms = -1.0;    // before_present() of the frame now ending
            FILE* log = nullptr;
        } S;

        // the largest top-level window of this thread (SDL's; the helpers beside it are empty)
        HWND game_window() {
            struct Best {
                HWND window = nullptr;
                long area = 0;
            } best;
            EnumThreadWindows(
                GetCurrentThreadId(),
                [](HWND h, LPARAM p) -> BOOL {
                    RECT r{};
                    auto* b = reinterpret_cast<Best*>(p);
                    if (!GetWindow(h, GW_OWNER) && GetClientRect(h, &r) && r.right * r.bottom > b->area) {
                        b->area = r.right * r.bottom;
                        b->window = h;
                    }
                    return TRUE;
                },
                reinterpret_cast<LPARAM>(&best));
            return best.window;
        }

        // the mode of the display `device` (\\.\DISPLAYn): refresh and lines
        bool display_mode(const WCHAR* device, double& period_ms, double& active_lines, double& total_lines) {
            UINT32 paths_n = 0, modes_n = 0;
            if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths_n, &modes_n) != ERROR_SUCCESS) {
                return false;
            }
            std::vector<DISPLAYCONFIG_PATH_INFO> paths(paths_n);
            std::vector<DISPLAYCONFIG_MODE_INFO> modes(modes_n);
            if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths_n, paths.data(), &modes_n, modes.data(), nullptr) !=
                ERROR_SUCCESS) {
                return false;
            }
            for (UINT32 i = 0; i < paths_n; ++i) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
                name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                name.header.size = sizeof(name);
                name.header.adapterId = paths[i].sourceInfo.adapterId;
                name.header.id = paths[i].sourceInfo.id;
                const UINT32 mode = paths[i].targetInfo.modeInfoIdx;
                if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS || mode >= modes_n ||
                    wcscmp(name.viewGdiDeviceName, device) != 0) {
                    continue;
                }
                const auto& signal = modes[mode].targetMode.targetVideoSignalInfo;
                if (signal.vSyncFreq.Numerator == 0 || signal.totalSize.cy <= signal.activeSize.cy) {
                    return false;
                }
                period_ms = 1000.0 * signal.vSyncFreq.Denominator / signal.vSyncFreq.Numerator;
                active_lines = signal.activeSize.cy;
                total_lines = signal.totalSize.cy;
                return period_ms > 2.0 && period_ms < 100.0;
            }
            return false;
        }

        // The grid of the monitor the window is on. DWM composes at one rate for all monitors (here 120 Hz while
        // the game sat on a 60 Hz main monitor beside a 120 Hz one), and that rate jumps about (8.3, 10.2,
        // 10.6 ms), so with more than one monitor its grid is not the window's: pacing then ran at twice the
        // monitor's rate, the presents waited in the driver, and on the 120 Hz monitor one refresh in six
        // was missed. ZDON_PACING_MONITOR=0 keeps DWM's grid.
        bool query_monitor_grid(double now_ms) {
            static const bool off = [] {
                const char* v = std::getenv("ZDON_PACING_MONITOR");
                return v && *v == '0';
            }();
            if (off || !S.kmt_scan || GetSystemMetrics(SM_CMONITORS) < 2) {
                return false;
            }
            MonitorGrid& m = S.monitor;
            if (!m.window || !IsWindow(m.window)) {
                m.window = game_window();
                if (!m.window) {
                    return false;
                }
            }
            const HMONITOR monitor = MonitorFromWindow(m.window, MONITOR_DEFAULTTONEAREST);
            // the mode is read again every 2 s (the player can change the refresh rate) and on another monitor
            if (monitor != m.monitor || now_ms - m.mode_read_ms > 2000.0) {
                MONITORINFOEXW info{};
                info.cbSize = sizeof(info);
                if (!GetMonitorInfoW(monitor, &info)) {
                    return false;
                }
                const bool moved = monitor != m.monitor;
                const double before = m.period_ms;
                m.monitor = monitor;
                m.mode_read_ms = now_ms;
                if (!display_mode(info.szDevice, m.period_ms, m.active_lines, m.total_lines)) {
                    m.period_ms = 0.0;
                }
                if (moved) {
                    if (m.adapter) {
                        const KmtCloseAdapter close{m.adapter};
                        S.kmt_close(&close);
                        m.adapter = 0;
                    }
                    KmtOpenAdapter open{};
                    wcsncpy(open.device, info.szDevice, 31);
                    if (S.kmt_open(&open) == 0) {
                        m.adapter = open.adapter;
                        m.source = open.source;
                    }
                }
                if (m.adapter && m.period_ms > 0.0 && (moved || std::abs(m.period_ms - before) > 0.01)) {
                    spdlog::info("vblank pacing: monitor {} refreshes every {:.3f} ms",
                                 static_cast<int>(std::wcstol(info.szDevice + 11, nullptr, 10)), m.period_ms);
                }
            }
            if (m.period_ms <= 0.0 || !m.adapter) {
                return false;
            }
            double best = 1e9;
            for (int attempt = 0; attempt < 5 && best > 0.1; ++attempt) {
                KmtScanLine scan{m.adapter, m.source, FALSE, 0};
                const double before = get_current_ms();
                if (S.kmt_scan(&scan) != 0) {
                    m.monitor = nullptr; // sleep or a driver reset: open the adapter again at the next query
                    return false;
                }
                const double after = get_current_ms();
                // line 0 while blanking says only "somewhere in the blanking": as good as a slow reading
                const double doubt = after - before + (scan.in_vblank && scan.line < m.active_lines ? 0.2 : 0.0);
                if (doubt >= best) {
                    continue; // preempted in between: the line and the time do not belong together
                }
                best = doubt;
                // lines scanned since the last vblank began (which is when the flip happens)
                const double line = scan.line;
                double since = line >= m.active_lines ? line - m.active_lines : line + m.total_lines - m.active_lines;
                if (scan.in_vblank && line < m.active_lines) {
                    since = 0.0; // some drivers report no line while blanking
                }
                S.vblank_ms = (before + after) * 0.5 - since / m.total_lines * m.period_ms;
                S.period_ms = m.period_ms;
                S.last_query_ms = now_ms;
            }
            return best < 1e9;
        }

        // What a `target` on a `hz` display takes: refreshes per shown frame and frames run per refresh.
        // false: not evenly (not a whole fraction of the refresh rate).
        bool target_on_grid(double target, double hz, int& every, int& frames) {
            if (target >= hz * 0.99) {
                every = 1;
                frames = static_cast<int>(std::clamp(std::lround(target / hz), 1L, 8L));
                return true;
            }
            const double n = hz / target;
            const long whole = std::lround(n);
            if (std::abs(n - static_cast<double>(whole)) > n * 0.01) {
                return false;
            }
            every = static_cast<int>(whole);
            frames = 1;
            return true;
        }

        // (re)decides how the target is paced; called when it or the refresh rate may have changed
        void plan_target() {
            if (!S.active) {
                return;
            }
            const double hz = 1000.0 / S.period_ms;
            bool grid = true;
            int every = 1;
            int frames = S.env_frames > 0 ? S.env_frames : (S.vsync ? 1 : 0);
            if (S.target_fps > 0.0) {
                // without the driver's vsync (vsync = false) the target keeps the plain limiter
                grid = S.target_grid && S.swap_waits && target_on_grid(S.target_fps, hz, every, frames);
            }
            static double said_target = -1.0, said_hz = 0.0;
            if (S.target_fps > 0.0 && (said_target != S.target_fps || std::abs(said_hz - hz) > 0.5)) {
                said_target = S.target_fps;
                said_hz = hz;
                if (grid) {
                    spdlog::info("vblank pacing: {:.0f} fps on {:.2f} Hz: a frame shown every {} refresh(es), {} run "
                                 "per refresh",
                                 S.target_fps, hz, every, frames);
                } else if (!S.target_grid) {
                    spdlog::info("vblank pacing: {:.0f} fps uses the plain limiter (ZDON_PACING_TARGET=0)",
                                 S.target_fps);
                } else if (!S.swap_waits) {
                    spdlog::info("vblank pacing: {:.0f} fps uses the plain limiter (vsync is off: it can tear)",
                                 S.target_fps);
                } else {
                    spdlog::info("vblank pacing: {:.0f} fps cannot be even on {:.2f} Hz without G-Sync/FreeSync (even "
                                 "choices: {:.0f}, {:.0f}, {:.0f}); using the plain limiter",
                                 S.target_fps, hz, hz, hz / 2.0, hz / 3.0);
                }
            }
            S.grid = grid;
            S.every = every;
            S.fixed_frames = frames;
        }

        bool query_grid(double now_ms) {
            DWM_TIMING_INFO ti{};
            ti.cbSize = sizeof(ti);
            LARGE_INTEGER q0;
            QueryPerformanceCounter(&q0);
            const double steady0 = get_current_ms();
            if (FAILED(S.dwm_timing(nullptr, &ti)) || ti.qpcRefreshPeriod == 0 || ti.qpcVBlank == 0) {
                return false;
            }
            const double period = ti.qpcRefreshPeriod * S.qpc_to_ms;
            if (period < 2.0 || period > 100.0) {
                return false;
            }
            if (!query_monitor_grid(now_ms)) {
                // DWM reports the last vblank it composed on (stale while nothing changes on screen); it sits on
                // the grid, so extrapolating by the period is exact enough
                const double offset = steady0 - q0.QuadPart * S.qpc_to_ms;
                S.vblank_ms = ti.qpcVBlank * S.qpc_to_ms + offset;
                S.period_ms = period;
                S.last_query_ms = now_ms;
            }
            if (S.log) {
                std::println(S.log, "v,{:.4f},{:.5f},{:.3f}", S.vblank_ms, S.period_ms, S.lead_ms);
            }
            plan_target(); // the window may be on another monitor now
            return true;
        }

        // The next frame's start after `now_ms`. For each vblank D: the shown frame at D - lead, and before
        // it extra frames about kSlotTargetMs apart from the previous vblank on, each only if it is expected
        // to finish (work_est) before the shown frame's slot. A shown slot missed by a long frame still runs
        // at once if it can finish before D: then the result is -now_ms (start now, on the real time).
        double next_slot(double now_ms) {
            const double period = S.period_ms;
            const double lead = std::min(S.lead_ms, period);
            const double span = period - lead; // time before the shown frame's slot
            int extra = S.fixed_frames > 0 ? S.fixed_frames - 1 : static_cast<int>(std::floor(span / kSlotTargetMs));
            extra = std::max(extra, 0);
            const double step = extra > 0 ? span / extra : 0.0;
            double k = std::floor((now_ms - S.vblank_ms) / period);
            for (int pass = 0; pass < S.every + 3; ++pass, k += 1.0) {
                const double start = S.vblank_ms + k * period; // the previous vblank
                const double vblank = start + period;
                if (vblank < S.shown_vblank_ms + (S.every - 0.5) * period) {
                    continue; // its shown frame already ran, or the last one is not shown long enough yet
                }
                const double shown = vblank - lead;
                for (int j = 0; j < extra; ++j) {
                    const double t = start + j * step;
                    if (t > now_ms && t + S.work_est <= shown) {
                        S.next_shown = false;
                        return t;
                    }
                }
                if (shown > now_ms || now_ms + S.work_est < vblank) {
                    S.shown_vblank_ms = vblank;
                    S.next_shown = true;
                    return shown > now_ms ? shown : -now_ms;
                }
            }
            S.next_shown = true;
            return -now_ms;
        }

        // The lead covers the shown frame's work (the extra frames are not presented, so they say nothing about
        // it): the floor above, or the work's 99.5th percentile + 0.75 ms when that is longer. A frame longer than
        // the cap misses its vblank whatever the lead (a load, a one-off driver wait of a whole refresh), so it is
        // left out: three of those in 600 frames put the lead at the cap, from where it came down 0.25 ms per
        // window. Only when such frames are common (5%) is the cap what helps.
        void apply_lead() {
            const double cap = S.period_ms * 0.8;
            const double floor =
                S.early ? S.period_ms * kEarlyLeadOfPeriod : std::min(kLeadFloorMs, S.period_ms * kLeadFloorOfPeriod);
            S.lead_ms = std::min(std::max(floor, S.work_est + 0.75), cap);
        }

        void update_lead() {
            if (S.work.size() >= 600) {
                std::vector<double> w = S.work;
                S.work.clear();
                const double cap = S.period_ms * 0.8;
                const auto slow = std::ranges::partition(w, [cap](double x) { return x + 0.75 <= cap; }).begin();
                const auto fit = static_cast<size_t>(slow - w.begin());
                double est = cap - 0.75;
                if (fit * 20 >= w.size() * 19) {
                    const size_t q = fit * 995 / 1000;
                    std::nth_element(w.begin(), w.begin() + static_cast<std::ptrdiff_t>(q), slow);
                    est = w[q];
                }
                // grow at once, shrink by half the difference (each change shifts the shown frame's phase)
                S.work_est = est > S.work_est ? est : S.work_est - (S.work_est - est) * 0.5;
            }
            apply_lead();
        }

        void update_spin(double late_ms) {
            S.late.push_back(late_ms);
            if (S.late.size() < 600) {
                return;
            }
            const size_t q = S.late.size() * 99 / 100;
            std::nth_element(S.late.begin(), S.late.begin() + q, S.late.end());
            S.spin_ms = std::clamp(S.late[q] - kOnTimeMs + kSpinMarginMs, kSpinMinMs, kSpinMaxMs);
            S.late.clear();
        }

    } // namespace

    void init(bool vsync, double target_fps) {
        if (fixed_step::on()) {
            return; // YATAIDON_FIXED_STEP_MS: frames run back to back
        }
        S.target_fps = std::max(target_fps, 0.0);
        const char* target_env = std::getenv("ZDON_PACING_TARGET");
        S.target_grid = !(target_env && *target_env == '0');
        // On by default (owner's choice 2026-10-19). Trade-off: uncapped frames drop to about one per
        // refresh, and hits are judged at frame times. ZDON_VBLANK_PACING=0 turns it off; =<n> allows at
        // most n frames per refresh; unset or =auto picks the count automatically.
        // With vsync on (owner's choice 2026-10-22) it paces too, one frame per refresh as plain vsync:
        // NVIDIA's GL driver busy-waits for the flip at the next frame's first flush, so without pacing
        // the main thread spun a whole core (measured 95.6%, 5.46 ms of each 5.56 ms refresh). Pacing
        // sleeps until shortly before the vblank instead, which also starts each frame later (less lag).
        const char* env = std::getenv("ZDON_VBLANK_PACING");
        const bool off = env && *env == '0';
        if (env && *env && !off && std::string_view(env) != "auto") {
            S.env_frames = std::max(0, std::atoi(env));
        }
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        if (dwm) {
            S.dwm_timing = reinterpret_cast<DwmTimingFn>(
                reinterpret_cast<void*>(GetProcAddress(dwm, "DwmGetCompositionTimingInfo")));
        }
        if (HMODULE gdi = LoadLibraryW(L"gdi32.dll")) {
            auto proc = [gdi](const char* name) { return reinterpret_cast<void*>(GetProcAddress(gdi, name)); };
            S.kmt_open = reinterpret_cast<KmtOpenFn>(proc("D3DKMTOpenAdapterFromGdiDisplayName"));
            S.kmt_close = reinterpret_cast<KmtCloseFn>(proc("D3DKMTCloseAdapter"));
            if (S.kmt_open && S.kmt_close) {
                S.kmt_scan = reinterpret_cast<KmtScanFn>(proc("D3DKMTGetScanLine"));
            }
        }
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        S.qpc_to_ms = 1000.0 / static_cast<double>(f.QuadPart);
        if (!S.dwm_timing || !query_grid(get_current_ms())) {
            spdlog::info("vblank pacing: off (no DWM timing)");
            return;
        }
        // the log also works with pacing off, to compare against the free-running loop
        if (const char* lp = std::getenv("ZDON_PACING_LOG"); lp && *lp) {
            S.log = std::fopen(lp, "w");
        }
        if (off) {
            spdlog::info("vblank pacing: off (ZDON_VBLANK_PACING=0)");
            return;
        }
        S.active = true;
        const char* tf = std::getenv("ZDON_PACING_TEARFREE");
        S.tear_free = vsync || !(tf && *tf == '0'); // vsync on always presents with the driver's vsync
        S.vsync = vsync;
        // uncapped pacing turns the driver's vsync on for tear-free presents; a target without vsync does not
        S.swap_waits = vsync || (S.target_fps <= 0.0 && S.tear_free);
        plan_target();
        spdlog::info("vblank pacing: on, refresh {:.3f} ms, frames per refresh {}, {}", S.period_ms,
                     S.fixed_frames > 0 ? std::to_string(S.fixed_frames) : std::string("auto"),
                     S.tear_free ? "tear-free (only the shown frame is presented, with vsync)"
                                 : "every frame presented without vsync (may tear)");
    }

    void set_target(double target_fps) {
        S.target_fps = std::max(target_fps, 0.0);
        S.swap_waits = S.vsync || (S.target_fps <= 0.0 && S.tear_free);
        plan_target();
        S.shown_vblank_ms = 0.0;
        S.work.clear();
    }

    void set_early_start(bool allowed) {
        S.early = allowed;
    }

    bool paces_target() {
        return S.active && S.grid && S.target_fps > 0.0;
    }

    bool active() {
        return S.active;
    }

    void log_song_time(double song_ms) {
        if (S.log) {
            std::println(S.log, "c,{:.4f}", song_ms);
        }
    }

    bool present_this_frame() {
        return !S.active || !S.grid || !S.tear_free || S.cur_shown;
    }

    bool wants_vsync() {
        return S.active && S.grid && S.tear_free;
    }

    void before_present() {
        if (S.active) {
            S.work_end_ms = get_current_ms();
        }
    }

    double frame_ms(double now_ms) {
        S.cur_shown = S.next_shown;
        S.wake_ms = now_ms;
        double t = now_ms;
        if (S.active && S.scheduled_ms > 0.0 && now_ms >= S.scheduled_ms && now_ms - S.scheduled_ms < kOnTimeMs &&
            S.scheduled_ms > S.last_frame_ms) {
            t = S.scheduled_ms;
        }
        S.last_frame_ms = t;
        if (!S.active || !S.grid || !S.tear_free) {
            S.display_lead_ms = 0.0;
        } else if (const double left = S.shown_vblank_ms - t; S.cur_shown && left > 0.0 && left <= S.period_ms) {
            // an extra frame is not presented: it keeps the shown frame's value, so what is drawn never steps back
            S.display_lead_ms = left;
        }
        return t;
    }

    double display_lead_ms() {
        return S.display_lead_ms;
    }

    void wait_next() {
        if (!S.active && !S.log) {
            return;
        }
        double now = get_current_ms();
        const double ready = now;
        if (S.log) {
            // the last three: when the frame was ready to present (-1: not presented), the vblank it was meant for
            // (ready after it, the previous picture stayed one refresh longer: a skip on screen) and how far ahead
            // of the frame clock it was drawn
            std::println(S.log, "f,{:.4f},{:.4f},{:.4f},{:.4f},{},{:.4f},{:.4f},{:.4f}", S.last_frame_ms, S.wake_ms,
                         now, S.scheduled_ms, present_this_frame() ? 1 : 0, S.work_end_ms, S.shown_vblank_ms,
                         S.display_lead_ms);
        }
        if (now - S.last_query_ms > 500.0) {
            query_grid(now);
            now = get_current_ms(); // the sleep below starts here, not before the query
        }
        if (!S.active || !S.grid) {
            S.scheduled_ms = -1.0; // the main loop's limiter (if any) paces
            S.next_shown = true;
            S.work_end_ms = -1.0;
            return;
        }
        // the work up to the swap: with vsync a shown frame's swap may wait for the refresh, which is not work
        // (it would push the lead up to the whole period)
        const double work_end = (S.work_end_ms > S.last_frame_ms && S.work_end_ms <= ready) ? S.work_end_ms : ready;
        S.work_end_ms = -1.0;
        if (S.cur_shown) {
            S.work.push_back(work_end - S.last_frame_ms);
        }
        update_lead();
        const double target = next_slot(now);
        if (target < 0.0) {
            S.scheduled_ms = -1.0; // run now, on its real start time
            return;
        }
        S.scheduled_ms = target;
        // without a high-resolution timer (before Windows 10 1803) the whole wait is spun, as before
        const double sleep_ms = target - S.spin_ms - now;
        if (sleep_ms > 0.0 && S.precise_timer) {
            S.precise_timer = win32_precise_sleep_us(static_cast<long long>(sleep_ms * 1000.0));
            const double woke = get_current_ms();
            update_spin(woke - (now + sleep_ms));
            if (S.log) {
                std::println(S.log, "w,{:.4f},{:.4f},{:.3f}", now + sleep_ms, woke, S.spin_ms);
            }
        }
        while (get_current_ms() < target) {
            YieldProcessor();
        }
    }

} // namespace vblank_pacing
