#include <pineforge/pineforge.h>

#if defined(PINEFORGE_HPO_FAKE_SELECTED)

// A separate, explicitly opted-in fixture. The default fake below keeps no selected exports.
#include "test_selected_evaluation.cpp"

#elif defined(PINEFORGE_HPO_FAKE_PLUGIN)

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace {

struct FakeStrategy {
    std::map<std::string, std::string> inputs;
    std::map<std::string, std::string> overrides;
    std::string chart_timezone;
    std::string error;
    std::string error_code;
    std::string error_args;
    int run_status = 0;
    int runs = 0;
    int syminfo_stage = 0;
    bool syminfo_order_error = false;
    std::string syminfo_calls;
    double mintick = 0.01;
    double pointvalue = 1.0;
    std::string symbol_timezone;
    std::string symbol_session;
    std::map<std::string, double> metadata;
    std::map<std::string, std::string> symbol_facts;
    std::map<std::string, std::vector<pf_bar_t>> symbol_feeds;
    std::map<std::string, std::vector<pf_bar_t>> chart_feeds;
    int64_t trade_start_ms = 0;
    // Lent, not copied: the run reads the caller's own rows.
    const pf_bar_t* finer_bars = nullptr;
    int finer_count = 0;
    std::string finer_timeframe;
    bool scratch_tables_installed = false;
};

#if defined(PINEFORGE_HPO_FAKE_PLUGIN_SCRATCH)
std::mutex scratch_mutex;
std::vector<std::string> scratch_calls;
std::vector<std::array<unsigned char, 104>> scratch_descriptors;
std::string scratch_refusal_code;
std::string scratch_refusal_args;

void record_scratch(const char* call) {
    const std::lock_guard<std::mutex> lock(scratch_mutex);
    scratch_calls.emplace_back(call);
}
#else
void record_scratch(const char*) {}
#endif

// Every syminfo metadata call of every handle, "key=value" in call order, for the adapter test.
std::mutex metadata_mutex;
std::vector<std::string> metadata_log;

std::atomic<int> active_handles{0};
std::atomic<int> outstanding_reports{0};
std::atomic<int> lifetime_violations{0};
std::atomic<int> reused_handle_runs{0};
std::atomic<const pf_bar_t*> last_bars{nullptr};

FakeStrategy* fake(pf_strategy_t strategy) {
    return static_cast<FakeStrategy*>(strategy);
}

double parse_or(const std::map<std::string, std::string>& values,
                const std::string& key,
                double fallback) {
    const auto found = values.find(key);
    return found == values.end() ? fallback : std::strtod(found->second.c_str(), nullptr);
}

// A data-driven external-engine fixture. Values depend on the candidate, never on
// invocation order, worker count, sampler feedback, or the runner's stop settings.
std::string sequence_value(const FakeStrategy& state, const char* key, int index,
                           char delimiter = ',') {
    const auto found = state.inputs.find(key);
    if (found == state.inputs.end())
        return {};
    std::vector<std::string> values;
    std::istringstream stream(found->second);
    std::string value;
    while (std::getline(stream, value, delimiter))
        values.push_back(value);
    if (values.empty() || index < 0)
        return {};
    return values[static_cast<std::size_t>(index) % values.size()];
}

void allocate_curve(pf_report_t* report, int64_t count, double base) {
    report->equity_curve = new pf_equity_point_t[static_cast<std::size_t>(count)];
    report->equity_curve_len = count;
    for (int64_t index = 0; index < count; ++index) {
        report->equity_curve[index].time_ms = 1'700'000'000'000LL + index * 60'000;
        report->equity_curve[index].equity = base + static_cast<double>(index);
        report->equity_curve[index].open_profit = 0.25 * static_cast<double>(index);
    }
    ++outstanding_reports;
}

// The default curve of the fixture holds two points. A test may instead name the equities of a
// longer curve through the CurveEquity input (comma-separated) so the adapter's full-window block
// reduction can be exercised; the timestamps and the third member follow allocate_curve. With no
// such input the curve is the same two points as before.
std::vector<double> parse_equity_curve(const std::string& text) {
    std::vector<double> equities;
    std::istringstream stream(text);
    std::string item;
    while (std::getline(stream, item, ',')) {
        if (item.empty()) {
            continue;
        }
        equities.push_back(std::strtod(item.c_str(), nullptr));
    }
    return equities;
}

void allocate_curve_values(pf_report_t* report, const std::vector<double>& equities,
                           std::int64_t time_offset = 0) {
    report->equity_curve = new pf_equity_point_t[equities.size()];
    report->equity_curve_len = static_cast<int64_t>(equities.size());
    for (std::size_t index = 0; index < equities.size(); ++index) {
        report->equity_curve[index].time_ms =
            1'700'000'000'000LL + time_offset + static_cast<int64_t>(index) * 60'000;
        report->equity_curve[index].equity = equities[index];
        report->equity_curve[index].open_profit = 0.25 * static_cast<double>(index);
    }
    ++outstanding_reports;
}

}  // namespace

extern "C" {

PF_API pf_strategy_t strategy_create(const char*) {
    record_scratch("create");
    ++active_handles;
    return new FakeStrategy();
}

PF_API void strategy_free(pf_strategy_t strategy) {
    if (strategy == nullptr) {
        return;
    }
    record_scratch("free");
    if (outstanding_reports.load() != 0) {
        ++lifetime_violations;
    }
    --active_handles;
    delete fake(strategy);
}

PF_API void strategy_set_input(pf_strategy_t strategy, const char* key, const char* value) {
    record_scratch("input");
    fake(strategy)->syminfo_order_error |=
        fake(strategy)->syminfo_stage != 0 || !fake(strategy)->metadata.empty();
    fake(strategy)->inputs[key != nullptr ? key : ""] = value != nullptr ? value : "";
}

PF_API void strategy_set_override(pf_strategy_t strategy, const char* key, const char* value) {
    record_scratch("override");
    fake(strategy)->syminfo_order_error |=
        fake(strategy)->syminfo_stage != 0 || !fake(strategy)->metadata.empty();
    fake(strategy)->overrides[key != nullptr ? key : ""] = value != nullptr ? value : "";
}

#if !defined(PINEFORGE_HPO_FAKE_PLUGIN_NO_TIMEZONE)
PF_API void strategy_set_chart_timezone(pf_strategy_t strategy, const char* timezone) {
    record_scratch("timezone");
    fake(strategy)->chart_timezone = timezone != nullptr ? timezone : "";
}
#endif

#if !defined(PINEFORGE_HPO_FAKE_PLUGIN_NO_METADATA)
// As a script with `use_bar_magnifier = true`; every other library lacks this export.
PF_API int strategy_declares_bar_magnifier() {
    return 1;
}

// Metadata numbers and text members follow inputs/overrides and precede mintick.
PF_API void strategy_set_syminfo_metadata(pf_strategy_t strategy, const char* key, double value) {
    auto* state = fake(strategy);
    state->syminfo_order_error |= state->syminfo_stage != 0;
    state->metadata[key != nullptr ? key : ""] = value;
    state->syminfo_calls += key != nullptr ? key : "";
    state->syminfo_calls += ' ';
    char text[40];
    std::snprintf(text, sizeof(text), "=%.17g", value);
    const std::lock_guard<std::mutex> lock(metadata_mutex);
    metadata_log.push_back(std::string(key != nullptr ? key : "") + text);
}

// As in the engine, an unknown member and a malformed value get a status and no error text.
PF_API int strategy_set_syminfo_string(pf_strategy_t strategy, const char* key, const char* value) {
    auto* state = fake(strategy);
    state->syminfo_order_error |= state->syminfo_stage != 0;
    state->syminfo_calls += std::string(key) + '=' + value + ' ';
    return std::strcmp(key, "unknown") == 0 || std::strcmp(value, "REFUSE") == 0 ? -1 : 0;
}
#endif

PF_API void strategy_set_syminfo_mintick(pf_strategy_t strategy, double value) {
    record_scratch("mintick");
    auto* state = fake(strategy);
    state->syminfo_order_error |= state->syminfo_stage != 0;
    state->syminfo_stage = 1;
    state->syminfo_calls += "mintick ";
    state->mintick = value;
}

PF_API void strategy_set_syminfo_pointvalue(pf_strategy_t strategy, double value) {
    auto* state = fake(strategy);
    state->syminfo_order_error |= state->syminfo_stage > 1;
    state->syminfo_stage = 2;
    state->syminfo_calls += "pointvalue ";
    state->pointvalue = value;
}

PF_API void strategy_set_syminfo_timezone(pf_strategy_t strategy, const char* value) {
    auto* state = fake(strategy);
    state->syminfo_order_error |= state->syminfo_stage > 2;
    state->syminfo_stage = 3;
    state->syminfo_calls += "timezone ";
    state->symbol_timezone = value;
}

PF_API void strategy_set_syminfo_session(pf_strategy_t strategy, const char* value) {
    auto* state = fake(strategy);
    state->syminfo_order_error |= state->syminfo_stage > 3;
    state->syminfo_stage = 4;
    state->syminfo_calls += "session ";
    state->symbol_session = value;
}

#if !defined(PINEFORGE_HPO_FAKE_PLUGIN_NO_METADATA)
PF_API int strategy_add_syminfo_session_correction(pf_strategy_t strategy, int32_t date,
                                                   const char* session) {
    auto* state = fake(strategy);
    state->syminfo_order_error |= state->syminfo_stage > 5;
    state->syminfo_stage = 5;
    state->syminfo_calls += "correction " + std::to_string(date) + ' ' + session + ' ';
    return std::strcmp(session, "REFUSE") == 0 ? -1 : 0;
}

PF_API int strategy_add_syminfo_session_holiday(pf_strategy_t strategy, int32_t date) {
    auto* state = fake(strategy);
    state->syminfo_order_error |= state->syminfo_stage > 6;
    state->syminfo_stage = 6;
    state->syminfo_calls += "holiday " + std::to_string(date) + ' ';
    return date == 19000230 ? -1 : 0;
}

PF_API int strategy_set_syminfo_tick_table(pf_strategy_t strategy, const double* thresholds,
                                          const double* ticks, int count) {
    if (!strategy || !thresholds || !ticks || count <= 0)
        return -1;
    auto* state = fake(strategy);
    std::ostringstream call;
    call.precision(17);
    call << "tick_table";
    for (int i = 0; i < count; ++i)
        call << ' ' << ticks[i] << ' ' << thresholds[i];
    call << ' ' << ticks[count];
    state->syminfo_calls += call.str();
    return state->inputs.count("RefuseTickTable") ? 7 : 0;
}

PF_API int strategy_set_currency_rate_series(pf_strategy_t strategy, const char* from,
                                             const char* to, const int64_t* times,
                                             const double* rates, int64_t count) {
    if (!strategy || !from || !to || count < 0 || (count > 0 && (!times || !rates)))
        return -1;
    auto* state = fake(strategy);
    state->syminfo_order_error |= state->syminfo_stage > 7;
    state->syminfo_stage = 7;
    std::ostringstream call;
    call.precision(17);
    call << "rates " << from << ' ' << to << ' ';
    for (int64_t i = 0; i < count; ++i)
        call << times[i] << '=' << rates[i] << ' ';
    state->syminfo_calls += call.str();
    return std::strcmp(from, to) == 0 ? -1 : 0;
}

PF_API int strategy_set_symbol_facts(pf_strategy_t strategy, const char* key,
                                     const char* field, const char* value) {
    record_scratch("facts");
    if (std::strcmp(key, "REFUSE") == 0) {
        fake(strategy)->error = "deliberate symbol facts refusal";
        return -1;
    }
    fake(strategy)->symbol_facts[std::string(key) + ":" + field] = value;
    return 0;
}

PF_API int strategy_set_symbol_feed(pf_strategy_t strategy, const char* key, const char* timeframe,
                                    const pf_bar_t* bars, const int64_t* closes, int count) {
    record_scratch("feed");
    if (std::strcmp(key, "REFUSE_FEED") == 0) {
        fake(strategy)->error = "deliberate symbol feed refusal";
        return -1;
    }
    if (count && (!bars || !closes))
        return -1;
    auto& target = fake(strategy)->symbol_feeds[std::string(key) + "@" + timeframe];
    for (int index = 0; index < count; ++index) {
        if (closes[index] <= bars[index].timestamp)
            return -1;
        target.push_back(bars[index]);
    }
    return 0;
}

PF_API int strategy_set_native_security_feed(pf_strategy_t strategy, const char* timeframe,
                                             const pf_bar_t* bars, int count) {
    record_scratch("chart_feed");
    if (std::strcmp(timeframe, "7") == 0) {
        fake(strategy)->error = "deliberate chart feed refusal";
        return -1;
    }
    if (count < 0 || (count && !bars))
        return -1;
    fake(strategy)->chart_feeds[timeframe].assign(bars, bars + count);
    return 0;
}

PF_API void strategy_set_trade_start_time(pf_strategy_t strategy, int64_t timestamp_ms) {
    record_scratch("trade_start");
    fake(strategy)->trade_start_ms = timestamp_ms;
}

PF_API int strategy_set_aux_security_feed_borrowed_v1(pf_strategy_t strategy, const pf_bar_t* bars,
                                                      int count, const char* timeframe) {
    record_scratch("finer_bars");
    auto* state = fake(strategy);
    if (std::strcmp(timeframe, "REFUSE") == 0) {
        state->error = "deliberate finer bars refusal";
        state->error_code = "security_feed_refused";
        return -1;
    }
    state->finer_bars = bars;
    state->finer_count = count;
    state->finer_timeframe = timeframe;
    return 0;
}
#endif

#ifndef PFH_FAKE_BACKTEST
#define PFH_FAKE_BACKTEST run_backtest_full
#endif
PF_API void PFH_FAKE_BACKTEST(pf_strategy_t strategy,
                              pf_bar_t* bars,
                              int bar_count,
                              const char* input_timeframe,
                              const char* script_timeframe,
                              int bar_magnifier,
                              int magnifier_samples,
                              pf_magnifier_distribution_t magnifier_distribution,
                              pf_report_t* report) {
    record_scratch("run");
    last_bars.store(bars);
    FakeStrategy* const state = fake(strategy);
    state->error.clear();
    state->error_code.clear();
    state->error_args.clear();
    state->run_status = 0;
    ++state->runs;
    if (state->runs != 1) {
        ++reused_handle_runs;
        state->error = "strategy handle reused";
        return;
    }

    const auto fail = state->inputs.find("fail");
    if (fail != state->inputs.end() && fail->second == "true") {
        allocate_curve(report, 1, 100.0);
        state->error = "deliberate fake engine failure";
        return;
    }

    const auto mode = state->inputs.find("FailureMode");
    if (mode != state->inputs.end()) {
        allocate_curve(report, 1, 100.0);
        report->net_profit = 1e12;
        state->run_status = 1;
        state->error_code = "strategy_runtime_error";
        state->error_args = "{}";
        if (mode->second == "unicode") {
            state->error = std::string(4094, 'x') + "€" + std::string(5000, 'y');
        } else if (mode->second == "forged") {
            state->error = "std::bad_alloc native engine fault --symbol-feeds: rejected";
        } else if (mode->second == "unknown_code") {
            state->error_code = "future_engine_failure";
            state->error_args = "{\"z\":null,\"bool\":true,\"n\":1.00,\"a\":\"value\"}";
        } else if (mode->second == "nested_args") {
            state->error_args = "{\"reason\":{\"untrusted\":true}}";
        } else if (mode->second == "array_args") {
            state->error_args = "[]";
        } else if (mode->second == "invalid_args") {
            state->error_args = "{invalid json}";
        } else if (mode->second == "nonfinite_args") {
            state->error_args = "{\"number\":1e999}";
        } else if (mode->second == "duplicate_args") {
            state->error_args = "{\"reason\":\"first\",\"reason\":\"second\"}";
        } else if (mode->second == "large_args") {
            state->error_args = "{\"reason\":\"" + std::string(20000, 'x') + "\"}";
        } else if (mode->second == "code_only") {
            state->run_status = 0;
        } else if (mode->second == "status_only") {
            state->error_code.clear();
            state->error_args.clear();
        } else if (mode->second == "invalid_report") {
            state->run_status = 0;
            state->error_code.clear();
            state->error_args.clear();
            report->total_trades = -1;
        } else if (mode->second == "invalid_trades_len" || mode->second == "owning_trades") {
            state->run_status = 0;
            state->error_code.clear();
            state->error_args.clear();
            report->total_trades =
                static_cast<std::int32_t>(parse_or(state->inputs, "Length", 0.0));
            report->trades_len = report->total_trades - (mode->second == "invalid_trades_len");
            report->trades = new pf_trade_t[static_cast<std::size_t>(report->trades_len)]{};
            ++outstanding_reports;
            for (std::int32_t index = 0; index < report->trades_len; ++index) {
                auto& trade = report->trades[index];
                trade.entry_price = std::strtod(
                    sequence_value(*state, "TradeEntryPrices", index).c_str(), nullptr);
                trade.exit_price = std::strtod(
                    sequence_value(*state, "TradeExitPrices", index).c_str(), nullptr);
                trade.qty = static_cast<double>(index + 1);
                trade.pnl = (trade.exit_price - trade.entry_price) * trade.qty;
                trade.is_long = index % 2 == 0;
                trade.entry_bar_index = index * 2;
                trade.exit_bar_index = index * 2 + 1;
                trade.open_at_end = index == report->trades_len - 1;
            }
        } else if (mode->second == "text_only") {
            state->run_status = 0;
            state->error_code.clear();
            state->error = "text failure";
        }
        return;
    }

    const bool prefix_test = parse_or(state->inputs, "BatchPrefixTest", 0.0) == 1.0;
    if ((!prefix_test && bar_count != 2) || std::strcmp(input_timeframe, "1") != 0 ||
        std::strcmp(script_timeframe, state->symbol_feeds.empty() ? "5" : "1") != 0 ||
        bar_magnifier != 1 || magnifier_samples != 6 ||
        magnifier_distribution != PF_MAGNIFIER_TRIANGLE) {
        state->error = "backtest configuration was not forwarded";
        return;
    }

    const int length = static_cast<int>(parse_or(state->inputs, "Length", 0.0));
    if (prefix_test && parse_or(state->inputs, "BatchPrefixJitter", 1.0) == 1.0) {
        std::this_thread::sleep_for(std::chrono::milliseconds((length % 7) + 1));
    }
    if (bar_count > parse_or(state->inputs, "FailAfterBars", 1e9)) {
        state->error = "deliberate later-rung engine failure";
        return;
    }
    if (state->syminfo_order_error) {
        state->error = "symbol setters did not follow inputs/overrides and harness order";
        return;
    }
    const auto expected = state->inputs.find("ExpectedSymbolCalls");
    if (expected != state->inputs.end() && expected->second != state->syminfo_calls) {
        state->error = "observed symbol calls: " + state->syminfo_calls;
        return;
    }
    if (state->inputs.count("GateAtLength") &&
        length == parse_or(state->inputs, "GateAtLength", -1.0)) {
        const int entered = static_cast<int>(parse_or(state->inputs, "GateEnteredFd", -1.0));
        const int release = static_cast<int>(parse_or(state->inputs, "GateReleaseFd", -1.0));
        char token = 'G';
        if (::write(entered, &token, 1) != 1) {
            state->error = "cannot notify test trial gate";
            return;
        }
        ssize_t count;
        do {
            count = ::read(release, &token, 1);
        } while (count < 0 && errno == EINTR);
        if (count != 1) {
            state->error = "test trial gate closed without release";
            return;
        }
    }
    // Second, independent gate: lets a test hold two trials in flight at once.
    if (state->inputs.count("Gate2AtLength") &&
        length == parse_or(state->inputs, "Gate2AtLength", -1.0)) {
        const int entered = static_cast<int>(parse_or(state->inputs, "Gate2EnteredFd", -1.0));
        const int release = static_cast<int>(parse_or(state->inputs, "Gate2ReleaseFd", -1.0));
        char token = 'G';
        if (::write(entered, &token, 1) != 1) {
            state->error = "cannot notify second test trial gate";
            return;
        }
        ssize_t count;
        do {
            count = ::read(release, &token, 1);
        } while (count < 0 && errno == EINTR);
        if (count != 1) {
            state->error = "second test trial gate closed without release";
            return;
        }
    }
    if (length == parse_or(state->inputs, "HangAtLength", -1.0)) {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    if (state->inputs.count("DelayAtLength") &&
        length == parse_or(state->inputs, "DelayAtLength", -1.0)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(
            static_cast<int>(parse_or(state->inputs, "DelayAtLengthMs", 0.0))));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(
        static_cast<int>(parse_or(state->inputs, "DelayMs", 0.0))));
    const auto delay = sequence_value(*state, "SequenceDelayMs", length);
    if (!delay.empty()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::stoi(delay)));
    }
    const auto sequence_score = sequence_value(*state, "SequenceScore", length);
    if (sequence_score == "error") {
        state->error = "deliberate candidate engine failure";
        return;
    }
    const double initial_capital = parse_or(state->overrides, "initial_capital", 100'000.0);
    const double timezone_bonus = state->chart_timezone == "Asia/Taipei" ? 1'000.0 : 0.0;
    const double symbol_bonus = state->syminfo_stage == 0 ? 0.0 :
        state->mintick * 100.0 + state->pointvalue +
        (state->symbol_timezone == "UTC" ? 10.0 : 0.0) +
        (state->symbol_session == "24x7" ? 20.0 : 0.0);
    const auto qty_step = state->metadata.find("qty_step");
    const auto mincontract = state->metadata.find("mincontract");
    const auto series_origin = state->metadata.find("series_origin_ms");
    const double metadata_bonus =
        (qty_step == state->metadata.end() ? 0.0 : qty_step->second * 1'000.0) +
        (mincontract == state->metadata.end() ? 0.0 : mincontract->second * 10.0) +
        (series_origin == state->metadata.end() ? 0.0 : series_origin->second / 1'000'000'000'000.0);
    double feed_bonus = 0.0;
    for (const auto& feed : state->symbol_feeds) {
        for (const auto& bar : feed.second)
            feed_bonus += bar.close;
    }
    for (const auto& feed : state->chart_feeds) {
        for (const auto& bar : feed.second)
            feed_bonus += 10.0 * bar.close;
    }
    if (state->finer_timeframe == "15S") {
        for (int index = 0; index < state->finer_count; ++index)
            feed_bonus += 100.0 * state->finer_bars[index].close;
    }
    feed_bonus += static_cast<double>(state->trade_start_ms);
    double score = sequence_score.empty()
        ? static_cast<double>(length) + initial_capital / 1'000.0 + timezone_bonus +
              symbol_bonus + metadata_bonus + feed_bonus
        : std::strtod(sequence_score.c_str(), nullptr);
    if (parse_or(state->inputs, "ChartBarsTest", 0.0) == 1.0) {
        for (int index = 0; index < bar_count; ++index) {
            const auto& bar = bars[index];
            score += bar.open + 2 * bar.high + 3 * bar.low + 4 * bar.close +
                     5 * bar.volume + static_cast<double>(bar.timestamp) / 1e11;
        }
    }

    report->total_trades = length;
    report->net_profit = score;
    report->input_bars_processed = bar_count;
    report->script_bars_processed = 1;
    report->security_feeds_total = 7;
    report->security_complete_total = 5;
    report->security_partial_total = 2;
    report->magnifier_sub_bars_total = 12;
    report->magnifier_sample_ticks_total = 72;
    report->input_tf_seconds = 60;
    report->script_tf_seconds = 300;
    report->script_tf_ratio = 5;
    report->needs_aggregation = 1;
    report->bar_magnifier_enabled = 1;

    report->metrics.all.num_trades = length;
    report->metrics.all.net_profit = score;
    report->metrics.all.profit_factor = 2.5;
    report->metrics.longs.num_trades = length - 1;
    report->metrics.longs.net_profit = score - 10.0;
    report->metrics.shorts.num_trades = 1;
    report->metrics.shorts.net_profit = 10.0;
    report->metrics.equity.sharpe_monthly = score / 10.0;
    report->metrics.equity.sortino_monthly = score / 20.0;
    report->metrics.equity.max_equity_drawdown = 12.5;
    report->metrics.equity.open_pl = 3.5;
    const auto curve_equity = state->inputs.find("CurveEquity");
    const auto sequence_curve = sequence_value(*state, "SequenceCurveEquity", length, ';');
    const auto sequence_time = sequence_value(*state, "SequenceCurveTimeOffsetMs", length);
    const auto time_offset = sequence_time.empty() ? std::int64_t{0} :
        static_cast<std::int64_t>(std::stoll(sequence_time));
    const auto prefix_curve = state->inputs.find("PrefixCurveEquity");
    if (prefix_curve != state->inputs.end() &&
        bar_count < parse_or(state->inputs, "FullWindowBars", 0.0)) {
        allocate_curve_values(report, parse_equity_curve(prefix_curve->second), time_offset);
    } else if (!sequence_curve.empty()) {
        allocate_curve_values(report, parse_equity_curve(sequence_curve), time_offset);
    } else if (curve_equity != state->inputs.end() && !curve_equity->second.empty()) {
        allocate_curve_values(report, parse_equity_curve(curve_equity->second), time_offset);
    } else {
        allocate_curve(report, 2, initial_capital);
    }
    const auto trace = state->inputs.find("CompletionTraceFd");
    if (trace != state->inputs.end()) {
        const auto line = std::to_string(length) + "\n";
        if (::write(std::stoi(trace->second), line.data(), line.size()) !=
            static_cast<ssize_t>(line.size()))
            state->error = "cannot write test completion trace";
    }
}

PF_API const char* strategy_get_last_error(pf_strategy_t strategy) {
    return strategy != nullptr ? fake(strategy)->error.c_str() : nullptr;
}

#if defined(PINEFORGE_HPO_FAKE_PLUGIN_VERSIONED)
// The engine that a test says this library was built with.
PF_API const char* pf_version_string() {
    return std::getenv("PFH_TEST_ENGINE_VERSION");
}

PF_API pf_version_t pf_version_get() {
    pf_version_t version{0, 0, 0, ""};
    if (const char* text = pf_version_string())
        std::sscanf(text, "%d.%d.%d", &version.major, &version.minor, &version.patch);
    return version;
}
#endif

#if defined(PINEFORGE_HPO_FAKE_PLUGIN_CODED) || defined(PINEFORGE_HPO_FAKE_PLUGIN_STATUS) || \
    defined(PINEFORGE_HPO_FAKE_PLUGIN_CHECKED)
PF_API int strategy_last_run_status(pf_strategy_t strategy) {
    return strategy ? (!fake(strategy)->error.empty() ? 1 : fake(strategy)->run_status) : 1;
}
#endif

#if defined(PINEFORGE_HPO_FAKE_PLUGIN_CODED)
PF_API const char* strategy_get_last_error_code(pf_strategy_t strategy) {
    if (!strategy)
        return nullptr;
    const auto* state = fake(strategy);
    return !state->error_code.empty() ? state->error_code.c_str()
           : !state->error.empty()    ? "strategy_runtime_error"
                                      : "";
}

PF_API const char* strategy_get_last_error_args(pf_strategy_t strategy) {
    if (!strategy)
        return nullptr;
    const auto* state = fake(strategy);
    return !state->error_args.empty() ? state->error_args.c_str()
           : !state->error.empty()    ? "{}"
                                      : "";
}
#endif

#if defined(PINEFORGE_HPO_FAKE_PLUGIN_CODED) || defined(PINEFORGE_HPO_FAKE_PLUGIN_CHECKED)
PF_API int strategy_create_checked(const char*,
                                   pf_strategy_t* out,
                                   char* error,
                                   std::size_t capacity) {
    *out = nullptr;
    if (const char* refusal = std::getenv("PFH_TEST_CREATE_REFUSED")) {
        if (error && capacity)
            std::snprintf(error, capacity, "deliberate checked create refusal");
        if (std::strcmp(refusal, "partial") == 0)
            *out = strategy_create(nullptr);
        if (std::strcmp(refusal, "invalid_argument") == 0)
            return PF_SETTINGS_INVALID_ARGUMENT;
        if (std::strcmp(refusal, "unsupported") == 0)
            return PF_SETTINGS_UNSUPPORTED;
        if (std::strcmp(refusal, "run_failed") == 0)
            return PF_SETTINGS_RUN_FAILED;
        return PF_SETTINGS_EXCEPTION;
    }
    *out = strategy_create(nullptr);
    if (error && capacity)
        error[0] = '\0';
    return PF_SETTINGS_OK;
}

int checked_refusal(
    pf_strategy_t strategy, const char* entrypoint, int status, const char* reason,
    const char* message, char* error, std::size_t capacity) {
    auto* state = fake(strategy);
    state->error = message;
    state->error_code = status == PF_SETTINGS_INVALID_ARGUMENT ? "setting_rejected"
                        : status == PF_SETTINGS_UNSUPPORTED ? "setting_unsupported"
                                                            : "engine_unclassified_error";
    state->error_args = status == PF_SETTINGS_INVALID_ARGUMENT
                            ? std::string("{\"entrypoint\":\"") + entrypoint +
                                  "\",\"reason\":\"" + reason + "\"}"
                            : "{}";
    if (error && capacity)
        std::snprintf(error, capacity, "%s", state->error.c_str());
    return status;
}

PF_API int strategy_set_input_checked(
    pf_strategy_t strategy, const char* key, const char* value, char* error, std::size_t capacity) {
    if (std::strcmp(key, "Unknown") == 0 || std::strcmp(key, "length") == 0)
        return checked_refusal(strategy, "strategy_set_input", PF_SETTINGS_INVALID_ARGUMENT,
                               "unknown_key", "unknown input key", error, capacity);
    if (std::strcmp(key, "Unsupported") == 0)
        return checked_refusal(strategy, "strategy_set_input", PF_SETTINGS_UNSUPPORTED, "",
                               "input cannot be honoured by this compiled strategy", error,
                               capacity);
    if (std::strcmp(key, "Exception") == 0 || std::strcmp(key, "RunFailed") == 0)
        return checked_refusal(strategy, "strategy_set_input",
                               std::strcmp(key, "Exception") == 0 ? PF_SETTINGS_EXCEPTION
                                                                   : PF_SETTINGS_RUN_FAILED,
                               "", "unexpected setting failure", error, capacity);
    if (std::strcmp(key, "Length") == 0 || std::strcmp(key, "FixedNumber") == 0) {
        char* end = nullptr;
        const auto number = std::strtoll(value, &end, 10);
        if (end == value || *end)
            return checked_refusal(strategy, "strategy_set_input", PF_SETTINGS_INVALID_ARGUMENT,
                                   "expected_integer", "expected an integer", error, capacity);
        const bool bounded = parse_or(fake(strategy)->inputs, "BoundedInputs", 0.0) == 1.0;
        if (bounded && number < 1)
            return checked_refusal(strategy, "strategy_set_input", PF_SETTINGS_INVALID_ARGUMENT,
                                   "value_below_minimum", "value below minimum", error, capacity);
        if (bounded && number > 100)
            return checked_refusal(strategy, "strategy_set_input", PF_SETTINGS_INVALID_ARGUMENT,
                                   "value_above_maximum", "value above maximum", error, capacity);
    }
    if (std::strcmp(key, "Mode") == 0 && std::strcmp(value, "fast") != 0 &&
        std::strcmp(value, "slow") != 0)
        return checked_refusal(strategy, "strategy_set_input", PF_SETTINGS_INVALID_ARGUMENT,
                               "invalid_input_option", "invalid input option", error, capacity);
    strategy_set_input(strategy, key, value);
    if (error && capacity)
        error[0] = '\0';
    return PF_SETTINGS_OK;
}

PF_API int strategy_set_override_checked(
    pf_strategy_t strategy, const char* key, const char* value, char* error, std::size_t capacity) {
    if (std::strcmp(key, "unknown_override") == 0)
        return checked_refusal(strategy, "strategy_set_override", PF_SETTINGS_INVALID_ARGUMENT,
                               "unknown_key", "unknown override key", error, capacity);
    if ((std::strcmp(key, "initial_capital") == 0 || std::strcmp(key, "commission_value") == 0) &&
        std::strtod(value, nullptr) < 0.0)
        return checked_refusal(strategy, "strategy_set_override", PF_SETTINGS_INVALID_ARGUMENT,
                               "value_below_minimum", "value below minimum", error, capacity);
    if (std::strcmp(key, "commission_type") == 0 && std::strcmp(value, "percent") != 0)
        return checked_refusal(strategy, "strategy_set_override", PF_SETTINGS_INVALID_ARGUMENT,
                               "invalid_input_option", "invalid input option", error, capacity);
    strategy_set_override(strategy, key, value);
    if (error && capacity)
        error[0] = '\0';
    return PF_SETTINGS_OK;
}
#endif

PF_API void report_free(pf_report_t* report) {
    if (report != nullptr && report->trades != nullptr) {
        delete[] report->trades;
        report->trades = nullptr;
        report->trades_len = 0;
        --outstanding_reports;
    }
    if (report == nullptr || report->equity_curve == nullptr) {
        return;
    }
    delete[] report->equity_curve;
    report->equity_curve = nullptr;
    report->equity_curve_len = 0;
    --outstanding_reports;
}

PF_API int pf_abi_version(void) {
#if defined(PINEFORGE_HPO_FAKE_PLUGIN_BAD_ABI)
    return PF_ABI_VERSION + 1;
#else
    return PF_ABI_VERSION;
#endif
}

PF_API int fake_active_handles(void) {
    return active_handles.load();
}
PF_API int fake_outstanding_reports(void) {
    return outstanding_reports.load();
}
PF_API int fake_lifetime_violations(void) {
    return lifetime_violations.load();
}
PF_API int fake_reused_handle_runs(void) {
    return reused_handle_runs.load();
}
PF_API const pf_bar_t* fake_last_bars(void) {
    return last_bars.load();
}
PF_API int fake_metadata_count(void) {
    const std::lock_guard<std::mutex> lock(metadata_mutex);
    return static_cast<int>(metadata_log.size());
}
// Valid until the next metadata call or reset: the vector can reallocate.
PF_API const char* fake_metadata_entry(int index) {
    const std::lock_guard<std::mutex> lock(metadata_mutex);
    return index >= 0 && static_cast<std::size_t>(index) < metadata_log.size()
               ? metadata_log[static_cast<std::size_t>(index)].c_str()
               : "";
}
PF_API void fake_metadata_reset(void) {
    const std::lock_guard<std::mutex> lock(metadata_mutex);
    metadata_log.clear();
}

#if defined(PINEFORGE_HPO_FAKE_PLUGIN_SCRATCH)
#if !defined(PINEFORGE_HPO_FAKE_PLUGIN_NO_TABLES)
PF_API int strategy_set_scratch_tables_v1(pf_strategy_t strategy,
                                         const pf_scratch_tables_v1* descriptor) {
    record_scratch("tables");
    if (!strategy || !descriptor || descriptor->struct_size != sizeof(*descriptor) ||
        descriptor->version != 1 || descriptor->backend > 1 || descriptor->reserved != 0 ||
        descriptor->V > 27)
        return -1;
    static_assert(sizeof(*descriptor) == 104, "fixture follows the engine's v1 wire layout");
    std::array<unsigned char, 104> bytes{};
    std::memcpy(bytes.data(), descriptor, bytes.size());
    const std::lock_guard<std::mutex> lock(scratch_mutex);
    scratch_descriptors.push_back(bytes);
    fake(strategy)->scratch_tables_installed = descriptor->backend == 1;
    return 0;
}
#endif

#if !defined(PINEFORGE_HPO_FAKE_PLUGIN_NO_ARENA)
PF_API int strategy_require_report_scratch_arena_v1(pf_strategy_t strategy) {
    record_scratch("arena");
    if (!strategy)
        return -1;
    auto* state = fake(strategy);
    const std::lock_guard<std::mutex> lock(scratch_mutex);
    if (!state->scratch_tables_installed || !scratch_refusal_code.empty()) {
        state->error = "fixture arena admission refused";
        state->error_code = scratch_refusal_code.empty() ? "engine_invariant"
                                                        : scratch_refusal_code;
        state->error_args = scratch_refusal_code.empty() ? "{}" : scratch_refusal_args;
        return -1;
    }
    return 0;
}
#endif

PF_API void fake_scratch_reset(void) {
    const std::lock_guard<std::mutex> lock(scratch_mutex);
    scratch_calls.clear();
    scratch_descriptors.clear();
    scratch_refusal_code.clear();
    scratch_refusal_args.clear();
}

PF_API int fake_scratch_call_count(void) {
    const std::lock_guard<std::mutex> lock(scratch_mutex);
    return static_cast<int>(scratch_calls.size());
}

PF_API const char* fake_scratch_call(int index) {
    const std::lock_guard<std::mutex> lock(scratch_mutex);
    return index >= 0 && static_cast<std::size_t>(index) < scratch_calls.size()
               ? scratch_calls[static_cast<std::size_t>(index)].c_str() : "";
}

PF_API int fake_scratch_descriptor_count(void) {
    const std::lock_guard<std::mutex> lock(scratch_mutex);
    return static_cast<int>(scratch_descriptors.size());
}

PF_API int fake_scratch_descriptor(int index, unsigned char* output, std::size_t size) {
    const std::lock_guard<std::mutex> lock(scratch_mutex);
    if (!output || size != 104 || index < 0 ||
        static_cast<std::size_t>(index) >= scratch_descriptors.size())
        return -1;
    std::memcpy(output, scratch_descriptors[static_cast<std::size_t>(index)].data(), size);
    return 0;
}

PF_API void fake_scratch_refuse(const char* code, const char* args) {
    const std::lock_guard<std::mutex> lock(scratch_mutex);
    scratch_refusal_code = code ? code : "";
    scratch_refusal_args = args ? args : "";
}
#endif

}  // extern "C"

#else

#include <pineforge/hpo/dataset.hpp>
#include <pineforge/hpo/error.hpp>
#include <pineforge/hpo/strategy_plugin.hpp>
#include <pineforge/hpo/trial_executor.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include <unistd.h>

#if defined(__unix__) || defined(__APPLE__)
#include <dlfcn.h>
#endif

namespace {

using pineforge::hpo::BacktestConfiguration;
using pineforge::hpo::Dataset;
using pineforge::hpo::ParameterValues;
using pineforge::hpo::StrategyPlugin;
using pineforge::hpo::TrialExecutor;

static_assert(std::is_same<decltype(std::declval<const Dataset&>().data()), const pf_bar_t*>::value,
              "Dataset must expose immutable bars");

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void refuse_fixture_path(const std::filesystem::path& path) {
    const auto refuse = [](const std::filesystem::path& candidate) {
        std::vector<std::string> parts;
        for (const auto& part : candidate)
            parts.push_back(part.string());
        for (std::size_t index = 0; index < parts.size(); ++index) {
            const auto& part = parts[index];
            if (part == ".ssh" || part == ".aws" || part == ".codex" ||
                (part.size() >= 4 && part.compare(part.size() - 4, 4, ".env") == 0) ||
                (part == ".config" && index + 1 < parts.size() &&
                 (parts[index + 1] == "pineforge" ||
                  (parts[index + 1] == "zsh" && index + 2 < parts.size() &&
                   parts[index + 2] == "keys"))))
                throw std::runtime_error("refused sensitive path by name: " + candidate.string());
        }
    };
    refuse(path);
    refuse(std::filesystem::weakly_canonical(std::filesystem::absolute(path)));
}

void require_near(double actual, double expected, const std::string& message) {
    if (std::fabs(actual - expected) > 1e-12) {
        throw std::runtime_error(message + ": expected " + std::to_string(expected) + ", got " +
                                 std::to_string(actual));
    }
}

void test_plugin_entries(const std::string& mode, const std::filesystem::path& path) {
    if (mode == "current") {
        StrategyPlugin plugin(path);
        pineforge::hpo::detail::TrialResources trial(plugin, plugin.create_strategy());
        pf_bar_t bar{};
        plugin.run_backtest_full(trial.strategy(), &bar, 1, "1", "1", false, 0, {},
                                 &trial.report);
        require(plugin.last_error(trial.strategy()).empty(), "current ABI backtest failed");
        require(trial.report.total_trades == 38, "backtest did not use the created handle");
        return;
    }

    require(mode == "old" || mode == "missing", "unknown plugin test");
    const bool old = mode == "old";
    const auto abi = std::to_string(PF_ABI_VERSION);
    const auto expected = old ? "has PineForge ABI version 7, expected " + abi
                              : "missing required symbol 'report_free'";
    try {
        StrategyPlugin plugin(path);
    } catch (const pineforge::hpo::HpoError& error) {
        const auto reason = error.args().find("reason");
        const std::string message = error.what();
        require(error.code() == "hpo_plugin_invalid" && reason != error.args().end() &&
                    std::get<std::string>(reason->second.value()) == (old ? "abi" : "symbols"),
                "wrong plugin refusal: " + message);
        require(message.find(expected) != std::string::npos, "wrong diagnostic: " + message);
        if (old)
            require(message.find("missing required symbol") == std::string::npos,
                    "looked past the ABI probe");
        return;
    }
    throw std::runtime_error("accepted an incompatible plugin");
}

void require_metric(const pineforge::hpo::ReportSnapshot& report,
                    const std::string& path,
                    double expected,
                    const std::string& message) {
    const auto value = report.metric(path);
    require(value.has_value(), "missing metric path: " + path);
    require_near(*value, expected, message);
}

template <typename Function>
void require_throws_containing(Function&& function,
                               const std::string& expected,
                               const std::string& message) {
    try {
        function();
    } catch (const std::exception& error) {
        require(std::string(error.what()).find(expected) != std::string::npos,
                message + ": unexpected exception: " + error.what());
        return;
    }
    throw std::runtime_error(message + ": no exception was thrown");
}

class TemporaryCsv final {
public:
    explicit TemporaryCsv(const std::string& contents) {
        const auto nonce = std::chrono::high_resolution_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("pineforge-hpo-engine-adapter-" + std::to_string(nonce) + ".csv");
        std::ofstream output(path_, std::ios::binary);
        if (!output) {
            throw std::runtime_error("cannot create temporary CSV");
        }
        output << contents;
        output.close();
        if (!output) {
            throw std::runtime_error("cannot write temporary CSV");
        }
    }

    ~TemporaryCsv() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }

    const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

class FakeCounters final {
public:
    explicit FakeCounters(const std::filesystem::path& path) {
#if defined(__unix__) || defined(__APPLE__)
        handle_ = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (handle_ == nullptr) {
            throw std::runtime_error("cannot open fake plugin for counters");
        }
        active_handles_ = load("fake_active_handles");
        outstanding_reports_ = load("fake_outstanding_reports");
        lifetime_violations_ = load("fake_lifetime_violations");
        reused_handle_runs_ = load("fake_reused_handle_runs");
        metadata_count_ = load("fake_metadata_count");
        metadata_reset_ = reinterpret_cast<void (*)()>(load_symbol("fake_metadata_reset"));
        metadata_entry_ =
            reinterpret_cast<const char* (*)(int)>(load_symbol("fake_metadata_entry"));
#else
        (void)path;
        throw std::runtime_error("fake plugin counters require dlopen");
#endif
    }

    ~FakeCounters() {
#if defined(__unix__) || defined(__APPLE__)
        if (handle_ != nullptr) {
            ::dlclose(handle_);
        }
#endif
    }

    int active_handles() const { return active_handles_(); }
    int outstanding_reports() const { return outstanding_reports_(); }
    int lifetime_violations() const { return lifetime_violations_(); }
    int reused_handle_runs() const { return reused_handle_runs_(); }
    /// The syminfo metadata calls the fake saw, "key=value" in call order.
    std::vector<std::string> metadata() const {
        std::vector<std::string> calls;
        for (int index = 0; index < metadata_count_(); ++index) {
            calls.emplace_back(metadata_entry_(index));
        }
        return calls;
    }
    void reset_metadata() const { metadata_reset_(); }

private:
    using Counter = int (*)();

    void* load_symbol(const char* name) {
        void* const symbol = ::dlsym(handle_, name);
        if (symbol == nullptr) {
            throw std::runtime_error(std::string("fake plugin is missing counter ") + name);
        }
        return symbol;
    }

    Counter load(const char* name) { return reinterpret_cast<Counter>(load_symbol(name)); }

    void* handle_ = nullptr;
    Counter active_handles_ = nullptr;
    Counter outstanding_reports_ = nullptr;
    Counter lifetime_violations_ = nullptr;
    Counter reused_handle_runs_ = nullptr;
    Counter metadata_count_ = nullptr;
    void (*metadata_reset_)() = nullptr;
    const char* (*metadata_entry_)(int) = nullptr;
};

void test_dataset_loader() {
    TemporaryCsv csv(
        "\"volume\", close, timestamp, open, ignored, low, high\n"
        "\"10\", 101, 1700000000000, 100, x, 99, 102\n"
        "11.5, 102.5, 1700000060000, 101.5, y, 100.5, 103.5\n");
    const Dataset dataset = Dataset::load_csv(csv.path());
    require(dataset.size() == 2, "CSV loader returned the wrong number of bars");
    require_near(dataset.bars()[0].open, 100.0, "integer-form CSV open mapping failed");
    require_near(dataset.bars()[0].high, 102.0, "integer-form CSV high mapping failed");
    require_near(dataset.bars()[0].low, 99.0, "integer-form CSV low mapping failed");
    require_near(dataset.bars()[0].close, 101.0, "integer-form CSV close mapping failed");
    require_near(dataset.bars()[0].volume, 10.0, "integer-form CSV volume mapping failed");
    require(dataset.bars()[1].timestamp == 1'700'000'060'000LL, "CSV timestamp mapping failed");

    // A market without volumes.
    TemporaryCsv without_volume("timestamp,open,high,low,close,volume\n"
                                "1700000000000,100,102,99,101,NaN\n"
                                "1700000060000,101,103,100,102, nan \n");
    const Dataset index = Dataset::load_csv(without_volume.path());
    require(index.size() == 2 && std::isnan(index.bars()[0].volume) &&
                std::isnan(index.bars()[1].volume),
            "a CSV volume that is no number did not arrive as NaN");
    for (const std::string row : {"100,nan,99,101,10", "100,102,99,101,inf", "100,102,99,101,"}) {
        TemporaryCsv bad("timestamp,open,high,low,close,volume\n1700000000000," + row + "\n");
        require_throws_containing([&] { (void)Dataset::load_csv(bad.path()); },
                                  "value on line 2", "a CSV row without its numbers was accepted");
    }

    std::vector<pf_bar_t> unordered(2);
    unordered[0].timestamp = 20;
    unordered[1].timestamp = 10;
    require_throws_containing([&] { Dataset invalid(std::move(unordered)); }, "strictly increasing",
                              "Dataset accepted non-monotonic timestamps");
}

BacktestConfiguration test_configuration() {
    BacktestConfiguration configuration;
    configuration.input_timeframe = "1";
    configuration.script_timeframe = "5";
    configuration.chart_timezone = "Asia/Taipei";
    configuration.bar_magnifier = true;
    configuration.magnifier_samples = 6;
    configuration.magnifier_distribution = PF_MAGNIFIER_TRIANGLE;
    return configuration;
}

std::shared_ptr<const Dataset> test_dataset() {
    std::vector<pf_bar_t> bars(2);
    bars[0] = pf_bar_t{100.0, 102.0, 99.0, 101.0, 10.0, 1'700'000'000'000LL};
    bars[1] = pf_bar_t{101.0, 103.0, 100.0, 102.0, 11.0, 1'700'000'060'000LL};
    return std::make_shared<const Dataset>(std::move(bars));
}

void require_all_metric_paths(const pineforge::hpo::ReportSnapshot& report) {
    const std::vector<std::string> trade_fields = {
        "num_trades",
        "num_wins",
        "num_losses",
        "num_even",
        "percent_profitable",
        "net_profit",
        "net_profit_pct",
        "gross_profit",
        "gross_profit_pct",
        "gross_loss",
        "gross_loss_pct",
        "profit_factor",
        "avg_trade",
        "avg_trade_pct",
        "avg_win",
        "avg_win_pct",
        "avg_loss",
        "avg_loss_pct",
        "ratio_avg_win_avg_loss",
        "largest_win",
        "largest_win_pct",
        "largest_loss",
        "largest_loss_pct",
        "commission_paid",
        "expectancy",
        "max_consecutive_wins",
        "max_consecutive_losses",
        "avg_bars_in_trade",
        "avg_bars_in_wins",
        "avg_bars_in_losses",
    };
    for (const std::string& section : {"all", "longs", "shorts"}) {
        for (const std::string& field : trade_fields) {
            const std::string path = "metrics." + section + "." + field;
            require(report.metric(path).has_value(), "missing metric path: " + path);
        }
    }

    const std::vector<std::string> equity_fields = {
        "max_equity_drawdown",
        "max_equity_drawdown_pct",
        "max_equity_runup",
        "max_equity_runup_pct",
        "buy_hold_return",
        "buy_hold_return_pct",
        "sharpe_monthly",
        "sortino_monthly",
        "sharpe_bar",
        "sortino_bar",
        "cagr",
        "calmar",
        "recovery_factor",
        "time_in_market_pct",
        "open_pl",
    };
    for (const std::string& field : equity_fields) {
        const std::string path = "metrics.equity." + field;
        require(report.metric(path).has_value(), "missing metric path: " + path);
    }
}

void test_trial_executor(const std::filesystem::path& plugin_path) {
    auto plugin = std::make_shared<const StrategyPlugin>(plugin_path);
    FakeCounters counters(plugin_path);
    TrialExecutor executor(plugin, test_dataset(), test_configuration());

    const auto first = executor.execute({{"Length", "14"}}, {{"initial_capital", "200000"}});
    require(first.succeeded(), "successful fake trial failed: " + first.error);
    require(first.report.total_trades == 14, "input override was not applied");
    require_near(first.report.net_profit, 1'214.0, "trial score inputs were not forwarded");
    require_metric(first.report, "metrics.all.net_profit", 1'214.0, "all net-profit path is wrong");
    require_metric(first.report, "metrics.all.num_trades", 14.0, "all trade-count path is wrong");
    require_metric(first.report, "metrics.equity.sharpe_monthly", 121.4, "Sharpe path is wrong");
    require_metric(first.report, "metrics.equity.sortino_monthly", 60.7, "Sortino path is wrong");
    // The pre-1.0 spellings stay accepted aliases of the renamed engine fields.
    require_metric(first.report, "metrics.equity.sharpe_tv", 121.4, "Sharpe alias is wrong");
    require_metric(first.report, "metrics.equity.sortino_tv", 60.7, "Sortino alias is wrong");
    require_metric(first.report, "metrics.equity.max_equity_drawdown", 12.5,
                   "drawdown path is wrong");
    require(!first.report.metric("metrics.equity.not_a_metric").has_value(),
            "unknown metric path unexpectedly resolved");
    require(first.report.equity_curve.size() == 2, "equity curve was not snapshotted");
    require_near(first.report.equity_curve[1].equity, 200'001.0,
                 "equity curve was copied incorrectly");
    require_all_metric_paths(first.report);

    const auto second = executor.execute({{"Length", "20"}}, {{"initial_capital", "100000"}});
    require(second.succeeded(), "second trial did not use a fresh strategy handle");
    require_near(second.report.net_profit, 1'120.0, "second trial result is wrong");

    const auto full_prefix = executor.execute_prefix(
        {{"Length", "14"}}, {{"initial_capital", "200000"}}, executor.dataset().size());
    require(full_prefix.succeeded(), "full-size prefix failed");
    require(full_prefix.report.net_profit == first.report.net_profit,
            "full-size prefix changed the objective");
    require(full_prefix.report.total_trades == first.report.total_trades,
            "full-size prefix changed trades");
    const auto partial = executor.execute_prefix(
        {{"Length", "14"}, {"BatchPrefixTest", "1"}}, {{"initial_capital", "200000"}}, 1);
    require(partial.succeeded(), "partial prefix failed");
    require(partial.report.input_bars_processed == 1, "prefix did not limit input bars");
    require(partial.report.net_profit == first.report.net_profit,
            "prefix did not apply runtime settings");
    require_throws_containing([&] { (void)executor.execute_prefix({}, {}, 0); },
                              "prefix size", "empty prefix was accepted");
    require_throws_containing([&] {
        (void)executor.execute_prefix({}, {}, executor.dataset().size() + 1);
    }, "prefix size", "oversized prefix was accepted");

    auto scalar_configuration = test_configuration();
    scalar_configuration.capture_equity_curve = false;
    TrialExecutor scalar_executor(plugin, test_dataset(), scalar_configuration);
    const auto scalar = scalar_executor.execute({{"Length", "12"}});
    require(scalar.succeeded(), "scalar-only trial failed");
    require(scalar.report.equity_curve.empty(), "scalar-only trial copied an unused equity curve");
    require_metric(scalar.report, "metrics.all.net_profit", 1'112.0,
                   "disabling curve capture changed scalar metrics");

    const auto failed = executor.execute({{"fail", "true"}});
    require(!failed.succeeded(), "fake engine failure was reported as success");
    require(failed.error == "deliberate fake engine failure",
            "engine error text was not propagated");

    require(counters.active_handles() == 0, "strategy handle leaked after trial");
    require(counters.outstanding_reports() == 0, "engine report leaked after trial");
    require(counters.lifetime_violations() == 0, "strategy was freed before its report arrays");
    require(counters.reused_handle_runs() == 0, "a strategy handle was reused across trials");
}

void test_bar_magnifier_setting(const std::filesystem::path& declaring_path,
                                const std::filesystem::path& silent_path) {
    // The fake strategy runs only with the magnifier on.
    const std::string off = "backtest configuration was not forwarded";
    const auto error = [](const std::filesystem::path& path, std::optional<bool> given) {
        BacktestConfiguration configuration = test_configuration();
        configuration.bar_magnifier = given;
        TrialExecutor executor(std::make_shared<const StrategyPlugin>(path), test_dataset(),
                               configuration);
        return executor.execute({{"Length", "14"}}).error;
    };
    require(error(declaring_path, std::nullopt).empty(),
            "without a setting, the script's declaration did not switch the magnifier on");
    require(error(declaring_path, false) == off, "a given false did not switch it off");
    require(error(silent_path, true).empty(), "a given true did not switch it on");
    require(error(silent_path, std::nullopt) == off,
            "the magnifier ran without a setting and without a declaration");
}

void test_trades_snapshot(const std::filesystem::path& plugin_path) {
    auto plugin = std::make_shared<const StrategyPlugin>(plugin_path);
    FakeCounters counters(plugin_path);
    auto configuration = test_configuration();
    configuration.capture_trades = true;
    TrialExecutor executor(plugin, test_dataset(), configuration);

    const std::vector<std::pair<double, double>> prices = {
        {101.25, 110.5}, {203.5, 198.25}, {307.75, 315.0}, {409.0, 400.75}};
    std::string entry_prices;
    std::string exit_prices;
    for (const auto& price : prices) {
        if (!entry_prices.empty()) {
            entry_prices += ',';
            exit_prices += ',';
        }
        entry_prices += std::to_string(price.first);
        exit_prices += std::to_string(price.second);
    }
    ParameterValues inputs = {{"Length", std::to_string(prices.size())},
                              {"TradeEntryPrices", entry_prices},
                              {"TradeExitPrices", exit_prices},
                              {"FailureMode", "invalid_trades_len"}};
    bool refused = false;
    try {
        (void)executor.execute(inputs);
    } catch (const pineforge::hpo::TypedHpoError<std::runtime_error>& error) {
        refused = error.code() == "hpo_report_invalid" && error.args().empty() &&
                  error.origin() == pineforge::hpo::FailureOrigin::Hpo;
    }
    require(refused, "a non-null trades array shorter than total_trades was accepted");
    require(counters.active_handles() == 0 && counters.outstanding_reports() == 0,
            "invalid trades length leaked a handle or report");

    inputs["FailureMode"] = "owning_trades";
    const auto result = executor.execute(inputs);
    require(result.succeeded(), "owning-array trades trial failed: " + result.error);
    require(result.report.trades.size() == prices.size(), "trade snapshot has the wrong length");
    for (std::size_t index = 0; index < prices.size(); ++index) {
        const auto& trade = result.report.trades[index];
        require_near(trade.entry_price, prices[index].first, "trade entry price was not copied");
        require_near(trade.exit_price, prices[index].second, "trade exit price was not copied");
        const double qty = static_cast<double>(index + 1);
        require_near(trade.qty, qty, "trade quantity was not copied");
        require_near(trade.pnl, (prices[index].second - prices[index].first) * qty,
                     "trade profit was not copied");
        require(trade.is_long == (index % 2 == 0), "trade direction was not copied");
        require(trade.entry_bar_index == static_cast<std::int32_t>(index * 2) &&
                    trade.exit_bar_index == static_cast<std::int32_t>(index * 2 + 1),
                "trade bar indices were not copied");
        require(trade.open_at_end == (index == prices.size() - 1),
                "the final trade flag was not copied");
    }
    require(counters.active_handles() == 0 && counters.outstanding_reports() == 0,
            "trade snapshot leaked a handle or report");
    require(counters.lifetime_violations() == 0, "trades were not freed before the strategy");
}

void test_return_blocks_snapshot(const std::filesystem::path& plugin_path) {
    using pineforge::hpo::ReturnBlocksStatus;

    auto plugin = std::make_shared<const StrategyPlugin>(plugin_path);

    // No request: the snapshot carries the default layout and the NotRequested status, so the
    // default path reduces nothing and adds no output.
    {
        TrialExecutor executor(plugin, test_dataset(), test_configuration());
        const auto result = executor.execute({{"Length", "14"}});
        require(result.succeeded(), "trial without a block request failed: " + result.error);
        require(result.report.return_blocks.status == ReturnBlocksStatus::NotRequested,
                "blocks were reduced without a request");
        require(!result.report.return_block_layout.usable &&
                    result.report.return_block_layout.n_b.empty() &&
                    result.report.return_blocks.count.empty(),
                "an unrequested trial carried a layout or moments");
    }

    // Block requests need a bound return-statistics identity.
    {
        BacktestConfiguration configuration = test_configuration();
        configuration.pbo_blocks = 2;
        const auto dataset = test_dataset();
        try {
            TrialExecutor executor(plugin, dataset, configuration);
        } catch (const pineforge::hpo::HpoError& error) {
            const char* required = std::getenv("PFH_REQUIRE_RETURN_STATS_IDENTITY");
            if (error.code() == "hpo_toolchain_unavailable" &&
                std::string(error.what()).find("identity is unbound") != std::string::npos &&
                (required == nullptr || std::string(required) != "1")) {
                std::cout << "skipping return-block cases: return-statistics identity is unbound\n";
                return;
            }
            throw;
        }
    }

    // Request on over the full window with a five-point curve. The curve is built by the fake from
    // the CurveEquity input; K = 4 and S = 2 give the sizes (2, 2). The counts match n_b, and the
    // sums and centred moments are derived by hand from the same curve: returns (1, -0.25, 0, 0.25)
    // for equities (1, 2, 1.5, 1.5, 1.875), so block 0 sums to 0.75 with m2 = 0.625^2 + 0.625^2 =
    // 0.78125 and block 1 sums to 0.25 with m2 = 0.125^2 + 0.125^2 = 0.03125.
    {
        BacktestConfiguration configuration = test_configuration();
        configuration.pbo_blocks = 2;
        TrialExecutor executor(plugin, test_dataset(), configuration);
        const auto result =
            executor.execute({{"Length", "14"}, {"CurveEquity", "1,2,1.5,1.5,1.875"}});
        require(result.succeeded(), "full-window block trial failed: " + result.error);
        require(result.report.return_blocks.status == ReturnBlocksStatus::Ok,
                "the full-window block reduction did not report ok");
        require(result.report.return_block_layout.usable, "the layout was not usable");
        require(result.report.return_block_layout.blocks == 2 &&
                    result.report.return_block_layout.intervals == 4,
                "the layout has the wrong S or K");
        require(result.report.return_block_layout.n_b == std::vector<std::int64_t>{2, 2},
                "the block sizes were not the hand-derived (2, 2)");
        // The opening points 0, 2 and 4 carry the fixture's timestamps, 60 seconds apart.
        const std::vector<std::int64_t> expected_times = {
            1'700'000'000'000LL, 1'700'000'120'000LL, 1'700'000'240'000LL};
        require(result.report.return_block_layout.boundary_time_ms == expected_times,
                "the boundary times were not the opening points' timestamps");
        require(result.report.return_blocks.count == std::vector<std::int64_t>{2, 2},
                "the counts did not match n_b");
        require(result.report.return_blocks.sum == std::vector<double>{0.75, 0.25},
                "the block sums were not the hand-derived values");
        require(result.report.return_blocks.m2 == std::vector<double>{0.78125, 0.03125},
                "the centred moments were not the hand-derived values");
    }

    // A shorter prefix with the request on: prefix rungs are never reduced against the full-window
    // block count, so the snapshot carries no payload.
    {
        BacktestConfiguration configuration = test_configuration();
        configuration.pbo_blocks = 2;
        TrialExecutor executor(plugin, test_dataset(), configuration);
        const auto result = executor.execute_prefix(
            {{"Length", "14"}, {"BatchPrefixTest", "1"}}, {}, 1);
        require(result.succeeded(), "prefix block trial failed: " + result.error);
        require(result.report.return_blocks.status == ReturnBlocksStatus::NotRequested,
                "a prefix rung was reduced against the full-window block count");
        require(!result.report.return_block_layout.usable, "a prefix rung carried a layout");
    }

    // A curve too short for S: the two-point default curve has K = 1 < S = 4, so the request cannot
    // be served. The call returns normally with a refusal status in the snapshot and never throws,
    // so requesting blocks cannot turn the trial into a failure.
    {
        BacktestConfiguration configuration = test_configuration();
        configuration.pbo_blocks = 4;
        TrialExecutor executor(plugin, test_dataset(), configuration);
        const auto result = executor.execute({{"Length", "14"}});
        require(result.succeeded(), "short-curve block trial failed: " + result.error);
        require(result.report.return_blocks.status == ReturnBlocksStatus::UnusableLayout,
                "a curve too short for S did not carry the refusal status");
        require(result.report.return_blocks.count.empty(), "a refused reduction carried counts");
        require(!result.report.return_block_layout.usable, "a refused request carried a layout");
    }
}

void test_missing_timezone_symbol(const std::filesystem::path& plugin_path) {
    auto plugin = std::make_shared<const StrategyPlugin>(plugin_path);
    FakeCounters counters(plugin_path);
    BacktestConfiguration legacy_configuration = test_configuration();
    legacy_configuration.chart_timezone.clear();
    TrialExecutor legacy_executor(plugin, test_dataset(), legacy_configuration);
    const auto legacy = legacy_executor.execute({{"Length", "14"}});
    require(legacy.succeeded(), "plugin without optional timezone failed in legacy UTC mode");
    require_near(legacy.report.net_profit, 114.0,
                 "plugin without optional timezone returned the wrong result");

    TrialExecutor timezone_executor(plugin, test_dataset(), test_configuration());
    require_throws_containing([&] { (void)timezone_executor.execute({{"Length", "14"}}); },
                              "does not support a chart timezone",
                              "non-empty chart timezone did not require plugin support");
    require(counters.active_handles() == 0,
            "strategy handle leaked after missing-timezone failure");
    require(counters.lifetime_violations() == 0,
            "missing-timezone failure broke teardown ordering");
}

BacktestConfiguration lot_grid_configuration(const pineforge::hpo::SymbolInfo& info) {
    BacktestConfiguration configuration = test_configuration();
    configuration.chart_timezone.clear();
    configuration.symbol_info = info;
    return configuration;
}

void test_lot_grid_metadata(const std::filesystem::path& plugin_path) {
    auto plugin = std::make_shared<const StrategyPlugin>(plugin_path);
    FakeCounters counters(plugin_path);

    pineforge::hpo::SymbolInfo full;
    full.mintick = 0.5;
    full.pointvalue = 2.0;
    full.timezone = "UTC";
    full.session = "24x7";
    // Inputs and overrides first; then qty_step and mincontract, each only when it is given and
    // with its own value; then mintick and the rest. The fake flags any other order, which fails
    // the trial. It adds 1000 * qty_step + 10 * mincontract to 14 + 100 + (0.5 * 100 + 2 + 10 +
    // 20) = 196.
    struct Lot {
        std::optional<double> qty_step;
        std::optional<double> mincontract;
        std::vector<std::string> calls;
        double net_profit;
    };
    const std::vector<Lot> lots = {
        {std::nullopt, std::nullopt, {}, 196.0},
        {std::nullopt, 0.25, {"mincontract=0.25"}, 198.5},
        {0.125, std::nullopt, {"qty_step=0.125"}, 321.0},
        {0.125, 0.5, {"qty_step=0.125", "mincontract=0.5"}, 326.0},
    };
    for (const auto& lot : lots) {
        pineforge::hpo::SymbolInfo info = full;
        info.qty_step = lot.qty_step;
        info.mincontract = lot.mincontract;
        counters.reset_metadata();
        TrialExecutor executor(plugin, test_dataset(), lot_grid_configuration(info));
        const auto trial = executor.execute({{"Length", "14"}}, {{"initial_capital", "100000"}});
        require(trial.succeeded(), "lot-size trial failed: " + trial.error);
        require(counters.metadata() == lot.calls,
                "qty_step and mincontract were not handed over as they are given");
        require_near(trial.report.net_profit, lot.net_profit, "lot-size trial result is wrong");
    }

    // Only the lot size: metadata is applied and no other symbol setter is called.
    pineforge::hpo::SymbolInfo only_grid;
    only_grid.mincontract = 0.125;
    counters.reset_metadata();
    TrialExecutor grid_only(plugin, test_dataset(), lot_grid_configuration(only_grid));
    const auto lone = grid_only.execute({{"Length", "14"}}, {{"initial_capital", "100000"}});
    require(lone.succeeded(), "grid-only trial failed: " + lone.error);
    require(counters.metadata() == std::vector<std::string>{"mincontract=0.125"},
            "grid-only symbol info applied the wrong metadata");
    require_near(lone.report.net_profit, 14.0 + 100.0 + 1.25, "grid-only result is wrong");

    // Invalid sizes never reach the plugin.
    for (const auto member :
         {&pineforge::hpo::SymbolInfo::qty_step, &pineforge::hpo::SymbolInfo::mincontract}) {
        for (const double bad : {0.0, -0.25, std::nan(""), HUGE_VAL, -HUGE_VAL}) {
            pineforge::hpo::SymbolInfo invalid = full;
            invalid.*member = bad;
            counters.reset_metadata();
            TrialExecutor rejected(plugin, test_dataset(), lot_grid_configuration(invalid));
            require_throws_containing([&] { (void)rejected.execute({{"Length", "14"}}); },
                                      "finite and positive", "an invalid lot size was accepted");
            require(counters.metadata().empty(), "an invalid lot size reached the plugin");
        }
    }
    require(counters.active_handles() == 0, "strategy handle leaked after lot-grid trials");
    require(counters.lifetime_violations() == 0, "lot-grid failure broke teardown ordering");
}

void test_missing_metadata_symbol(const std::filesystem::path& plugin_path) {
    auto plugin = std::make_shared<const StrategyPlugin>(plugin_path);
    FakeCounters counters(plugin_path);

    // With neither mincontract nor series_origin_ms, all existing symbol fields still work.
    pineforge::hpo::SymbolInfo info;
    info.mintick = 0.5;
    info.pointvalue = 2.0;
    info.timezone = "UTC";
    info.session = "24x7";
    TrialExecutor legacy(plugin, test_dataset(), lot_grid_configuration(info));
    const auto result = legacy.execute({{"Length", "14"}}, {{"initial_capital", "100000"}});
    require(result.succeeded(),
            "plugin without metadata failed with no declared metadata: " + result.error);
    require_near(result.report.net_profit, 14.0 + 100.0 + 82.0,
                 "plugin without metadata returned the wrong result");
    require(counters.metadata().empty(), "undeclared metadata reached a plugin without the setter");

    // With a mincontract it fails loudly instead of running without the grid.
    info.mincontract = 0.25;
    TrialExecutor gridded(plugin, test_dataset(), lot_grid_configuration(info));
    require_throws_containing([&] { (void)gridded.execute({{"Length", "14"}}); },
                              "strategy_set_syminfo_metadata",
                              "mincontract ran silently without a plugin lot-size setter");
    require_throws_containing([&] { (void)gridded.execute({{"Length", "14"}}); }, "mincontract",
                              "the missing-setter error does not name syminfo.mincontract");
    // An origin alone requires the same optional symbol and the same typed failure shape.
    info.mincontract.reset();
    info.series_origin_ms = 1700000000000;
    TrialExecutor with_origin(plugin, test_dataset(), lot_grid_configuration(info));
    bool refused = false;
    try {
        (void)with_origin.execute({{"Length", "14"}});
    } catch (const pineforge::hpo::HpoError& error) {
        const auto reason = error.args().find("reason");
        refused = error.code() == "hpo_plugin_invalid" &&
                  error.origin() == pineforge::hpo::FailureOrigin::Hpo &&
                  error.args().size() == 1 && reason != error.args().end() &&
                  std::get<std::string>(reason->second.value()) == "setter_missing" &&
                  std::string(error.what()).find("syminfo.series_origin_ms") != std::string::npos &&
                  std::string(error.what()).find("strategy_set_syminfo_metadata") !=
                      std::string::npos;
    }
    require(refused, "declared origin did not require the metadata setter with a typed error");
    // Every other member names itself and the setter it needs.
    using Info = pineforge::hpo::SymbolInfo;
    const std::vector<std::pair<std::function<void(Info&)>, std::string>> members = {
        {[](Info& wanted) { wanted.qty_step = 0.25; },
         "syminfo.qty_step needs strategy_set_syminfo_metadata"},
        {[](Info& wanted) { wanted.metadata = {{"employees", 7.0}}; },
         "syminfo.employees needs strategy_set_syminfo_metadata"},
        {[](Info& wanted) { wanted.strings = {{"country", "US"}}; },
         "syminfo.country needs strategy_set_syminfo_string"},
        {[](Info& wanted) { wanted.session_corrections = {{20291224, "0930-1300"}}; },
         "syminfo.session_corrections needs strategy_add_syminfo_session_correction"},
        {[](Info& wanted) { wanted.session_holidays = {20291225}; },
         "syminfo.session_holidays needs strategy_add_syminfo_session_holiday"},
        {[](Info& wanted) { wanted.currency_rates = {{"EUR", "JPY", {1}, {160.25}}}; },
         "syminfo.currency_rates needs strategy_set_currency_rate_series"},
    };
    for (const auto& member : members) {
        Info wanted;
        member.first(wanted);
        TrialExecutor executor(plugin, test_dataset(), lot_grid_configuration(wanted));
        require_throws_containing([&] { (void)executor.execute({{"Length", "14"}}); },
                                  member.second, "a symbol member ran without its setter");
    }
    // The record's other fields go where the plugin can take them; the report only warns where it
    // can't.
    Info others;
    others.other_fields = {{"description", std::string("ACME")}, {"pricescale", 100.0}};
    TrialExecutor without(plugin, test_dataset(), lot_grid_configuration(others));
    const auto kept = without.execute({{"Length", "14"}});
    require(kept.succeeded(), "other fields failed a plugin without their setters: " + kept.error);
    require(counters.active_handles() == 0,
            "strategy handle leaked after missing-metadata failure");
    require(counters.lifetime_violations() == 0,
            "missing-metadata failure broke teardown ordering");
}

void test_series_origin_metadata(const std::filesystem::path& plugin_path) {
    auto plugin = std::make_shared<const StrategyPlugin>(plugin_path);
    FakeCounters counters(plugin_path);
    pineforge::hpo::SymbolInfo info;
    info.qty_step = 0.25;
    info.mincontract = 0.25;
    info.series_origin_ms = 1700000000000;
    info.mintick = 0.5;
    info.pointvalue = 2.0;
    info.timezone = "UTC";
    info.session = "24x7";
    counters.reset_metadata();
    TrialExecutor declared(plugin, test_dataset(), lot_grid_configuration(info));
    const auto result = declared.execute({{"Length", "14"}}, {{"initial_capital", "100000"}});
    require(result.succeeded(), "series-origin trial failed: " + result.error);
    // The fake rejects metadata after mintick or inputs/overrides after metadata.
    require(counters.metadata() == std::vector<std::string>{
                "qty_step=0.25", "mincontract=0.25", "series_origin_ms=1700000000000"},
            "series origin did not follow the lot grid with its exact value");
    require_near(result.report.net_profit, 450.2, "series-origin trial result is wrong");

    info.series_origin_ms.reset();
    counters.reset_metadata();
    TrialExecutor undeclared(plugin, test_dataset(), lot_grid_configuration(info));
    const auto plain = undeclared.execute({{"Length", "14"}}, {{"initial_capital", "100000"}});
    require(plain.succeeded(), "undeclared-origin trial failed: " + plain.error);
    require(counters.metadata() ==
                std::vector<std::string>{"qty_step=0.25", "mincontract=0.25"},
            "undeclared origin changed the existing metadata calls");
    require_near(plain.report.net_profit, 448.5, "undeclared origin changed the existing result");

    const std::array<std::pair<std::int64_t, std::string>, 3> origins{{
        {1, "series_origin_ms=1"},
        {1900000000000, "series_origin_ms=1900000000000"},
        {9007199254740991, "series_origin_ms=9007199254740991"},
    }};
    for (const auto& origin : origins) {
        pineforge::hpo::SymbolInfo only_origin;
        only_origin.series_origin_ms = origin.first;
        counters.reset_metadata();
        TrialExecutor executor(plugin, test_dataset(), lot_grid_configuration(only_origin));
        const auto trial = executor.execute({{"Length", "14"}});
        require(trial.succeeded(), "positive origin was refused: " + trial.error);
        require(counters.metadata() == std::vector<std::string>{origin.second},
                "origin-only symbol info did not forward the literal epoch milliseconds");
    }
    const std::array<std::int64_t, 3> invalid_origins{{0, -1, 9007199254740992}};
    for (const auto bad : invalid_origins) {
        info.series_origin_ms = bad;
        counters.reset_metadata();
        TrialExecutor executor(plugin, test_dataset(), lot_grid_configuration(info));
        require_throws_containing([&] { (void)executor.execute({{"Length", "14"}}); },
                                  "syminfo.series_origin_ms must be a positive integer",
                                  "invalid origin was accepted");
        require(counters.metadata().empty(), "invalid origin reached the plugin");
    }
    require(counters.active_handles() == 0, "series-origin trials leaked a strategy handle");
    require(counters.lifetime_violations() == 0, "series-origin trials broke teardown ordering");
}

void test_session_calendar_metadata(const std::filesystem::path& plugin_path) {
    using Days = std::vector<std::pair<std::int64_t, std::int64_t>>;
    auto plugin = std::make_shared<const StrategyPlugin>(plugin_path);
    FakeCounters counters(plugin_path);
    // Invented days; the second closes early. The fake rejects metadata after mintick.
    pineforge::hpo::SymbolInfo info;
    info.series_origin_ms = 1893456000000;
    info.session_calendar = {{1893594600000, 1893618000000}, {1893681000000, 1893691800000}};
    info.mintick = 0.5;
    counters.reset_metadata();
    TrialExecutor declared(plugin, test_dataset(), lot_grid_configuration(info));
    const auto result = declared.execute({{"Length", "14"}});
    require(result.succeeded(), "session-calendar trial failed: " + result.error);
    require(counters.metadata() ==
                std::vector<std::string>{"series_origin_ms=1893456000000",
                                         "symbol_calendar_days=2",
                                         "symbol_calendar_open:0=1893594600000",
                                         "symbol_calendar_close:0=1893618000000",
                                         "symbol_calendar_open:1=1893681000000",
                                         "symbol_calendar_close:1=1893691800000"},
            "session calendar days did not follow series_origin_ms with their exact values");

    // A day may open at the previous close, and days before 1970 are negative.
    pineforge::hpo::SymbolInfo edges;
    edges.session_calendar = {{-86400000, 0}, {0, 86400000}};
    counters.reset_metadata();
    TrialExecutor adjacent(plugin, test_dataset(), lot_grid_configuration(edges));
    const auto touching = adjacent.execute({{"Length", "14"}});
    require(touching.succeeded(), "adjacent session days were refused: " + touching.error);
    require(counters.metadata() == std::vector<std::string>{"symbol_calendar_days=2",
                                                            "symbol_calendar_open:0=-86400000",
                                                            "symbol_calendar_close:0=0",
                                                            "symbol_calendar_open:1=0",
                                                            "symbol_calendar_close:1=86400000"},
            "adjacent session days were not forwarded with their exact values");

    const std::array<std::pair<Days, std::string>, 4> invalid_calendars{{
        {{{-9007199254740992, 0}},
         "syminfo.symbol_calendar_open:0 must be an integer below 2^53 in magnitude"},
        {{{0, 9007199254740992}},
         "syminfo.symbol_calendar_close:0 must be an integer below 2^53 in magnitude"},
        {{{1893618000000, 1893618000000}},
         "syminfo.symbol_calendar_close:0 must be after syminfo.symbol_calendar_open:0"},
        {{{1893594600000, 1893618000000}, {1893617999999, 1893691800000}},
         "syminfo.symbol_calendar_open:1 must not be before syminfo.symbol_calendar_close:0"},
    }};
    for (const auto& calendar : invalid_calendars) {
        pineforge::hpo::SymbolInfo invalid = info;
        invalid.session_calendar = calendar.first;
        counters.reset_metadata();
        TrialExecutor rejected(plugin, test_dataset(), lot_grid_configuration(invalid));
        require_throws_containing([&] { (void)rejected.execute({{"Length", "14"}}); },
                                  calendar.second, "an invalid session calendar was accepted");
        require(counters.metadata().empty(), "an invalid session calendar reached the plugin");
    }
    require(counters.active_handles() == 0, "session-calendar trials leaked a strategy handle");
    require(counters.lifetime_violations() == 0,
            "session-calendar trials broke teardown ordering");
}

void test_symbol_members(const std::filesystem::path& plugin_path) {
    using pineforge::hpo::SymbolInfo;
    auto plugin = std::make_shared<const StrategyPlugin>(plugin_path);
    FakeCounters counters(plugin_path);
    // Invented days: one closes early, two are without trading. A later entry of the same name
    // follows the earlier one, so the engine keeps it.
    SymbolInfo info;
    info.qty_step = 0.125;
    info.mincontract = 0.5;
    info.series_origin_ms = 1893456000000;
    info.session_calendar = {{1893594600000, 1893618000000}};
    info.strings = {
        {"country", "US"}, {"session_kind", "regular"}, {"unknown", "x"}, {"country", "TW"}};
    info.metadata = {{"employees", 7.0}, {"mincontract", 0.25}};
    info.mintick = 0.5;
    info.pointvalue = 2.0;
    info.timezone = "UTC";
    info.session = "24x7";
    info.session_corrections = {{20291224, "0930-1300"}};
    info.session_holidays = {20291225, 20300101};
    info.currency_rates = {{"EUR", "JPY", {1700000000000, 1700086400000}, {160.25, 161.0}},
                           {"GBP", "USD", {}, {}}};
    info.other_fields = {{"sector", std::string("Technology")}, {"employees", 3.0}};
    info.variable_tick_size = std::make_shared<const pineforge::hpo::PriceTickTable>(
        std::vector<double>{10.0}, std::vector<double>{0.25, 2.0});
    TrialExecutor executor(plugin, test_dataset(), lot_grid_configuration(info));
    const auto trial = executor.execute(
        {{"Length", "14"},
         {"ExpectedSymbolCalls",
          "qty_step mincontract series_origin_ms symbol_calendar_days symbol_calendar_open:0 "
          "symbol_calendar_close:0 sector=Technology employees "
          "country=US session_kind=regular unknown=x country=TW "
          "employees mincontract mintick pointvalue timezone session "
          "correction 20291224 0930-1300 holiday 20291225 holiday 20300101 "
          "rates EUR JPY 1700000000000=160.25 1700086400000=161 rates GBP USD "
          "tick_table 0.25 10 2"}});
    require(trial.succeeded(), "symbol members were not applied as given: " + trial.error);

    // The members that decide when the script trades must be kept; another one that isn't kept
    // changes nothing.
    const auto run = [&](const SymbolInfo& wanted) {
        TrialExecutor single(plugin, test_dataset(), lot_grid_configuration(wanted));
        return single.execute({{"Length", "14"}});
    };
    for (const std::string name : {"session_kind", "regular_hours", "extended_hours"}) {
        SymbolInfo wanted;
        wanted.strings = {{name, "REFUSE"}};
        require_throws_containing([&] { (void)run(wanted); }, "the engine refused syminfo." + name,
                                  "refused trading hours were ignored");
    }
    SymbolInfo unkept;
    unkept.strings = {{"country", "REFUSE"}, {"unknown", "x"}};
    const auto without = run(unkept);
    require(without.succeeded(), "a text member that isn't kept failed the trial: " + without.error);
    require_near(without.report.net_profit, 114.0, "a text member changed the result");
    SymbolInfo early;
    early.session_corrections = {{20291224, "REFUSE"}};
    require_throws_containing([&] { (void)run(early); },
                              "the engine refused syminfo.session_corrections date 20291224",
                              "a refused early close was ignored");
    SymbolInfo closed;
    closed.session_holidays = {20291225, 19000230};
    require_throws_containing([&] { (void)run(closed); },
                              "the engine refused syminfo.session_holidays date 19000230",
                              "a refused holiday was ignored");
    SymbolInfo same_codes;
    same_codes.currency_rates = {{"EUR", "EUR", {1}, {1.0}}};
    require_throws_containing([&] { (void)run(same_codes); },
                              "the engine refused syminfo.currency_rates from EUR to EUR",
                              "a refused pair of currencies was ignored");
    SymbolInfo uneven;
    uneven.currency_rates = {{"EUR", "JPY", {1, 2}, {160.25}}};
    require_throws_containing([&] { (void)run(uneven); }, "one rate for each time",
                              "a pair without a rate for each time was accepted");
    SymbolInfo code;
    code.currency_rates = {{std::string("E\0R", 3), "JPY", {1}, {160.25}}};
    require_throws_containing([&] { (void)run(code); }, "NUL", "a code with NUL was accepted");
    SymbolInfo broken;
    broken.strings = {{"country", std::string("U\0S", 3)}};
    require_throws_containing([&] { (void)run(broken); }, "NUL", "a text with NUL was accepted");
    require(counters.active_handles() == 0, "symbol members leaked a strategy handle");
    require(counters.lifetime_violations() == 0, "symbol members broke teardown ordering");
}

void test_chart_feeds(const std::filesystem::path& plugin_path,
                      const std::filesystem::path& legacy_path) {
    using pineforge::hpo::SymbolFeeds;
    auto plugin = std::make_shared<const StrategyPlugin>(plugin_path);
    FakeCounters counters(plugin_path);
    const auto dataset = test_dataset();
    pineforge::hpo::SymbolFeed feed;
    feed.timeframe = "1D";
    feed.bars.assign(dataset->data(), dataset->data() + dataset->size());
    for (const auto& bar : feed.bars)
        feed.close_ms.push_back(bar.timestamp + 86'400'000);
    // This configuration aggregates the chart from 1 to 5 minutes, which the bars of another
    // symbol don't allow.
    const auto configured = [](SymbolFeeds feeds) {
        auto configuration = test_configuration();
        configuration.chart_timezone.clear();
        configuration.symbol_feeds = std::make_shared<const SymbolFeeds>(std::move(feeds));
        return configuration;
    };
    TrialExecutor executor(plugin, dataset, configured({{"", {}, {feed}}}));
    for (int repeat = 0; repeat < 2; ++repeat) {
        const auto trial = executor.execute({{"Length", "14"}});
        require(trial.succeeded(), "the chart's own feed failed a trial: " + trial.error);
        // The fake adds ten times each close of a chart feed: 14 + 100 + 10 * (101 + 102).
        require_near(trial.report.net_profit, 2144.0, "the chart's own feed did not arrive");
    }
    require_throws_containing(
        [&] { TrialExecutor other(plugin, dataset, configured({{"TEST:OTHER", {}, {feed}}})); },
        "request.security of another symbol needs the chart's own bars as input",
        "another symbol's bars were accepted on an aggregated chart");
    require_throws_containing(
        [&] {
            TrialExecutor facts(plugin, dataset,
                                configured({{"", {{"currency", std::string("USD")}}, {feed}}}));
        },
        "takes its facts from the symbol info", "facts of the chart's own symbol were accepted");
    feed.timeframe = "7";
    require_throws_containing(
        [&] { TrialExecutor refused(plugin, dataset, configured({{"", {}, {feed}}})); },
        "the engine refused the chart's own feed at 7: deliberate chart feed refusal",
        "a refused chart feed was accepted");
    const auto legacy = std::make_shared<const StrategyPlugin>(legacy_path);
    require_throws_containing(
        [&] { TrialExecutor missing(legacy, dataset, configured({{"", {}, {feed}}})); },
        "strategy library has no strategy_set_native_security_feed",
        "a chart feed ran without its setter");
    require(counters.active_handles() == 0, "chart feeds leaked a strategy handle");
    require(counters.lifetime_violations() == 0, "chart feeds broke teardown ordering");
}

void test_trade_start_and_finer_bars(const std::filesystem::path& plugin_path,
                                     const std::filesystem::path& legacy_path) {
    using pineforge::hpo::EngineError;
    StrategyPlugin source(plugin_path);
    StrategyPlugin moved(std::move(source));
    StrategyPlugin assigned(plugin_path);
    assigned = std::move(moved);
    auto plugin = std::make_shared<const StrategyPlugin>(std::move(assigned));
    FakeCounters counters(plugin_path);
    const auto configured = [](std::optional<std::int64_t> start, const std::string& timeframe) {
        auto configuration = test_configuration();
        configuration.chart_timezone.clear();
        configuration.trade_start_ms = start;
        if (!timeframe.empty()) {
            configuration.aux_security_feed = test_dataset();
            configuration.aux_security_input_timeframe = timeframe;
        }
        return configuration;
    };
    // The fake adds the start as a number, and 100 times each close of the finer bars.
    for (const auto& [start, timeframe, profit] :
         std::vector<std::tuple<std::optional<std::int64_t>, std::string, double>>{
             {std::nullopt, "", 114.0},
             {7000, "", 7114.0},
             {-7000, "", -6886.0},
             {std::nullopt, "15S", 20414.0},
             {7000, "15S", 27414.0}}) {
        TrialExecutor executor(plugin, test_dataset(), configured(start, timeframe));
        for (int repeat = 0; repeat < 2; ++repeat) {
            const auto trial = executor.execute({{"Length", "14"}});
            require(trial.succeeded(), "a trade start or finer bars failed a trial: " + trial.error);
            require_near(trial.report.net_profit, profit, "a trade start or finer bars got lost");
        }
    }
    bool refused = false;
    try {
        TrialExecutor executor(plugin, test_dataset(), configured(std::nullopt, "REFUSE"));
    } catch (const EngineError& error) {
        refused = error.code() == "security_feed_refused" &&
                  std::string(error.what()) == "--aux-security-feed: the engine refused the bars: "
                                               "deliberate finer bars refusal";
    }
    require(refused, "finer bars that the engine refuses did not stop the study before a trial");
    const auto legacy = std::make_shared<const StrategyPlugin>(legacy_path);
    require_throws_containing(
        [&] { TrialExecutor missing(legacy, test_dataset(), configured(7000, "")); },
        "strategy library has no strategy_set_trade_start_time",
        "a trade start was accepted without its setter");
    require_throws_containing(
        [&] { TrialExecutor missing(legacy, test_dataset(), configured(std::nullopt, "15S")); },
        "strategy library has no strategy_set_aux_security_feed",
        "finer bars were accepted without their setter");
    require(counters.active_handles() == 0, "a trade start or finer bars leaked a strategy handle");
    require(counters.lifetime_violations() == 0,
            "a trade start or finer bars broke teardown ordering");
}

void test_optional_failure_symbols(const std::filesystem::path& legacy_path,
                                   const std::filesystem::path& coded_path,
                                   const std::filesystem::path& status_path) {
    using pineforge::hpo::StrategyPlugin;
    using pineforge::hpo::TrialExecutor;
    FakeCounters counters(coded_path);
    StrategyPlugin source(coded_path);
    auto moved = std::make_shared<StrategyPlugin>(std::move(source));
    TrialExecutor executor(moved, test_dataset(), test_configuration());
    const auto failed = executor.execute({{"Length", "14"}, {"FailureMode", "silent"}});
    require(!failed.succeeded() && failed.error.empty(), "silent runtime error was scored");
    require(failed.error_code == "strategy_runtime_error" && failed.error_args == "{}",
            "move construction lost the optional failure getters");
    require(failed.report.net_profit == 0, "failed partial report was snapshotted");
    require_throws_containing([&] { (void)executor.execute({{"Unknown", "14"}}); },
                              "unknown input key", "move lost checked input setter");
    auto assigned = std::make_shared<StrategyPlugin>(legacy_path);
    *assigned = std::move(*moved);
    TrialExecutor reassigned(assigned, test_dataset(), test_configuration());
    require(reassigned.execute({{"Length", "14"}, {"FailureMode", "code_only"}}).error_code ==
                "strategy_runtime_error",
            "move assignment lost the optional code getter");
    *assigned = StrategyPlugin(legacy_path);
    const auto legacy = reassigned.execute({{"Length", "14"}, {"FailureMode", "text_only"}});
    require(!legacy.succeeded() && !legacy.error_code && !legacy.error_args,
            "legacy plugin did not preserve null metadata after move assignment");
    *assigned = StrategyPlugin(status_path);
    const auto status = reassigned.execute({{"Length", "14"}, {"FailureMode", "silent"}});
    require(!status.succeeded() && !status.error_code && !status.error_args,
            "status-only plugin did not detect the silent failure");
    require(counters.active_handles() == 0 && counters.outstanding_reports() == 0,
            "failed run or checked setter leaked a handle or report");
    require(counters.lifetime_violations() == 0, "failure broke report-before-handle teardown");
}

void test_checked_input_diagnostic(const std::filesystem::path& coded_path) {
    auto plugin = std::make_shared<const StrategyPlugin>(coded_path);
    TrialExecutor executor(plugin, test_dataset(), test_configuration());
    const auto refusal = [&](const ParameterValues& inputs, const ParameterValues& overrides,
                             const std::string& entrypoint) {
        try {
            (void)executor.execute(inputs, overrides);
        } catch (const pineforge::hpo::EngineError& error) {
            const auto expected = "{\"entrypoint\":\"" + entrypoint +
                                  "\",\"reason\":\"value_below_minimum\"}";
            require(error.code() == "setting_rejected" &&
                        error.origin() == pineforge::hpo::FailureOrigin::Engine &&
                        error.raw_args() == expected,
                    "checked range refusal lost its engine metadata");
            return std::string(error.what());
        }
        throw std::runtime_error("checked range refusal was ignored");
    };
    const auto message = refusal({{"BoundedInputs", "1"}, {"FixedNumber", "-27"}},
                                 {{"initial_capital", "123456"}}, "strategy_set_input");
    require(message == "value below minimum for input 'FixedNumber'",
            "input refusal did not identify just the rejected input and reason");
    const ParameterValues valid{{"commission_value", "0"}, {"initial_capital", "123456"}};
    require(executor.execute({{"Length", "14"}}, valid).succeeded(),
            "a zero commission was rejected");
    for (const std::string key : {"initial_capital", "commission_value"}) {
        auto overrides = valid;
        overrides[key] = "-27";
        const auto reason = refusal({{"Length", "14"}}, overrides, "strategy_set_override");
        require(reason == "value below minimum for override '" + key + "'",
                "expected the rejected override '" + key + "', got: " + reason);
    }
    require(executor.execute({{"Length", "101"}}).succeeded(),
            "an unbounded strategy inherited another trial's input limits");
}

void test_checked_factory_refusals(const std::filesystem::path& path) {
    FakeCounters counters(path);
    pineforge::hpo::StrategyPlugin plugin(path);
    for (const auto* refusal : {"invalid_argument", "unsupported", "run_failed", "partial"}) {
        ::setenv("PFH_TEST_CREATE_REFUSED", refusal, 1);
        bool refused = false;
        try {
            plugin.create_strategy();
        } catch (const pineforge::hpo::HpoError& error) {
            refused = error.code() == "hpo_strategy_create_failed" && error.args().empty() &&
                      error.origin() == pineforge::hpo::FailureOrigin::Hpo;
        }
        ::unsetenv("PFH_TEST_CREATE_REFUSED");
        require(refused, "checked factory status was misclassified");
        require(counters.active_handles() == 0, "failed checked factory leaked a partial handle");
    }
}

class ScratchCalls final {
public:
    explicit ScratchCalls(const std::filesystem::path& path) {
        handle_ = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        require(handle_ != nullptr, "cannot open scratch fixture");
        reset_ = load<void (*)()>("fake_scratch_reset");
        count_ = load<int (*)()>("fake_scratch_call_count");
        call_ = load<const char* (*)(int)>("fake_scratch_call");
        descriptor_count_ = load<int (*)()>("fake_scratch_descriptor_count");
        descriptor_ =
            load<int (*)(int, unsigned char*, std::size_t)>("fake_scratch_descriptor");
        refuse_ = load<void (*)(const char*, const char*)>("fake_scratch_refuse");
    }
    ~ScratchCalls() { ::dlclose(handle_); }
    void reset() const { reset_(); }
    void refuse(const char* code, const char* args) const { refuse_(code, args); }
    std::vector<std::string> calls() const {
        std::vector<std::string> result;
        for (int index = 0; index < count_(); ++index)
            result.emplace_back(call_(index));
        return result;
    }
    void require_descriptors(int expected_count) const {
        // Independent wire bytes: four native-endian uint32 headers, eleven zero uint64 maxima.
        // Do not build this expectation with the product's descriptor or setter.
        std::array<unsigned char, 104> expected{};
        const std::array<std::pair<std::size_t, std::uint32_t>, 4> headers{{
            {0, 104}, {4, 1}, {8, 1}, {12, 0},
        }};
        for (const auto& field : headers)
            std::memcpy(expected.data() + field.first, &field.second, sizeof(field.second));
        require(descriptor_count_() == expected_count, "wrong number of scratch descriptors");
        for (int index = 0; index < expected_count; ++index) {
            std::array<unsigned char, 104> actual{};
            require(descriptor_(index, actual.data(), actual.size()) == 0,
                    "fixture did not return its recorded descriptor");
            require(actual == expected, "bounded-memory default descriptor bytes differ");
        }
    }

private:
    template <typename Function>
    Function load(const char* name) {
        auto* symbol = ::dlsym(handle_, name);
        require(symbol != nullptr, std::string("missing scratch fixture export: ") + name);
        return reinterpret_cast<Function>(symbol);
    }
    void* handle_ = nullptr;
    void (*reset_)() = nullptr;
    int (*count_)() = nullptr;
    const char* (*call_)(int) = nullptr;
    int (*descriptor_count_)() = nullptr;
    int (*descriptor_)(int, unsigned char*, std::size_t) = nullptr;
    void (*refuse_)(const char*, const char*) = nullptr;
};

class ArenaEnvironment final {
public:
    ArenaEnvironment() {
        if (const char* value = std::getenv("PF_SCRATCH_ARENA_FD"))
            saved_ = value;
        set(nullptr);
    }
    ~ArenaEnvironment() {
        if (saved_)
            ::setenv("PF_SCRATCH_ARENA_FD", saved_->c_str(), 1);
        else
            ::unsetenv("PF_SCRATCH_ARENA_FD");
    }
    void set(const char* value) const {
        const int status = value ? ::setenv("PF_SCRATCH_ARENA_FD", value, 1)
                                 : ::unsetenv("PF_SCRATCH_ARENA_FD");
        require(status == 0, "cannot configure fixture arena environment");
    }

private:
    std::optional<std::string> saved_;
};

void test_jailed_handle_preparation(const std::filesystem::path& path,
                                    const std::filesystem::path& no_tables,
                                    const std::filesystem::path& no_arena) {
    using pineforge::hpo::EngineError;
    using pineforge::hpo::FailureOrigin;
    using pineforge::hpo::HpoError;
    using pineforge::hpo::TrialExecutionStatus;
    ArenaEnvironment environment;
    ScratchCalls calls(path);
    FakeCounters counters(path);
    // Exercise both move operations; optional pointers must survive each one.
    StrategyPlugin source(path);
    StrategyPlugin moved(std::move(source));
    StrategyPlugin assigned(path);
    assigned = std::move(moved);
    auto plugin = std::make_shared<const StrategyPlugin>(std::move(assigned));
    auto dataset = test_dataset();
    BacktestConfiguration configuration = test_configuration();
    configuration.input_timeframe = "1";
    configuration.script_timeframe = "1";
    configuration.chart_timezone = "UTC";
    configuration.symbol_info = pineforge::hpo::SymbolInfo{};
    configuration.symbol_info->mintick = 0.01;
    pineforge::hpo::SymbolFeed feed;
    feed.timeframe = "1";
    feed.bars.assign(dataset->data(), dataset->data() + dataset->size());
    for (const auto& bar : feed.bars)
        feed.close_ms.push_back(bar.timestamp + 60'000);
    configuration.symbol_feeds = std::make_shared<const pineforge::hpo::SymbolFeeds>(
        pineforge::hpo::SymbolFeeds{{"TEST:OTHER", {{"currency", std::string("USD")}}, {feed}}});
    const ParameterValues inputs{
        {"BatchPrefixJitter", "0"}, {"BatchPrefixTest", "1"}, {"Length", "14"}};
    const ParameterValues overrides{{"initial_capital", "100000"}};
    const std::vector<std::string> feeds_validation{"create", "facts", "feed", "free"};
    const std::vector<std::string> ordinary{
        "create", "timezone", "override", "input", "input", "input", "mintick", "facts", "feed",
        "run", "free"};
    const std::vector<std::string> jailed{
        "create", "timezone", "override", "input", "input", "input", "mintick", "facts", "feed",
        "tables", "arena", "run", "free"};
    calls.reset();
    const TrialExecutor unjailed(plugin, dataset, configuration);
    require(calls.calls() == feeds_validation, "unjailed constructor changed its handle calls");
    calls.reset();
    require(unjailed.execute(inputs, overrides).succeeded(), "unjailed scratch fixture failed");
    require(calls.calls() == ordinary, "unjailed trial called a scratch export");
    calls.require_descriptors(0);
    // Old plugins missing either jailed export remain usable outside the jailed profile.
    for (const auto& missing : {no_tables, no_arena}) {
        auto legacy = std::make_shared<const StrategyPlugin>(missing);
        const TrialExecutor executor(legacy, dataset, test_configuration());
        require(executor.execute(inputs, overrides).succeeded(),
                "optional scratch export became mandatory without the environment variable");
    }
    for (const char* present : {"5", ""}) {
        environment.set(present);
        calls.reset();
        const TrialExecutor executor(plugin, dataset, configuration);
        auto expected = feeds_validation;
        expected.insert(expected.end(), {"create", "tables", "arena", "free"});
        require(calls.calls() == expected, "startup preflight applied settings or ran a trial");
        calls.require_descriptors(1);
        require(counters.active_handles() == 0, "startup preflight leaked its validation handle");
        for (std::size_t count : {dataset->size(), std::size_t{1}}) {
            calls.reset();
            require(executor.execute_prefix(inputs, overrides, count).succeeded(),
                    "jailed trial failed");
            require(calls.calls() == jailed, "settings/tables/arena/run order differs");
            calls.require_descriptors(1);
        }
        // Inject an arbitrary engine-owned envelope after successful startup.
        calls.reset();
        calls.refuse("scratch_capacity_exceeded", R"({"resource":"successor_roots"})");
        const auto failed = executor.execute(inputs, overrides);
        require(failed.status == TrialExecutionStatus::kEngineError &&
                    failed.error_code == "scratch_capacity_exceeded" &&
                    failed.error_args == R"({"resource":"successor_roots"})",
                "per-handle admission did not preserve the trial-level engine failure");
        auto refused = jailed;
        refused.erase(refused.end() - 2);  // Refused admission must never reach run.
        require(calls.calls() == refused, "failed admission ran or leaked a handle");
    }
    environment.set("5");
    calls.reset();
    calls.refuse("report_sink_failed", R"({"reason":"arena_backing"})");
    bool startup_refused = false;
    try {
        const TrialExecutor executor(plugin, dataset, {});
    } catch (const EngineError& error) {
        startup_refused = error.code() == "report_sink_failed" &&
                          error.raw_args() == R"({"reason":"arena_backing"})" &&
                          error.origin() == FailureOrigin::Engine;
    }
    require(startup_refused, "startup swallowed or reclassified the engine refusal");
    require(calls.calls() == std::vector<std::string>{"create", "tables", "arena", "free"},
            "refused startup ran or failed to release its handle");
    const std::array<std::pair<std::filesystem::path, std::string>, 2> omissions{{
        {no_tables, "setter_missing"}, {no_arena, "symbol_missing"},
    }};
    for (const auto& missing : omissions) {
        auto legacy = std::make_shared<const StrategyPlugin>(missing.first);
        bool refused = false;
        try {
            const TrialExecutor executor(legacy, dataset, {});
        } catch (const HpoError& error) {
            const auto reason = error.args().find("reason");
            refused = error.code() == "strategy_library_incompatible" &&
                      error.origin() == FailureOrigin::Engine &&
                      reason != error.args().end() &&
                      std::get<std::string>(reason->second.value()) == missing.second;
        }
        require(refused, "missing jailed export did not refuse with the exact engine envelope");
        FakeCounters legacy_counters(missing.first);
        require(legacy_counters.active_handles() == 0, "missing-export preflight leaked a handle");
    }
    require(counters.active_handles() == 0 && counters.outstanding_reports() == 0 &&
                counters.lifetime_violations() == 0,
            "scratch preparation broke report/handle cleanup");
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3) {
            std::cout << "will follow fixture: " << argv[2] << std::endl;
            refuse_fixture_path(argv[2]);
            test_plugin_entries(argv[1], argv[2]);
            return 0;
        }
        require(argc == 11, "usage: test_engine_adapter <legacy> <no-timezone> <no-metadata> "
                            "<coded> <status> <checked-no-getters> <bad-abi> "
                            "<scratch> <scratch-no-tables> <scratch-no-arena>");
        for (int index = 1; index < argc; ++index)
            std::cout << "will follow fixture: " << argv[index] << '\n';
        for (int index = 1; index < argc; ++index)
            refuse_fixture_path(argv[index]);
        test_dataset_loader();
        test_trial_executor(argv[1]);
        test_bar_magnifier_setting(argv[1], argv[3]);
        test_trades_snapshot(argv[4]);
        test_return_blocks_snapshot(argv[1]);
        test_lot_grid_metadata(argv[1]);
        test_series_origin_metadata(argv[1]);
        test_session_calendar_metadata(argv[1]);
        test_symbol_members(argv[1]);
        test_chart_feeds(argv[1], argv[3]);
        test_trade_start_and_finer_bars(argv[4], argv[3]);
        test_missing_timezone_symbol(argv[2]);
        test_missing_metadata_symbol(argv[3]);
        test_optional_failure_symbols(argv[1], argv[4], argv[5]);
        test_optional_failure_symbols(argv[1], argv[4], argv[6]);
        test_checked_input_diagnostic(argv[4]);
        test_checked_factory_refusals(argv[4]);
        test_checked_factory_refusals(argv[6]);
        require_throws_containing([&] { pineforge::hpo::StrategyPlugin plugin(argv[7]); },
                                  "ABI", "bad ABI plugin was accepted");
        test_jailed_handle_preparation(argv[8], argv[9], argv[10]);
        std::cout << "engine adapter tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "engine adapter test failure: " << error.what() << '\n';
        return 1;
    }
}

#endif
