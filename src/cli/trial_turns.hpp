#pragma once

#include <condition_variable>
#include <mutex>

namespace pineforge::hpo::detail {

// Trials run side by side. One that is to run alone waits until the others have finished, and
// none starts beside it.
class TrialTurns final {
public:
    class Turn final {
    public:
        Turn(TrialTurns& turns, bool alone) : turns_(turns), alone_(alone) {
            std::unique_lock<std::mutex> lock(turns_.mutex_);
            if (alone_)
                ++turns_.alone_;
            turns_.changed_.wait(lock, [&] {
                return alone_ ? turns_.running_ == 0 : turns_.alone_ == 0;
            });
            ++turns_.running_;
        }
        ~Turn() {
            {
                const std::lock_guard<std::mutex> lock(turns_.mutex_);
                --turns_.running_;
                if (alone_)
                    --turns_.alone_;
            }
            turns_.changed_.notify_all();
        }
        Turn(const Turn&) = delete;
        Turn& operator=(const Turn&) = delete;

    private:
        TrialTurns& turns_;
        const bool alone_;
    };

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    unsigned running_ = 0;
    unsigned alone_ = 0;  // the trials that run alone or wait for it
};

}  // namespace pineforge::hpo::detail
