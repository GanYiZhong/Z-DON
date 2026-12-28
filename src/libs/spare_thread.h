#pragma once

// Z-DON: threads that are used again instead of a new one for every piece of work.
//
// NVIDIA's Windows driver hears of every thread the game starts, and now and then answers one by listing all threads of
// the computer (Thread32Next) while the next draw waits for it: 100-400 ms on one frame, in about every third run,
// at the first frame of a song's ending or in the middle of a folder's opening. So nothing that runs while a screen
// moves starts a std::thread or a std::async: it takes one of these, started with the game.
//
// Unlike jobs.h, the work may block (on files, on other threads): when every spare thread is busy, one more is started
// and kept.

#include <functional>
#include <future>
#include <memory>
#include <type_traits>
#include <utility>

namespace spare_thread {
    // starts the spare threads (once, before the first screen)
    void start();

    // runs fn on a spare thread, nobody waits for it (std::thread(fn).detach()). An exception ends the game, as there.
    void run(std::function<void()> fn);

    // std::async(std::launch::async, fn), but the future does not wait when it is destroyed
    template<typename Fn>
    auto async(Fn fn) {
        auto task = std::make_shared<std::packaged_task<std::invoke_result_t<Fn&>()>>(std::move(fn));
        auto future = task->get_future();
        run([task] { (*task)(); });
        return future;
    }

    // what the game uses of std::thread; destroying or replacing one that was not joined joins it
    class Thread {
    public:
        Thread() = default;
        template<typename Fn>
            requires(!std::is_same_v<std::remove_cvref_t<Fn>, Thread>)
        explicit Thread(Fn fn) {
            auto over = std::make_shared<std::promise<void>>();
            done = over->get_future();
            auto work = std::make_shared<Fn>(std::move(fn)); // a Fn that cannot be copied fits a std::function too
            run([over, work]() mutable {
                (*work)();
                work.reset(); // what it holds goes before the join returns, as with a std::thread
                over->set_value();
            });
        }
        Thread(Thread&&) = default;
        Thread& operator=(Thread&& other) noexcept {
            if (this != &other) {
                join();
                done = std::move(other.done);
            }
            return *this;
        }
        Thread(const Thread&) = delete;
        Thread& operator=(const Thread&) = delete;
        ~Thread() { join(); }

        bool joinable() const { return done.valid(); }
        void join() {
            if (done.valid()) {
                done.wait();
                done = {};
            }
        }

    private:
        std::future<void> done;
    };
} // namespace spare_thread
