// A strategy library whose runs set the time zone of their process, as a compiled script with a
// "from" and a "to" date does (tests/test_time_zone_runs.py). TIMESTAMP has the words of converter
// 2.0.2 for `timestamp("America/New_York", ...)`, and EngineZone stands for the engine, which reads
// the hours of its bars under a lock of its own.
//
// Two runs that share a process meet here for certain, not by luck: one that has set New York waits
// a moment for another one that sets Tokyo, and reads its dates in Tokyo then.
//
// The net profit hangs on both dates and on every hour. Two counts of the report say where the run
// was: script_bars_processed is the most runs that were at work in its process at once, and
// magnifier_sample_ticks_total is 1 in a process of its own.
#include <pineforge/pineforge.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

// What the converter's words name beside the C library.
namespace pineforge {
inline std::string normalize_timezone_for_posix(const std::string& zone) {
    return zone;
}
namespace native_calendar {
inline bool timezone_accepted(const std::string&) {
    return true;
}
}  // namespace native_calendar
}  // namespace pineforge
#define _PF_TIMEZONE_STOP(function, zone, english) std::abort()

namespace {

const ::pid_t loaded_in = ::getpid();
std::atomic<int> at_work{0};
std::atomic<int> reading_dates{0};  // runs that have set New York and haven't read yet
std::atomic<int> in_tokyo{0};

// With PFH_TEST_NO_PROCESSES the keeper of the runs' processes gets none for them, from the first
// one on. Only a user without privileges is held to it.
void allow_no_process() {
    const ::rlimit none{0, 0};
    ::setrlimit(RLIMIT_NPROC, &none);
}
const int in_each_new_process = std::getenv("PFH_TEST_NO_PROCESSES") == nullptr
                                    ? 0
                                    : ::pthread_atfork(nullptr, nullptr, allow_no_process);

template <class Condition>
void wait_a_moment(Condition done) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
    while (!done() && std::chrono::steady_clock::now() < end)
        std::this_thread::yield();
}

std::time_t read_beside_another_run(std::tm* date) {
    ++reading_dates;
    wait_a_moment([] { return in_tokyo != 0; });
    const auto time = std::mktime(date);
    --reading_dates;
    return time;
}

class EngineZone {
public:
    explicit EngineZone(const char* zone) : only_(lock()) {
        if (const char* old = std::getenv("TZ"))
            old_ = old;
        ::setenv("TZ", zone, 1);
        ::tzset();
        ++in_tokyo;
        wait_a_moment([] { return reading_dates == 0; });
    }
    ~EngineZone() {
        --in_tokyo;
        if (old_.empty())
            ::unsetenv("TZ");
        else
            ::setenv("TZ", old_.c_str(), 1);
        ::tzset();
    }
    EngineZone(const EngineZone&) = delete;
    EngineZone& operator=(const EngineZone&) = delete;

    static int hour(std::int64_t time_ms) {
        const EngineZone tokyo("Asia/Tokyo");
        const std::time_t seconds = time_ms / 1000;
        std::tm local{};
        ::localtime_r(&seconds, &local);
        return local.tm_hour;
    }

private:
    static std::mutex& lock() {
        static std::mutex engine;
        return engine;
    }
    const std::lock_guard<std::mutex> only_;
    std::string old_;
};

}  // namespace

// The converter's words, with `mktime` as the place where two runs meet.
// clang-format off
#define mktime read_beside_another_run
#define TIMESTAMP(YEAR, MONTH, DAY, HOUR, MINUTE)                                                  \
    [&]() -> int64_t {                                                                             \
        std::string _tz =                                                                          \
            pineforge::normalize_timezone_for_posix((std::string("America/New_York")));            \
        int _yr = (YEAR); int _mo = (MONTH); int _dy = (DAY); int _hr = (HOUR);                    \
        int _min = (MINUTE); int _sc = (0);                                                        \
        static thread_local std::string _last_tz;                                                  \
        static thread_local int _last_yr = -1, _last_mo = -1, _last_dy = -1, _last_hr = -1,        \
                                _last_min = -1, _last_sc = -1;                                     \
        static thread_local int64_t _last_res = -1;                                                \
        if (_last_res != -1 && _last_tz == _tz && _last_yr == _yr && _last_mo == _mo &&            \
            _last_dy == _dy && _last_hr == _hr && _last_min == _min && _last_sc == _sc) {          \
            return _last_res;                                                                      \
        }                                                                                          \
        struct tm t = {};                                                                          \
        t.tm_year = _yr - 1900; t.tm_mon = _mo - 1; t.tm_mday = _dy; t.tm_hour = _hr;              \
        t.tm_min = _min; t.tm_sec = _sc; t.tm_isdst = -1;                                          \
        int64_t _res;                                                                              \
        if (_tz.empty() || _tz == "UTC" || _tz == "Etc/UTC") {                                     \
            _res = (int64_t)timegm(&t) * 1000;                                                     \
        } else if (!pineforge::native_calendar::timezone_accepted(_tz)) {                          \
            _PF_TIMEZONE_STOP("timestamp", _tz.c_str(), "");                                       \
        } else {                                                                                   \
            static std::mutex _pf_ts_mu;                                                           \
            std::lock_guard<std::mutex> _pf_ts_mu_lock(_pf_ts_mu);                                 \
            const char* _old = std::getenv("TZ");                                                  \
            std::string _old_tz = _old ? _old : "";                                                \
            bool _had_old = (_old != nullptr);                                                     \
            ::setenv("TZ", _tz.c_str(), 1); ::tzset();                                             \
            _res = (int64_t)mktime(&t) * 1000;                                                     \
            if (_had_old) { ::setenv("TZ", _old_tz.c_str(), 1); }                                  \
            else { ::unsetenv("TZ"); }                                                             \
            ::tzset();                                                                             \
        }                                                                                          \
        _last_tz = _tz; _last_yr = _yr; _last_mo = _mo; _last_dy = _dy; _last_hr = _hr;            \
        _last_min = _min; _last_sc = _sc; _last_res = _res;                                        \
        return _res;                                                                               \
    }()
// clang-format on

// Named as the converter names it, so that its lock stands among the library's names as in a
// compiled script.
class GeneratedStrategy {
public:
    void on_source_bar(const pf_bar_t& bar) {
        start = TIMESTAMP(2024, 1, 3, 9, 30);
        end = TIMESTAMP(2024, 1, 8, 16, 0);
        const int hour = EngineZone::hour(bar.timestamp);
        if (bar.timestamp >= start && bar.timestamp < end)
            profit += std::atoi(inputs["Length"].c_str()) * (hour % 5) + bar.close;
    }

    std::map<std::string, std::string> inputs;
    std::int64_t start = 0;
    std::int64_t end = 0;
    double profit = 0.0;
};

namespace {

GeneratedStrategy& at(pf_strategy_t strategy) {
    return *static_cast<GeneratedStrategy*>(strategy);
}

}  // namespace

extern "C" {

PF_API int pf_abi_version() { return PF_ABI_VERSION; }
PF_API pf_strategy_t strategy_create(const char*) { return new GeneratedStrategy(); }
PF_API void strategy_free(pf_strategy_t strategy) { delete &at(strategy); }
PF_API void strategy_set_input(pf_strategy_t strategy, const char* name, const char* value) {
    at(strategy).inputs[name] = value;
}
PF_API void strategy_set_override(pf_strategy_t, const char*, const char*) {}
PF_API const char* strategy_get_last_error(pf_strategy_t) { return ""; }
PF_API void run_backtest_full(pf_strategy_t handle, pf_bar_t* bars, int count, const char*,
                              const char*, int, int, pf_magnifier_distribution_t,
                              pf_report_t* report) {
    auto& strategy = at(handle);
    int most = ++at_work;
    if (const auto pause = strategy.inputs.find("Pause"); pause != strategy.inputs.end())
        std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(pause->second.c_str())));
    for (int bar = 0; bar < count; ++bar) {
        strategy.on_source_bar(bars[bar]);
        most = std::max(most, at_work.load());
    }
    --at_work;
    report->net_profit = strategy.profit;
    report->input_bars_processed = count;
    report->script_bars_processed = most;
    report->magnifier_sample_ticks_total = ::getpid() != loaded_in;
}
PF_API void report_free(pf_report_t*) {}

}  // extern "C"
