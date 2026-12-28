#ifdef _WIN32

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <spdlog/spdlog.h>
#include <thread>
#include <vector>
#include <windows.h>
// after windows.h
#include <tlhelp32.h>

#include "zdon_crash.h"

namespace zdon_crash {
    namespace {
        constexpr int kMaxFrames = 64;
        // Dev hook: ZDON_FREEZE_MS=<ms> reports shorter stops too, to find what holds a single frame
        DWORD frozen_ms() {
            const char* v = std::getenv("ZDON_FREEZE_MS");
            const int ms = v ? std::atoi(v) : 0;
            return ms > 0 ? static_cast<DWORD>(ms) : 8000;
        }

        std::atomic<uint64_t> beats{0};
        std::atomic<const char*> doing{"starting"};
        std::atomic<bool> running{false};
        HANDLE main_thread = nullptr;
        HANDLE stop_event = nullptr;
        std::thread watcher;

        int unwind(CONTEXT ctx, DWORD64* out) {
            int n = 0;
#if defined(_M_X64) || defined(_M_ARM64)
#if defined(_M_X64)
            DWORD64& pc = ctx.Rip;
#else
            DWORD64& pc = ctx.Pc;
#endif
            while (n < kMaxFrames && pc != 0) {
                out[n++] = pc;
                DWORD64 base = 0;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(pc, &base, nullptr);
                if (!fn) {
#if defined(_M_X64)
                    // no unwind data: a leaf function (or a jump through a bad pointer), the return address is on top
                    MEMORY_BASIC_INFORMATION mem{};
                    if (n > 1 || VirtualQuery(reinterpret_cast<void*>(ctx.Rsp), &mem, sizeof(mem)) == 0 ||
                        mem.State != MEM_COMMIT || (mem.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
                        break;
                    }
                    pc = *reinterpret_cast<DWORD64*>(ctx.Rsp);
                    ctx.Rsp += 8;
#else
                    if (n > 1 || ctx.Lr == pc) {
                        break;
                    }
                    pc = ctx.Lr;
#endif
                    continue;
                }
                void* handler = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, pc, fn, &ctx, &handler, &frame, nullptr);
            }
#endif
            return n;
        }

        void write_frames(const DWORD64* frames, int n) {
            for (int i = 0; i < n; ++i) {
                HMODULE module = nullptr;
                char path[MAX_PATH] = "?";
                if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<const char*>(frames[i]), &module)) {
                    GetModuleFileNameA(module, path, MAX_PATH);
                }
                const char* slash = std::strrchr(path, '\\');
                char line[MAX_PATH + 32];
                std::snprintf(line, sizeof(line), "  %s+0x%llx\n", slash ? slash + 1 : path,
                              static_cast<unsigned long long>(frames[i] - reinterpret_cast<DWORD64>(module)));
                write(line);
            }
        }

        int stack_of(HANDLE thread, DWORD64* frames) {
            int n = 0;
            // nothing that takes a lock the stopped thread may hold between these two
            if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_FULL;
                if (GetThreadContext(thread, &ctx)) {
                    n = unwind(ctx, frames);
                }
                ResumeThread(thread);
            }
            return n;
        }

        void write_other_threads() {
            const HANDLE list = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (list == INVALID_HANDLE_VALUE) {
                return;
            }
            THREADENTRY32 e{};
            e.dwSize = sizeof(e);
            for (BOOL more = Thread32First(list, &e); more; more = Thread32Next(list, &e)) {
                if (e.th32OwnerProcessID != GetCurrentProcessId() || e.th32ThreadID == GetCurrentThreadId() ||
                    e.th32ThreadID == GetThreadId(main_thread)) {
                    continue;
                }
                const HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                                            FALSE, e.th32ThreadID);
                if (!t) {
                    continue;
                }
                DWORD64 frames[kMaxFrames];
                const int n = stack_of(t, frames);
                CloseHandle(t);
                char line[64];
                std::snprintf(line, sizeof(line), " thread %lu:\n", static_cast<unsigned long>(e.th32ThreadID));
                write(line);
                write_frames(frames, n);
            }
            CloseHandle(list);
        }

        // Dev hook: ZDON_SAMPLE_MS=<ms> takes the main thread's stack about every millisecond and writes all of a
        // frame's stacks when that frame took longer: where a screen switch spends its time, call by call
        void sample(DWORD limit) {
            constexpr int kMaxSamples = 1000;
            struct Stack {
                int n;
                DWORD64 frames[kMaxFrames];
            };
            std::vector<Stack> stacks(kMaxSamples);
            int count = 0;
            uint64_t seen = beats.load();
            auto since = std::chrono::steady_clock::now();
            while (WaitForSingleObject(stop_event, 1) == WAIT_TIMEOUT) {
                if (const uint64_t now = beats.load(); now != seen) {
                    const std::chrono::duration<double, std::milli> took = std::chrono::steady_clock::now() - since;
                    if (took.count() >= limit) {
                        char line[96];
                        std::snprintf(line, sizeof(line), "Sampled frame: %.1f ms, %d stacks\n", took.count(), count);
                        flush_log();
                        write(line);
                        for (int i = 0; i < count; ++i) {
                            write(" stack\n");
                            write_frames(stacks[i].frames, stacks[i].n);
                        }
                    }
                    seen = beats.load();
                    since = std::chrono::steady_clock::now();
                    count = 0;
                    continue;
                }
                if (count < kMaxSamples) {
                    stacks[count].n = stack_of(main_thread, stacks[count].frames);
                    ++count;
                }
            }
        }

        void watch() {
            if (const char* v = std::getenv("ZDON_SAMPLE_MS"); v && std::atoi(v) > 0) {
                sample(static_cast<DWORD>(std::atoi(v)));
                return;
            }
            uint64_t seen = beats.load();
            DWORD still = 0;
            const DWORD limit = frozen_ms();
            const DWORD step = limit < 8000 ? 10 : 1000;
            bool reported = false;
            while (WaitForSingleObject(stop_event, step) == WAIT_TIMEOUT) {
                if (const uint64_t now = beats.load(); now != seen) {
                    if (reported) {
                        write("Freeze over: the main thread runs again\n");
                    }
                    seen = now;
                    still = 0;
                    reported = false;
                    continue;
                }
                still += step;
                if (still < limit || reported) {
                    continue;
                }
                reported = true;
                DWORD64 frames[kMaxFrames];
                int n = 0;
                n = stack_of(main_thread, frames);
                flush_log();
                char line[160];
                std::snprintf(line, sizeof(line), "Freeze: the main thread has not finished a frame for %lu ms (%s)\n",
                              static_cast<unsigned long>(still), doing.load());
                write(line);
                write_frames(frames, n);
                if (limit < 8000) { // the dev hook: what the main thread waits for may be another thread's work
                    write_other_threads();
                }
            }
        }
    } // namespace

    void flush_log() {
        // on a thread of its own: the stopped or crashed one may hold the logger's lock
        const HANDLE t = CreateThread(
            nullptr, 0,
            [](void*) -> DWORD {
                try {
                    spdlog::default_logger_raw()->flush();
                } catch (...) {
                }
                return 0;
            },
            nullptr, 0, nullptr);
        if (t) {
            WaitForSingleObject(t, 500);
            CloseHandle(t);
        }
    }

    void write(const char* text) {
        const DWORD len = static_cast<DWORD>(std::strlen(text));
        DWORD written = 0;
        if (HANDLE err = GetStdHandle(STD_ERROR_HANDLE); err != nullptr && err != INVALID_HANDLE_VALUE) {
            WriteFile(err, text, len, &written, nullptr);
        }
        HANDLE f = CreateFileW(L"latest.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            WriteFile(f, text, len, &written, nullptr);
            CloseHandle(f);
        }
    }

    void write_stack(const void* context) {
        DWORD64 frames[kMaxFrames];
        const int n = unwind(*static_cast<const CONTEXT*>(context), frames);
        write_frames(frames, n);
    }

    void start_watch() {
        if (running.exchange(true)) {
            return;
        }
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &main_thread, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
        stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        watcher = std::thread(watch);
    }

    void beat(const char* what) {
        doing.store(what, std::memory_order_relaxed);
        beats.fetch_add(1, std::memory_order_relaxed);
    }

    void stop_watch() {
        if (!running.exchange(false)) {
            return;
        }
        SetEvent(stop_event);
        watcher.join();
        CloseHandle(stop_event);
        CloseHandle(main_thread);
    }
} // namespace zdon_crash

#endif
