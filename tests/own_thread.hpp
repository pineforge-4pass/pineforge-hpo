#pragma once

#include <condition_variable>
#include <mutex>
#include <thread>

// A strategy library with one of these has a thread of its own from its loading to its end. The
// runner keeps the runs of such a library on its threads, all in one process.
class OwnThread {
public:
    OwnThread() : thread_([this] {
        std::unique_lock<std::mutex> lock(mutex_);
        ended_.wait(lock, [this] { return end_; });
    }) {}
    ~OwnThread() {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            end_ = true;
        }
        ended_.notify_all();
        thread_.join();
    }

private:
    std::mutex mutex_;
    std::condition_variable ended_;
    bool end_ = false;
    std::thread thread_;  // last: it begins when all above is there
};
