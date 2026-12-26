#pragma once

#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>

namespace pineforge::hpo::detail {

struct EarlyStopSnapshot {
    std::uint64_t patience_trials = 0;  // 0: patience is off
    bool fail_fast = false;
    std::optional<std::uint64_t> trigger_trial_id;  // the trial that used up the patience
    std::optional<std::uint64_t> failed_trial_id;   // the first failed trial, with fail_fast
    std::optional<std::uint64_t> drained_through_trial_id;

    bool enabled() const noexcept { return patience_trials != 0 || fail_fast; }
};

// How far the patience has got. A study that is made in parts hands it from one to the next. It
// is counted without a patience too, since a later part may have one.
struct Patience {
    std::optional<double> best;
    std::uint64_t non_improving = 0;  // trials since the best one
    std::uint64_t counted_from = 0;   // a smaller id can be the best one, but isn't counted
};

// Ends a study by the results of its own trials: after patience_trials trials without an
// improvement, or after the first failed trial.
//
// Only ordered coordinator feedback calls observe(). The watchdog may take a
// snapshot. This mutex is never held across sampler, RunState, or output calls.
class EarlyStop final {
public:
    EarlyStop(std::uint64_t patience, bool fail_fast, bool minimize, Patience before = {})
        : minimize_(minimize), patience_(before) {
        state_.patience_trials = patience;
        state_.fail_fast = fail_fast;
    }

    // True once the study may not propose another trial.
    bool observe(std::uint64_t trial_id, bool failed, bool feasible,
                 std::optional<double> objective) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const bool used_up = patience_used_up(trial_id, feasible, objective);
        if (!state_.enabled())
            return false;
        state_.drained_through_trial_id = trial_id;
        if (state_.fail_fast && failed && !state_.failed_trial_id)
            state_.failed_trial_id = trial_id;
        if (used_up && !state_.trigger_trial_id)
            state_.trigger_trial_id = trial_id;
        return state_.failed_trial_id || state_.trigger_trial_id;
    }

    EarlyStopSnapshot snapshot() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return state_;
    }

    Patience patience() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return patience_;
    }

private:
    bool patience_used_up(std::uint64_t trial_id, bool feasible, std::optional<double> objective) {
        if (feasible && objective && std::isfinite(*objective) &&
            (!patience_.best ||
             (minimize_ ? *objective < *patience_.best : *objective > *patience_.best))) {
            patience_.best = objective;
            patience_.non_improving = 0;
            return false;
        }
        if (!patience_.best || trial_id < patience_.counted_from)
            return false;
        ++patience_.non_improving;
        // More than that is there if an earlier part of the study had a longer patience.
        return state_.patience_trials != 0 && patience_.non_improving >= state_.patience_trials;
    }

    const bool minimize_;
    Patience patience_;
    EarlyStopSnapshot state_;
    mutable std::mutex mutex_;
};

}  // namespace pineforge::hpo::detail
