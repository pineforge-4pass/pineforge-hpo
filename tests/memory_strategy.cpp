// A strategy library for studies that run short of memory (tests/test_memory_room.py) and for runs
// in processes of their own (tests/test_worker_processes.py). Its runs end with the engine's own
// codes, and their net profit says what reached them.
#include <pineforge/memory_plan.h>
#include <pineforge/pineforge.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <map>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

namespace {

// As in the engine: a smaller limit for all stores is refused, and the refusal names this one.
constexpr std::uint64_t kSmallestLimit = 437'664;
// What tests/test_memory_room.py gives as the user's limit.
constexpr std::uint64_t kUsersLimit = 50'000'000;
constexpr int kBest = 3;

struct Strategy {
    std::map<std::string, std::string> inputs;
    std::uint64_t limit = 0;
    const pf_bar_t* other_bars = nullptr;
    std::string error;
    std::string code;
    std::string arguments = "{}";
    std::vector<std::string> texts;
    std::vector<std::string> names;

    ~Strategy() {
        while (!names.empty())  // the last ones first
            names.pop_back();
    }
    void fail(const char* failure, const char* text) {
        code = failure;
        error = text;
    }
};

Strategy& at(pf_strategy_t strategy) {
    return *static_cast<Strategy*>(strategy);
}

// The runs know of each other, also those in processes of their own: these pages belong to all
// processes that split off from the one that loaded this library.
struct Study {
    const ::pid_t process = ::getpid();
    std::atomic<int> running{0};
    std::array<std::atomic<int>, 128> attempts{};
    std::atomic<int> failed{0};
    std::atomic<bool> best_has_ended{false};
    std::atomic<bool> memory_is_full{false};
    // The process of the first run.
    std::atomic<::pid_t> first_process{0};
    // Where the first run found the lent bars.
    std::atomic<const pf_bar_t*> first_place{nullptr};
};
Study& study = *new (::mmap(nullptr, sizeof(Study), PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS, -1, 0)) Study;

template <typename Condition>
bool wait_until(int milliseconds, Condition condition) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!condition()) {
        if (std::chrono::steady_clock::now() > end)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// The best settings need all the memory. The first run of theirs has a later one beside it, and
// one that shares the user's limit is not alone either.
void need_all_the_memory(Strategy& strategy, int length, int attempt) {
    if (length > kBest)
        wait_until(20'000, [] { return study.best_has_ended.load(); });
    // While this one runs, the best settings wait to run alone. The test can end the study then, by
    // a signal or by a run of so many milliseconds.
    if (const char* const stop = std::getenv("PFH_TEST_STOP"); stop && length == kBest + 1) {
        const int pause = std::atoi(stop);
        if (pause == 0)
            ::kill(study.process, SIGTERM);
        // This run can have a process of its own, so the study's needs a moment to meet the signal.
        std::this_thread::sleep_for(std::chrono::milliseconds(pause != 0 ? pause : 300));
    }
    if (length != kBest)
        return;
    const auto later_one = [] {
        return std::any_of(study.attempts.begin() + kBest + 1, study.attempts.end(),
                           [](const auto& runs) { return runs > 0; });
    };
    const bool company = attempt == 1 ? wait_until(20'000, later_one)
                                      : wait_until(300, [] { return study.running > 1; });
    if (company || strategy.limit == kUsersLimit)
        strategy.fail("out_of_memory", "std::bad_alloc");
    study.best_has_ended = true;
}

// Two trials lack memory together, and each takes two seconds when it runs alone.
void take_long_alone(Strategy& strategy, int length, int attempt) {
    if (length <= 2 && attempt == 1) {
        wait_until(20'000, [] { return study.attempts[1] > 0 && study.attempts[2] > 0; });
        strategy.fail("out_of_memory", "std::bad_alloc");
        ++study.failed;
    } else if (length <= 2) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
    } else if (length == 3) {
        // When this one ends, both wait for their turn, and its worker takes the next trial.
        wait_until(20'000, [] { return study.failed == 2; });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
}

// Ends the process of its run, in one of four ways.
void end_the_process(int length) {
    if (length == 2)
        std::abort();
    if (length == 3) {
        std::signal(SIGSEGV, SIG_DFL);
        std::raise(SIGSEGV);
    }
    if (length == 4)
        std::_Exit(3);
    if (length == 5)
        throw 42;
}

// Keeps 64 MiB of texts to the end, as the lists of a script do. The thread's own cache in malloc
// holds on to the last names, which lie behind the texts, so no heap of its own becomes empty. The
// first runs of `together` trials wait for each other.
void keep_texts(Strategy& strategy, int attempt, int together) {
    if (attempt == 1)
        wait_until(20'000, [&] { return study.running == together; });
    try {
        for (int number = 0; number < 44'000; ++number) {
            strategy.texts.emplace_back(1'500, 'x');
            if (number % 100 == 0)
                strategy.names.emplace_back(100, 'x');
        }
    } catch (const std::bad_alloc&) {
        strategy.fail("out_of_memory", "std::bad_alloc");
    }
}

// Asks for a little memory again and again until others have filled it, and a while longer. False
// when it was refused once.
bool ask_for_little() {
    constexpr std::size_t bytes = 65'536;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    for (int behind = 0; behind < 100 && std::chrono::steady_clock::now() < end;) {
        void* const found = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (found == MAP_FAILED)
            return false;
        ::munmap(found, bytes);
        if (study.memory_is_full) {
            ++behind;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    return true;
}

}  // namespace

extern "C" {

PF_API int pf_abi_version() { return PF_ABI_VERSION; }
PF_API pf_strategy_t strategy_create(const char*) { return new Strategy(); }
PF_API void strategy_free(pf_strategy_t strategy) { delete static_cast<Strategy*>(strategy); }
PF_API void strategy_set_input(pf_strategy_t strategy, const char* name, const char* value) {
    at(strategy).inputs[name] = value;
}
PF_API void strategy_set_override(pf_strategy_t, const char*, const char*) {}
PF_API const char* strategy_get_last_error(pf_strategy_t strategy) {
    return at(strategy).error.c_str();
}
PF_API const char* strategy_get_last_error_code(pf_strategy_t strategy) {
    return at(strategy).code.c_str();
}
PF_API const char* strategy_get_last_error_args(pf_strategy_t strategy) {
    return at(strategy).arguments.c_str();
}
PF_API int strategy_set_symbol_facts(pf_strategy_t, const char*, const char*, const char*) {
    return 0;
}
PF_API int strategy_set_symbol_feed(pf_strategy_t, const char*, const char*, const pf_bar_t*,
                                    const int64_t*, int) {
    return 0;  // a copy: the run finds no lent bars
}
PF_API int strategy_set_symbol_feed_borrowed_v1(pf_strategy_t strategy, const char*, const char*,
                                                const pf_bar_t* bars, const int64_t*, int) {
    at(strategy).other_bars = bars;
    return 0;
}

PF_API int strategy_set_cache_policy_v1(pf_strategy_t strategy, const pf_cache_policy_v1* policy) {
    if (policy->struct_size != sizeof(*policy) || policy->version != 1 ||
        policy->entry_count != 1 || policy->entries->kind != PF_CACHE_KIND_TOTAL_MEMORY)
        return -1;
    const auto bytes = policy->entries->capacity_bytes;
    if (std::getenv("PFH_TEST_OLDER_ENGINE")) {
        at(strategy).fail("setting_rejected", "unknown cache kind");
        return -1;
    }
    if (bytes < kSmallestLimit) {
        at(strategy).fail("setting_rejected", "total memory below required bytes");
        at(strategy).arguments =
            "{\"input\":\"cache_policy\",\"minimum_bytes\":\"437664\","
            "\"reason\":\"value_below_minimum\"}";
        return -1;
    }
    at(strategy).limit = bytes;
    return 0;
}

// The usual sizes of the stores come from the test. Without them the library can't say.
PF_API int strategy_memory_plan_v1(pf_strategy_t, const pf_memory_plan_input_v1* input,
                                   pf_memory_plan_v1* plan) {
    const char* const stores = std::getenv("PFH_TEST_STORE_BYTES");
    if (!stores || input->struct_size != sizeof(*input) || input->chart_bars != 2)
        return -1;
    plan->store_minimum_bytes = kSmallestLimit;
    plan->store_bytes = std::strtoull(stores, nullptr, 10);
    return 0;
}

PF_API void run_backtest_full(pf_strategy_t handle, pf_bar_t*, int bars, const char*, const char*,
                              int, int, pf_magnifier_distribution_t, pf_report_t* report) {
    struct Busy {
        Busy() { ++study.running; }
        ~Busy() { --study.running; }
    } const busy;
    auto& strategy = at(handle);
    const int length = std::atoi(strategy.inputs["Length"].c_str());
    const int attempt = ++study.attempts[static_cast<std::size_t>(length)];
    const auto& test = strategy.inputs["Case"];
    const bool in_process = ::getpid() != study.process;
    report->net_profit = length == kBest ? 100.0 : length;
    report->input_bars_processed = bars;
    if (test == "beside") {
        need_all_the_memory(strategy, length, attempt);
        if (length == kBest)  // the run alone also tells its limit
            report->net_profit += static_cast<double>(strategy.limit);
    } else if (test == "waits") {
        take_long_alone(strategy, length, attempt);
    } else if (test == "refused") {
        keep_texts(strategy, attempt, 8);
    } else if (test == "ends") {
        // Runs of this length stay in processes.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        end_the_process(length);
    } else if (test == "short") {
        report->net_profit = in_process;
    } else if (test == "texts") {
        // About 4 MiB, which the run gives back at its end.
        for (int number = 0; number < 2'800; ++number)
            strategy.texts.emplace_back(1'500, 'x');
    } else if (test == "long") {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        report->net_profit = in_process;
    } else if (test == "later") {
        // The 32 first runs are short. The next eight need more together than there is.
        if (length > 32 && length <= 40)
            keep_texts(strategy, attempt, 8);
        report->net_profit = in_process;
    } else if (test == "quiet") {
        // As "later", and beside the eight are eight that want little. One that is refused says
        // nothing and gives another number, as C code can: libc's local time is UTC then.
        if (length > 32 && length <= 40) {
            keep_texts(strategy, attempt, 16);
            if (attempt == 1 && !strategy.code.empty()) {
                study.memory_is_full = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        } else if (length > 40 && length <= 48 && attempt == 1) {
            wait_until(20'000, [] { return study.running == 16; });
            if (!ask_for_little())
                report->net_profit = -1.0;
        }
    } else if (test == "gone") {
        // The second run ends the process of the first one, which has nothing to do then.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (length == 1) {
            study.first_process = ::getpid();
        } else if (length == 2) {
            wait_until(20'000, [] { return study.first_process != 0 && study.running == 1; });
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            ::kill(study.first_process, SIGKILL);
        }
    } else if (test == "struck") {
        // Somebody else ends the process of the second run, once.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (length == 2 && attempt == 1)
            ::kill(::getpid(), SIGKILL);
    } else if (test == "busy") {
        // 50 ms of the processor's time
        for (const auto end = std::clock() + CLOCKS_PER_SEC / 20; std::clock() < end;) {
        }
    } else if (test == "endless") {
        std::this_thread::sleep_for(std::chrono::minutes(2));
    } else if (test == "never") {
        if (length == 2)
            strategy.fail("scratch_io_failed", "scratch write");
        else if (length == 3)
            strategy.fail("out_of_memory", "std::bad_alloc");
        else if (length == 4)
            strategy.fail("run_resource_quota_exceeded", "the run's work files need more");
        else if (length == 5)
            strategy.fail("strategy_runtime_error", "not a matter of memory");
        // The last trial runs after the batches of the others and tells how often each one ran.
        else if (length == 8)
            report->net_profit = study.attempts[2] * 1000 + study.attempts[3] * 100 +
                                 study.attempts[4] * 10 + study.attempts[5];
    } else if (test == "limit") {
        report->net_profit = static_cast<double>(strategy.limit);
    } else if (test == "bars") {
        const pf_bar_t* expected = nullptr;
        study.first_place.compare_exchange_strong(expected, strategy.other_bars);
        report->net_profit =
            strategy.other_bars && strategy.other_bars == study.first_place.load() ? 1.0 : 0.0;
    }
}

PF_API void report_free(pf_report_t*) {}

}  // extern "C"
