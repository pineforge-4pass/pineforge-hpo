#pragma once

#include "run_memory.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <new>
#include <utility>

#ifdef __linux__
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace pineforge::hpo::cli {

// Stands while a run works on this thread.
class RunOnThisThread final {
public:
    RunOnThisThread() noexcept { working() = true; }
    ~RunOnThisThread() { working() = false; }
    RunOnThisThread(const RunOnThisThread&) = delete;
    RunOnThisThread& operator=(const RunOnThisThread&) = delete;

    static bool& working() noexcept {
        thread_local bool value = false;
        return value;
    }
};

// A limit on the memory of this program while its runs share it on threads. Without one the
// system ends the whole program when they need more than there is. With it a run that finds no
// room fails. But C code that is refused memory can go on without a word: libc's local time is UTC
// when it can't read a time zone. So once memory was refused, or may have been, no result counts
// that a run gives on a thread.
class ProgramLimit final {
public:
    ProgramLimit() = default;
    ProgramLimit(const ProgramLimit&) = delete;
    ProgramLimit& operator=(const ProgramLimit&) = delete;
#ifdef __linux__
    ~ProgramLimit() {
        lift();
        if (list_ >= 0)
            ::close(list_);
    }

    // From now on the program may take so much more.
    void set(std::uint64_t bytes) {
        if (holds_ || ::getrlimit(RLIMIT_DATA, &before_) != 0)
            return;
        auto limit = before_;
        most() = std::min(before_.rlim_cur, before_.rlim_max);
        start_ = detail::listed_number("/proc/self/status", "VmData:") * 1024;
        // However full the runs make it, the program's own work beside them finds a little room.
        most_for_runs() = most() - (most() - std::min<rlim_t>(start_, most())) / 16;
        step() = kHalfStep;  // each study of a command begins with small ones
        limit.rlim_cur = std::min<rlim_t>(start_ + bytes, most_for_runs());
        if (list_ < 0)
            list_ = ::open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
        if (list_ < 0 || ::setrlimit(RLIMIT_DATA, &limit) != 0)
            return;
        handler_ = std::set_new_handler(raise);
        refusal() = false;
        less_than_half_ = Clock::time_point{};
        holds_ = true;
    }

    // Behind a run on a thread: whether its result doesn't count. A refusal that only C code has
    // met leaves no trace, but it comes when next to nothing is left. So half of the room is
    // enough of a sign. One look that found less serves every thread for a millisecond. A single
    // request can take the other half at once, but filling it takes longer than that, so the next
    // look sees it. Left open are the runs that end before that look.
    bool refused() noexcept {
        if (!holds_)
            return false;
        const auto now = Clock::now();
        if (!refusal() && now - less_than_half_.load() > std::chrono::milliseconds(1)) {
            struct rlimit limit {};
            if (::getrlimit(RLIMIT_DATA, &limit) != 0 ||
                taken() > start_ / 2 + limit.rlim_cur / 2)
                refusal() = true;
            else
                less_than_half_ = now;
        }
        return refusal();
    }

    // So much more than that, or less.
    void widen(std::uint64_t bytes) {
        if (holds_)
            change([&](rlim_t limit) {
                return std::max(limit, std::min<rlim_t>(limit + bytes, most_for_runs()));
            });
    }
    void narrow(std::uint64_t bytes) {
        if (!holds_)
            return;
        change([&](rlim_t limit) { return limit - std::min<rlim_t>(bytes, limit); });
        less_than_half_ = Clock::time_point{};
    }

    void lift() noexcept {
        if (!holds_.exchange(false))
            return;
        ::setrlimit(RLIMIT_DATA, &before_);
        std::set_new_handler(handler_);
    }

private:
    using Clock = std::chrono::steady_clock;

    // What operator new does when there is no room. The program's own work beside its runs, such as
    // keeping their records, gets a higher limit. Each step is twice the last one, so that a
    // request which no limit satisfies comes to an end, and takes at most half of what is left.
    static void raise() {
        if (RunOnThisThread::working()) {
            refusal() = true;
            throw std::bad_alloc();
        }
        const auto higher = [](rlim_t limit) {
            step() += std::min(step(), std::numeric_limits<rlim_t>::max() - step());
            const auto left = most() - limit;
            return limit + std::min(step(), left - left / 2);
        };
        if (!change(higher))
            throw std::bad_alloc();
    }

    // What the system counts for that limit, in bytes. The list stays open: to open it for each
    // look costs more than the look.
    std::uint64_t taken() const noexcept {
        char text[200];
        const auto size = ::pread(list_, text, sizeof text - 1, 0);
        if (size <= 0)
            return std::numeric_limits<std::uint64_t>::max();
        text[size] = '\0';
        std::uint64_t pages = 0;
        char* next = text;
        for (int number = 0; number < 6; ++number)  // the sixth one is the data
            pages = std::strtoull(next, &next, 10);
        return pages * static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
    }

    // Whether a run on a thread was refused memory since the limit holds, or may have been.
    static std::atomic<bool>& refusal() noexcept {
        static std::atomic<bool> value{false};
        return value;
    }

    // False where the limit stays as it is.
    template <class Next>
    static bool change(const Next& next) {
        const std::lock_guard<std::mutex> lock(one_at_a_time());
        struct rlimit limit {};
        if (::getrlimit(RLIMIT_DATA, &limit) != 0 || limit.rlim_cur > most())
            return false;
        const auto before = std::exchange(limit.rlim_cur, next(limit.rlim_cur));
        return limit.rlim_cur != before && ::setrlimit(RLIMIT_DATA, &limit) == 0;
    }

    // For all changes of the limit. Inside change() each of its forms would have a lock of its own.
    static std::mutex& one_at_a_time() noexcept {
        static std::mutex value;
        return value;
    }

    // The highest limit: the one that the program came with. And the highest for the runs.
    static rlim_t& most() noexcept {
        static rlim_t value = 0;
        return value;
    }
    static rlim_t& most_for_runs() noexcept {
        static rlim_t value = 0;
        return value;
    }
    // The last step, and half of the first one before that.
    static constexpr rlim_t kHalfStep = rlim_t{32} << 20U;
    static rlim_t& step() noexcept {
        static rlim_t value = kHalfStep;
        return value;
    }

    struct rlimit before_ {};
    std::new_handler handler_ = nullptr;
    std::uint64_t start_ = 0;  // what the program had taken when the limit was set
    int list_ = -1;            // of what it has taken
    // When a look last found that less than half of the room was taken.
    std::atomic<Clock::time_point> less_than_half_{Clock::time_point{}};
    std::atomic<bool> holds_{false};
#else
    void set(std::uint64_t) {}
    bool refused() noexcept { return false; }
    void widen(std::uint64_t) {}
    void narrow(std::uint64_t) {}
    void lift() noexcept {}
#endif
};

}  // namespace pineforge::hpo::cli
