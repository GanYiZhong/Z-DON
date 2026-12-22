#pragma once

#include <atomic>
#include <future>
#include <vector>

// set once the main loop has ended: downloads and scans on other threads stop instead of holding the exit up
inline std::atomic<bool> zdon_quitting{false};

// Lets a background job nobody waits for any more end on its own (a std::async future blocks when it is
// assigned over or destroyed).
inline void zdon_abandon(std::future<bool>& job) {
    static std::vector<std::future<bool>> abandoned;
    std::erase_if(abandoned, [](const std::future<bool>& f) {
        return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });
    if (job.valid()) {
        abandoned.push_back(std::move(job));
    }
}

// Z-DON: a screen asks the main loop to end the game (the title screen's back key)
inline bool zdon_quit_requested = false;
