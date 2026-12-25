// A strategy library for studies that run short of memory (tests/test_memory_room.py). Its runs
// end with the engine's own codes, and their net profit says what reached them.
#include <pineforge/memory_plan.h>
#include <pineforge/pineforge.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace {

// As in the engine: a smaller limit for all stores is refused, and the refusal names this one.
constexpr std::uint64_t kSmallestLimit = 437'664;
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

std::atomic<int> running{0};
std::array<std::atomic<int>, 16> attempts{};
std::atomic<bool> best_has_ended{false};
// Where the first run found the lent bars.
std::atomic<const pf_bar_t*> first_place{nullptr};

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

// The best settings need all the memory: the first run of theirs has another one beside it.
void need_all_the_memory(Strategy& strategy, int length, int attempt) {
    if (length != kBest) {
        if (length == kBest + 1)
            wait_until(20'000, [] { return best_has_ended.load(); });
        return;
    }
    const bool company = wait_until(attempt == 1 ? 20'000 : 300, [] { return running > 1; });
    if (company)
        strategy.fail(attempt == 1 ? "out_of_memory" : "strategy_runtime_error",
                      attempt == 1 ? "std::bad_alloc" : "the second run was not alone");
    best_has_ended = true;
}

// Two trials lack memory together, and each takes two seconds when it runs alone.
void take_long_alone(Strategy& strategy, int length, int attempt) {
    static std::atomic<int> failed{0};
    if (length <= 2 && attempt == 1) {
        wait_until(20'000, [] { return attempts[1] > 0 && attempts[2] > 0; });
        strategy.fail("out_of_memory", "std::bad_alloc");
        ++failed;
    } else if (length <= 2) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
    } else if (length == 3) {
        // When this one ends, both wait for their turn, and its worker takes the next trial.
        wait_until(20'000, [] { return failed == 2; });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
}

// Keeps 64 MiB of texts to the end, as the lists of a script do. The thread's own cache in malloc
// holds on to the last names, which lie behind the texts, so no heap of its own becomes empty.
void keep_texts(Strategy& strategy, int attempt) {
    if (attempt == 1)
        wait_until(20'000, [] { return running == 8; });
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
        Busy() { ++running; }
        ~Busy() { --running; }
    } const busy;
    auto& strategy = at(handle);
    const int length = std::atoi(strategy.inputs["Length"].c_str());
    const int attempt = ++attempts[static_cast<std::size_t>(length)];
    const auto& test = strategy.inputs["Case"];
    report->net_profit = length == kBest ? 100.0 : length;
    report->input_bars_processed = bars;
    if (test == "beside") {
        need_all_the_memory(strategy, length, attempt);
        if (length == kBest)  // the second run also tells its limit
            report->net_profit += static_cast<double>(strategy.limit) * (attempt - 1);
    } else if (test == "waits") {
        take_long_alone(strategy, length, attempt);
    } else if (test == "refused") {
        keep_texts(strategy, attempt);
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
            report->net_profit = attempts[2] * 1000 + attempts[3] * 100 + attempts[4] * 10 +
                                 attempts[5];
    } else if (test == "limit") {
        report->net_profit = static_cast<double>(strategy.limit);
    } else if (test == "bars") {
        const pf_bar_t* expected = nullptr;
        first_place.compare_exchange_strong(expected, strategy.other_bars);
        report->net_profit =
            strategy.other_bars && strategy.other_bars == first_place.load() ? 1.0 : 0.0;
    }
}

PF_API void report_free(pf_report_t*) {}

}  // extern "C"
