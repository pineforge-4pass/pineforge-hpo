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

// Ends a study by the results of its own trials: after patience_trials trials without an
// improvement, or after the first failed trial.
//
// Only ordered coordinator feedback calls observe(). The watchdog may take a
// snapshot. This mutex is never held across sampler, RunState, or output calls.
class EarlyStop final {
public:
    EarlyStop(std::uint64_t patience, bool fail_fast, bool minimize) : minimize_(minimize) {
        state_.patience_trials = patience;
        state_.fail_fast = fail_fast;
    }

    // True once the study may not propose another trial.
    bool observe(std::uint64_t trial_id, bool failed, bool feasible,
                 std::optional<double> objective) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!state_.enabled())
            return false;
        state_.drained_through_trial_id = trial_id;
        if (state_.fail_fast && failed && !state_.failed_trial_id)
            state_.failed_trial_id = trial_id;
        if (state_.patience_trials != 0 && !state_.trigger_trial_id &&
            patience_used_up(feasible, objective))
            state_.trigger_trial_id = trial_id;
        return state_.failed_trial_id || state_.trigger_trial_id;
    }

    EarlyStopSnapshot snapshot() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return state_;
    }

private:
    bool patience_used_up(bool feasible, std::optional<double> objective) {
        if (feasible && objective && std::isfinite(*objective) &&
            (!best_ || (minimize_ ? *objective < *best_ : *objective > *best_))) {
            best_ = objective;
            non_improving_ = 0;
            return false;
        }
        return best_ && ++non_improving_ == state_.patience_trials;
    }

    const bool minimize_;
    std::optional<double> best_;
    std::uint64_t non_improving_ = 0;
    EarlyStopSnapshot state_;
    mutable std::mutex mutex_;
};

}  // namespace pineforge::hpo::detail
