#pragma once

#include "failure_json.hpp"
#include "program_limit.hpp"
#include "run_memory.hpp"
#include "say.hpp"
#include "study.hpp"
#include "trial_turns.hpp"
#include "worker_processes.hpp"

#include <pineforge/hpo/jailed_profile.hpp>
#include <pineforge/hpo/trial_executor.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <sys/wait.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

// What every run of a strategy gets of the memory that is free, whichever loop starts it.
namespace pineforge::hpo::cli {

// The codes with which the engine ends a run when the room for its files runs out.
inline bool ended_for_files(const detail::FailureDetails& failure) {
    return failure.code == "scratch_io_failed" || failure.code == "report_sink_failed" ||
           failure.code == "run_resource_quota_exceeded";
}

// The same, or when memory does.
inline bool ended_for_room(const detail::FailureDetails& failure) {
    return failure.code == "out_of_memory" || ended_for_files(failure);
}

inline bool ended_for_room(const std::exception& error) {
    return dynamic_cast<const std::bad_alloc*>(&error) != nullptr ||
           ended_for_room(detail::exception_failure(error));
}

// What a run's process says by its end, where it has ended in place of an answer.
struct EndedProcess {
    std::string error;
    detail::FailureDetails failure;
    bool out_of_room = false;
    bool killed = false;  // by the system, which can do so for the sake of another program
};

inline EndedProcess ended_process(int status) {
    const bool killed = WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    if (killed || (WIFEXITED(status) && WEXITSTATUS(status) == detail::WorkerProcesses::kNoRoom))
        return {"the process of this run was ended, most often because memory ran out",
                {"out_of_memory", "{}", "engine"}, true, killed};
    return {"the strategy library ended the process of its run, " +
                (WIFSIGNALED(status) ? "signal " + std::to_string(WTERMSIG(status)) + " (" +
                                           ::strsignal(WTERMSIG(status)) + ")"
                                     : "exit code " + std::to_string(WEXITSTATUS(status))),
            {"engine_unclassified_error", "{}", "engine"}, false, false};
}

// How many trials of a study can run at the same time.
inline unsigned workers_of(const PreparedStudy& study) {
    const Options& options = study.options;
    std::uint64_t trials = options.max_trials;
    if (trials == 0)  // Sobol can draw a point of a finite space twice, so its size is no limit
        trials = options.sampler == "sobol" ? options.workers
                                            : study.finite_cardinality.value_or(options.workers);
    return static_cast<unsigned>(std::min<std::uint64_t>(options.workers, trials));
}

// The runs of `workers` workers at the engine's usual sizes can need more memory together than
// there is. Each gets an equal part of what is free then, unless the user set a limit. A jail has
// its own share.
class RunRoom final {
public:
    // One executor for a run beside those of all other workers, one for a run beside the others
    // in processes of their own, and one for a run beside none, which has the memory of all.
    struct Executors {
        TrialExecutor beside_others;
        TrialExecutor in_process;
        TrialExecutor alone;
    };

    // Looks once at what is free and at what the runs of these executors need. `options` and
    // `executors` have to outlive the room.
    RunRoom(const Options& options, unsigned workers, const std::vector<TrialExecutor>& executors)
        : options_(options), executors_(executors), workers_(std::max(1U, workers)),
          free_bytes_(detail::jailed_profile_requested() ? std::nullopt : detail::free_memory()) {
        std::uint64_t outside = 0;
        for (const auto& executor : executors) {
            plans_.push_back(free_bytes_ ? executor.memory_plan(options.strategy_overrides)
                                         : std::nullopt);
            if (plans_.back())
                outside = std::max(outside, plans_.back()->outside);
        }
        processes_ = static_cast<unsigned>(
            std::clamp<std::uint64_t>(whole() / (outside + kLeast), 1, workers_));
    }

    Executors executors(std::size_t index) const {
        return {limited(index, workers_), limited(index, processes_), limited(index, 1)};
    }

    // Whether the system says what is free, so that a run in a process can have its part of it.
    bool known() const noexcept { return free_bytes_.has_value(); }

    // What all runs may take together. One part in sixteen stays free, for the system's own
    // tables and pages on their way out.
    std::uint64_t whole() const noexcept {
        const auto free = free_bytes_.value_or(0);
        return free - free / 16;
    }

    // How many runs in processes find a part of that in which a run can live.
    unsigned processes() const noexcept { return processes_; }

    // What each of so many runs in processes may take.
    std::uint64_t part(unsigned runs) const noexcept {
        return std::max(kLeast, whole() / runs - std::min(whole() / runs, kProcess));
    }

    // Says on standard error what became of the user's limit, unless it holds as it was given.
    // Once is enough for a command that runs several studies.
    void note_limit(const TrialExecutor& beside_others) const {
        const auto& holds = beside_others.configuration().memory_limit;
        if (!options_.memory_limit || holds == options_.memory_limit)
            return;
        static std::once_flag said;
        std::call_once(said, [&] {
            if (!holds)
                say("PINEFORGE_MEMORY_LIMIT_BYTES has no effect: the engine of this strategy "
                    "library can't limit the memory of a run");
            else
                say("PINEFORGE_MEMORY_LIMIT_BYTES is " + std::to_string(*options_.memory_limit) +
                    ", and the smallest limit of a run is " + std::to_string(*holds) +
                    " bytes: that one holds");
        });
    }

private:
    // In less than this the engine can't keep a run going: it frees so much behind each run.
    static constexpr std::uint64_t kLeast = std::uint64_t{32} << 20U;
    // What the system and the libraries take for a process itself.
    static constexpr std::uint64_t kProcess = std::uint64_t{4} << 20U;

    TrialExecutor limited(std::size_t index, unsigned runs) const {
        const auto& executor = executors_.at(index);
        const auto& plan = plans_.at(index);
        auto limit = options_.memory_limit;
        if (limit) {  // for a run beside others; alone it has the parts of all
            const std::uint64_t parts = runs == 1 ? workers_ : 1;
            limit = std::min(*limit, std::numeric_limits<std::uint64_t>::max() / parts) * parts;
        } else if (plan) {
            limit = detail::store_share(*free_bytes_, runs, *plan);
        }
        if (!limit)
            return executor;
        try {
            return executor.with_memory_limit(*limit);
        } catch (const std::exception&) {
            return executor;  // a library of an older engine: its runs stay as they were
        }
    }

    const Options& options_;
    const std::vector<TrialExecutor>& executors_;
    const unsigned workers_;
    const std::optional<std::uint64_t> free_bytes_;
    std::vector<std::optional<RunMemoryPlan>> plans_;
    unsigned processes_ = 1;
};

// Where the process's own limit is small for all runs, the workers share one heap: what one run
// gives back, another can take. With a heap for each thread a run alone would get none of it. To
// be called before the first worker starts.
inline void share_heap_if_short(unsigned workers) {
#ifdef __GLIBC__
    if (!detail::jailed_profile_requested() &&
        detail::short_of_memory(detail::left_by_own_limit(), workers))
        mallopt(M_ARENA_MAX, 1);
#else
    static_cast<void>(workers);
#endif
}

// A run gives its memory back at its end, and the next one on that thread takes the same pages
// again, each with a fault: up to a fifth of the time of the shortest runs. So where there is
// plenty for every worker, its thread keeps up to 64 MiB. To be called like the one above. The
// processes have split off by then and go on as before: a run there is too long to feel it.
inline void keep_heap_if_ample(const RunRoom& room, unsigned workers) {
#ifdef __GLIBC__
    constexpr int kKept = 64 << 20;
    if (!room.known() || room.whole() / std::max(1U, workers) < std::uint64_t{4} * kKept)
        return;
    // Both are the most that glibc comes to by itself. It does so only behind a large block, and
    // to set one of the two ends its own choice of the other.
    mallopt(M_TRIM_THRESHOLD, kKept);
    mallopt(M_MMAP_THRESHOLD, kKept / 2);
#else
    static_cast<void>(room);
    static_cast<void>(workers);
#endif
}

// What ended runs gave back goes to the system, so that it is free for the next one.
inline void release_free_heap() {
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

// Where the runs of a study take place. In a process of its own a run takes no more memory than
// its part: what its lists need beyond that, the engine puts into files. And what ends the process
// ends that run alone. On a thread of this program a run that takes half a millisecond is faster,
// by up to a fifth. So a study begins in processes. When the last runs, as many as there are
// workers, were short, and all of them would fit into memory four times over, it goes on with
// threads, under a limit on the memory of the program: all that is free, without the parts of the
// runs that are still in processes. A run that finds no room on a thread after all brings the study
// back into processes, and there it stays. The runs that end on threads behind it begin again there,
// too. A study whose runs can't share a process (time_zone_runs.hpp) never leaves them, however
// short its runs are.
class RunPlaces final {
public:
    using Place = detail::TrialTurns::Place;
    using Duration = std::chrono::steady_clock::duration;

    // Without processes every run is on a thread, and the program gets no limit. Runs that can't
    // share a process come one after the other then.
    RunPlaces(const RunRoom& room, unsigned workers, bool processes, bool can_share)
        : room_(room), workers_(workers), can_share_(can_share), processes_(processes),
          stays_(!can_share) {
        go(processes_ ? Place::kProcess : Place::kThread);
    }

    detail::TrialTurns& turns() noexcept { return turns_; }

    // What the run may take that begins in a process now.
    std::uint64_t begin_in_process(bool alone) {
        const std::lock_guard<std::mutex> lock(mutex_);
        ++in_processes_;
        if (place_ == Place::kThread)  // the study has gone over since this run got its turn
            limit_.narrow(part());
        return alone ? room_.part(1) : part();
    }

    // A run in a process has ended; `peak` is the most that its worker has taken so far. True where
    // the study goes on with threads, so that its worker can go.
    bool ended_in_process(std::uint64_t peak, Duration took) {
        const std::lock_guard<std::mutex> lock(mutex_);
        leave_process();
        if (place_ == Place::kThread)
            return true;
        peak_ = std::max(peak_, peak);
        if (peak_ > part())
            note_short();
        took_ += took;
        if (stays_ || ++ended_ < workers_)
            return false;
        const bool fast = std::exchange(took_, Duration{}) < kShort * std::exchange(ended_, 0U);
        if (!fast || peak_ > room_.whole() / workers_ / 4) {
            if (room_.processes() < workers_)
                note_short();
            return false;
        }
        limit_.set(room_.whole() - std::min(room_.whole(), in_processes_ * part()));
        go(Place::kThread);
        return true;
    }

    // Something has ended a run's process, and may do so again: from now on each has one.
    void lost_process(bool for_room) {
        const std::lock_guard<std::mutex> lock(mutex_);
        leave_process();
        stay(for_room);
    }

    // Behind a run on a thread: whether its result doesn't count, since memory was short then.
    bool refused() noexcept { return limit_.refused(); }

    // A run on a thread found no room: from now on each has a process. False where the system
    // gives none.
    bool found_no_room() {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (processes_)
            stay(true);
        return processes_;
    }

    // The system gives no process for the run that has just begun, nor for any other.
    void no_process() {
        const std::lock_guard<std::mutex> lock(mutex_);
        leave_process();
        processes_ = false;
        limit_.lift();
        go(Place::kThread);
    }

    // No run follows.
    void finish() {
        const std::lock_guard<std::mutex> lock(mutex_);
        limit_.lift();
    }

private:
    // In a run of this length a process costs less than one part in a hundred.
    static constexpr Duration kShort = std::chrono::milliseconds(20);

    // What each run in a process may take beside the others.
    std::uint64_t part() const noexcept { return room_.part(room_.processes()); }

    void leave_process() {
        --in_processes_;
        if (place_ == Place::kThread)
            limit_.widen(part());
    }

    void stay(bool for_room) {
        stays_ = true;
        if (for_room)
            note_short();
        if (place_ == Place::kThread)
            go(Place::kProcess);
    }

    void go(Place place) {
        place_ = place;
        turns_.move(place, place == Place::kProcess ? room_.processes()
                           : can_share_             ? detail::TrialTurns::kAll
                                                    : 1U);
    }

    // Once is enough for a command that runs several studies.
    void note_short() {
        static std::atomic<bool> noted{false};
        if (noted.exchange(true))
            return;
        say("memory is short. Trials run at most " + std::to_string(room_.processes()) +
            " at a time, each with " + std::to_string(part() >> 20U) +
            " MiB. What one needs beyond that goes to files" +
            (workers_ > 1 ? ", or it runs again alone" : "") +
            ". The results stay the same, but the study takes longer; with more memory" +
            (workers_ > 1 ? " or fewer workers" : "") + " it is faster");
    }

    const RunRoom& room_;
    const unsigned workers_;
    const bool can_share_;
    detail::TrialTurns turns_;
    std::mutex mutex_;  // for all below
    bool processes_;
    Place place_ = Place::kThread;
    bool stays_;  // no run goes over to a thread any more
    unsigned in_processes_ = 0;  // the runs that are there now
    std::uint64_t peak_ = 0;
    Duration took_{};
    unsigned ended_ = 0;
    ProgramLimit limit_;
};

}  // namespace pineforge::hpo::cli
