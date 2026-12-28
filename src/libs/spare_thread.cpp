#include "spare_thread.h"

#include <condition_variable>
#include <mutex>
#include <queue>
#include <thread>

#ifdef _WIN32
#include "../platform/platform_windows.h"
#endif

namespace spare_thread {
#ifdef _WIN32
    namespace {
        struct Pool {
            std::mutex mutex;
            std::condition_variable wake;
            std::queue<std::function<void()>> waiting;
            size_t idle = 0; // threads in wake.wait, those already woken for a waiting piece of work included
        };
        // never destroyed: its threads run until the process ends
        Pool& pool() {
            static auto* p = new Pool();
            return *p;
        }

        void work(std::function<void()> fn) {
            Pool& p = pool();
            while (true) {
                if (fn) {
                    fn();
                    fn = nullptr;
                    win32_normal_mode_thread(); // the next piece of work sets its own priority
                }
                std::unique_lock lock(p.mutex);
                ++p.idle;
                p.wake.wait(lock, [&] { return !p.waiting.empty(); });
                --p.idle;
                fn = std::move(p.waiting.front());
                p.waiting.pop();
            }
        }
    } // namespace

    void start() {
        // the most seen at once: a folder opening, its prefetch, the wheel's crowns, the song file list, box records,
        // four sounds
        constexpr int kThreads = 13;
        for (int i = 0; i < kThreads; ++i) {
            std::thread(work, std::function<void()>()).detach();
        }
    }

    void run(std::function<void()> fn) {
        Pool& p = pool();
        {
            std::scoped_lock lock(p.mutex);
            if (p.idle > p.waiting.size()) {
                p.waiting.push(std::move(fn));
                p.wake.notify_one();
                return;
            }
        }
        std::thread(work, std::move(fn)).detach();
    }
#else
    // no such driver elsewhere, and on Linux a thread that lowered its priority may not raise it again
    void start() {}

    void run(std::function<void()> fn) {
        std::thread(std::move(fn)).detach();
    }
#endif
} // namespace spare_thread
