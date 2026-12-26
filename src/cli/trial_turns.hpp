#pragma once

#include <condition_variable>
#include <limits>
#include <mutex>

namespace pineforge::hpo::detail {

// Trials run side by side, on threads of this program or in processes of their own, and not more at
// once than are allowed. In a process none starts beside one on a thread, which may take all the
// memory there is. One that is to run alone waits until the others have finished, and none starts
// beside it.
class TrialTurns final {
public:
    enum class Place { kThread, kProcess };
    static constexpr unsigned kAll = std::numeric_limits<unsigned>::max();

    // Holds for the turns from now on.
    void move(Place place, unsigned most) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            place_ = place;
            most_ = most;
        }
        changed_.notify_all();
    }

    class Turn final {
    public:
        Turn(TrialTurns& turns, bool alone) : turns_(turns), alone_(alone) {
            std::unique_lock<std::mutex> lock(turns_.mutex_);
            if (alone_)
                ++turns_.alone_;
            turns_.changed_.wait(lock, [&] {
                if (alone_)
                    return turns_.running_ == 0;
                return turns_.alone_ == 0 && turns_.running_ < turns_.most_ &&
                       (turns_.place_ == Place::kThread || turns_.on_threads_ == 0);
            });
            place_ = turns_.place_;
            ++turns_.running_;
            turns_.on_threads_ += place_ == Place::kThread ? 1U : 0U;
        }
        ~Turn() {
            {
                const std::lock_guard<std::mutex> lock(turns_.mutex_);
                --turns_.running_;
                turns_.on_threads_ -= place_ == Place::kThread ? 1U : 0U;
                if (alone_)
                    --turns_.alone_;
            }
            turns_.changed_.notify_all();
        }
        Turn(const Turn&) = delete;
        Turn& operator=(const Turn&) = delete;

        Place place() const noexcept { return place_; }

    private:
        TrialTurns& turns_;
        const bool alone_;
        Place place_;
    };

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    Place place_ = Place::kThread;
    unsigned most_ = kAll;
    unsigned running_ = 0;
    unsigned on_threads_ = 0;  // of those
    unsigned alone_ = 0;  // the trials that run alone or wait for it
};

}  // namespace pineforge::hpo::detail
