#pragma once

#include "failure_json.hpp"
#include "run_memory.hpp"
#include "study.hpp"

#include <pineforge/hpo/jailed_profile.hpp>
#include <pineforge/hpo/trial_executor.hpp>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <new>
#include <optional>

#ifdef __GLIBC__
#include <malloc.h>
#endif

// What every run of a strategy gets of the memory that is free, whichever loop starts it.
namespace pineforge::hpo::cli {

// The codes with which the engine ends a run when memory or the room for its files runs out.
inline bool ended_for_room(const detail::FailureDetails& failure) {
    return failure.code == "out_of_memory" || failure.code == "scratch_io_failed" ||
           failure.code == "report_sink_failed" || failure.code == "run_resource_quota_exceeded";
}

inline bool ended_for_room(const std::exception& error) {
    return dynamic_cast<const std::bad_alloc*>(&error) != nullptr ||
           ended_for_room(detail::exception_failure(error));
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
    // One executor for a run beside those of all other workers, and one for the same run when no
    // other goes on: that one has the memory of all.
    struct Executors {
        TrialExecutor beside_others;
        TrialExecutor alone;
    };

    // Looks at once at what is free. `options` has to outlive the room.
    RunRoom(const Options& options, unsigned workers)
        : options_(options), workers_(std::max(1U, workers)),
          free_bytes_(options.memory_limit || detail::jailed_profile_requested()
                          ? std::nullopt : detail::free_memory()) {}

    Executors executors(const TrialExecutor& executor) const {
        const auto plan = plan_of(executor);
        return {limited(executor, plan, workers_), limited(executor, plan, 1)};
    }

    TrialExecutor alone(const TrialExecutor& executor) const {
        return limited(executor, plan_of(executor), 1);
    }

    // Says on standard error what became of the user's limit, unless it holds as it was given.
    void note_limit(const TrialExecutor& beside_others) const {
        const auto& holds = beside_others.configuration().memory_limit;
        if (options_.memory_limit && !holds)
            std::cerr << "pineforge-hpo-native: PINEFORGE_MEMORY_LIMIT_BYTES has no effect: the "
                         "engine of this strategy library can't limit the memory of a run\n";
        else if (options_.memory_limit && holds != options_.memory_limit)
            std::cerr << "pineforge-hpo-native: PINEFORGE_MEMORY_LIMIT_BYTES is "
                      << *options_.memory_limit << ", and the smallest limit of a run is "
                      << *holds << " bytes: that one holds\n";
    }

private:
    std::optional<RunMemoryPlan> plan_of(const TrialExecutor& executor) const {
        return free_bytes_ ? executor.memory_plan(options_.strategy_overrides) : std::nullopt;
    }

    TrialExecutor limited(const TrialExecutor& executor, const std::optional<RunMemoryPlan>& plan,
                          unsigned runs) const {
        auto limit = options_.memory_limit;
        if (limit) {  // for a run beside those of all other workers; alone it has their parts
            const std::uint64_t parts = workers_ / runs;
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
    const unsigned workers_;
    const std::optional<std::uint64_t> free_bytes_;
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

// What ended runs gave back goes to the system, so that it is free for the next one.
inline void release_free_heap() {
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

}  // namespace pineforge::hpo::cli
