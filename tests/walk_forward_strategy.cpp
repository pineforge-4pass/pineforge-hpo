// A small strategy with the functions of a compiled one, for the tests of walk-forward. It is long
// while the close is above the average of the last `Length` closes, and every order fills at the
// next chart bar's open. It knows charts in UTC without closed hours only.
//
// Its other inputs:
//   Share        part of the account that a position takes, 1 without it
//   Fee          what every fill costs, as a part of its value
//   FailRun      name of a run that fails, for every Length or for FailLength only
//   FailCode     the engine's code of that failure, strategy_runtime_error without it
//   FailWhile    a file: the run fails only as long as it is there
//   MemoryMark   a file that gets a line with the name and the memory limit of every run
//   BreakRun     name of a run in which the command gets the signal BreakSignal, 9 without it; with
//                the signal 0 the run never ends. The beginning of a name means every run that is
//                called so. The file BreakMark gets a line with the run's name first, and a run
//                that has its line there goes on
//   EndRun       name of a run that ends its own process with the signal EndSignal, 6 without it.
//                With a BreakMark it does so only once, as above
//   PlaceMark    a file that gets a line with the name of every run that has a process of its own
//   Warn         the engine's list of warnings after a run whose name begins with WarnRun, for
//                every Length or for WarnLength only
//   WarnOtherwise the warning list for runs outside that selection
// A run over a selected window is called test:MS after the window's start, every other run train:MS
// after the opening time of the last row that it was given.
#include <pineforge/execution_observer.h>
#include <pineforge/memory_plan.h>
#include <pineforge/pineforge.h>
#include <pineforge/selected_window.h>

#include <algorithm>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <unistd.h>

namespace {

// The process that has loaded this library. A run can have one of its own.
const ::pid_t command = ::getpid();

constexpr double kNone = std::numeric_limits<double>::quiet_NaN();
// The engine numbers its runs; one run per strategy handle needs one number only.
constexpr std::uint64_t kGeneration = 41;
constexpr std::uint64_t kAttempt = 73;
// As in the engine: a smaller limit for all stores is refused, and the refusal names this one.
constexpr std::uint64_t kSmallestLimit = 437'664;

struct Strategy {
    std::map<std::string, std::string> inputs;
    double capital = 1000.0;
    std::int64_t trade_start_ms = std::numeric_limits<std::int64_t>::min();
    std::optional<pf_selected_window_config_v1> window;
    pf_execution_observer_v1 observer{};
    pf_selected_window_counts_v1 counts{};
    std::vector<pf_trade_t> trades;
    std::uint64_t memory_limit = 0;
    std::string error;
    std::string code = "strategy_runtime_error";
    std::string arguments = "{}";
    std::string warnings = "[]";

    std::string text(const char* name, const char* without = "") const {
        const auto found = inputs.find(name);
        return found == inputs.end() ? without : found->second;
    }
    double number(const char* name, const char* without) const {
        return std::stod(text(name, without));
    }
};

Strategy& of(pf_strategy_t handle) { return *static_cast<Strategy*>(handle); }

struct ChartBar {
    std::int64_t time_ms;
    double open;
    double low;
    double close;
};

std::int64_t length_ms(const std::string& timeframe) {
    std::size_t digits = 0;
    const std::int64_t count = std::stoll(timeframe, &digits);
    const std::string unit = timeframe.substr(digits);
    if (unit.empty())
        return count * 60000;
    if (unit == "D")
        return count * 86400000;
    throw std::invalid_argument("the test strategy has no " + timeframe + " chart");
}

std::vector<ChartBar> chart_of(const pf_bar_t* rows, int count, std::int64_t length) {
    std::vector<ChartBar> chart;
    for (int row = 0; row < count; ++row) {
        const std::int64_t open_ms = rows[row].timestamp - rows[row].timestamp % length;
        if (chart.empty() || chart.back().time_ms != open_ms)
            chart.push_back({open_ms, rows[row].open, rows[row].low, 0.0});
        chart.back().low = std::min(chart.back().low, rows[row].low);
        chart.back().close = rows[row].close;
    }
    return chart;
}

// Fills in the way out of a trade, and what it leaves.
void leave(pf_trade_t& trade, const ChartBar& bar, double price, std::size_t index, double fee) {
    const double exit_fee = fee * trade.qty * price;
    trade.exit_time = bar.time_ms;
    trade.exit_price = price;
    trade.exit_bar_index = static_cast<std::int32_t>(index);
    trade.pnl = (price - trade.entry_price) * trade.qty - trade.entry_commission - exit_fee;
    trade.pnl_pct =
        trade.pnl / (trade.entry_price * trade.qty + trade.entry_commission) * 100.0;
    trade.commission = trade.entry_commission + exit_fee;
}

void count_trades(const Strategy& strategy, pf_report_t& report) {
    pf_trade_stats_t& all = report.metrics.all;
    for (const pf_trade_t& trade : strategy.trades) {
        if (trade.open_at_end) {
            all.gross_loss += trade.entry_commission;
            continue;
        }
        ++all.num_trades;
        ++(trade.pnl > 0.0 ? all.num_wins : trade.pnl < 0.0 ? all.num_losses : all.num_even);
        (trade.pnl > 0.0 ? all.gross_profit : all.gross_loss) +=
            trade.pnl > 0.0 ? trade.pnl : -trade.pnl;
    }
    all.net_profit = report.net_profit;
    all.net_profit_pct = report.net_profit / strategy.capital * 100.0;
    all.profit_factor = all.gross_loss > 0.0 ? all.gross_profit / all.gross_loss : kNone;
    report.metrics.longs = all;
}

void trade(Strategy& strategy, const std::vector<ChartBar>& chart, pf_report_t& report) {
    const auto length = static_cast<std::size_t>(strategy.number("Length", "3"));
    const double share = strategy.number("Share", "1");
    const double fee = strategy.number("Fee", "0");
    const std::int64_t first_ms =
        strategy.window ? strategy.window->start_ms : strategy.trade_start_ms;
    pf_equity_stats_t& account = report.metrics.equity;
    std::vector<pf_equity_point_t> curve;
    if (strategy.window)
        curve.push_back({first_ms, strategy.capital, 0.0});

    std::optional<pf_trade_t> position;
    bool order = false;
    double closed = 0.0;
    double peak = strategy.capital;
    // Like the engine: the account is looked at inside a bar too, and an open profit doesn't lift
    // the peak that a fall is counted from.
    const auto look = [&](double price) {
        const double fees = position ? position->entry_commission : 0.0;
        const double open = position ? (price - position->entry_price) * position->qty : 0.0;
        const double settled = strategy.capital + closed - fees;
        peak = std::max(peak, settled + std::min(open, 0.0));
        const double fall = peak - (settled + open);
        account.max_equity_drawdown = std::max(account.max_equity_drawdown, fall);
        account.max_equity_drawdown_pct =
            std::max(account.max_equity_drawdown_pct, fall / peak * 100.0);
    };
    for (std::size_t index = 0; index < chart.size(); ++index) {
        const ChartBar& bar = chart[index];
        const bool filled = order;
        if (order && position) {
            leave(*position, bar, bar.open, index, fee);
            closed += position->pnl;
            strategy.trades.push_back(*position);
            position.reset();
        } else if (order) {
            position.emplace();
            position->is_long = 1;
            position->entry_time = bar.time_ms;
            position->entry_price = bar.open;
            position->entry_bar_index = static_cast<std::int32_t>(index);
            position->qty = share * (strategy.capital + closed) / bar.open;
            position->entry_commission = fee * position->qty * bar.open;
        }
        for (const double price : {bar.open, bar.low, bar.close})
            look(price);
        // Like the engine: a bar with a fill shows the account at the fill's price, every other
        // bar at its close.
        const double price = filled ? bar.open : bar.close;
        const double open = position ? (price - position->entry_price) * position->qty : 0.0;
        report.net_profit = closed - (position ? position->entry_commission : 0.0);
        if (!strategy.window || bar.time_ms >= first_ms)
            curve.push_back({bar.time_ms, strategy.capital + report.net_profit + open, open});

        order = false;
        if (bar.time_ms < first_ms || index + 1 < length)
            continue;
        double sum = 0.0;
        for (std::size_t back = 0; back < length; ++back)
            sum += chart[index - back].close;
        const bool above = bar.close * static_cast<double>(length) > sum;
        order = above != position.has_value() && (!above || strategy.capital + closed > 0.0);
    }
    if (position) {
        const ChartBar& last = chart.back();
        account.open_pl = (last.close - position->entry_price) * position->qty;
        leave(*position, last, last.close, chart.size() - 1, fee);
        position->commission = position->entry_commission;
        position->open_at_end = 1;
        strategy.trades.push_back(*position);
    }

    count_trades(strategy, report);
    report.total_trades = report.trades_len = static_cast<int>(strategy.trades.size());
    report.trades = new pf_trade_t[strategy.trades.size()];
    std::copy(strategy.trades.begin(), strategy.trades.end(), report.trades);
    report.equity_curve_len = static_cast<std::int64_t>(curve.size());
    report.equity_curve = new pf_equity_point_t[curve.size()];
    std::copy(curve.begin(), curve.end(), report.equity_curve);
}

void count_bars(Strategy& strategy, const pf_bar_t* rows, int count,
                const std::vector<ChartBar>& chart, pf_report_t& report) {
    report.input_bars_processed = count;
    report.script_bars_processed = static_cast<std::int64_t>(chart.size());
    if (!strategy.window)
        return;
    const std::int64_t start_ms = strategy.window->start_ms;
    const auto before_rows = std::count_if(
        rows, rows + count, [&](const pf_bar_t& row) { return row.timestamp < start_ms; });
    const auto before_bars = std::count_if(
        chart.begin(), chart.end(), [&](const ChartBar& bar) { return bar.time_ms < start_ms; });
    pf_selected_window_counts_v1& counts = strategy.counts;
    counts.struct_size = sizeof(counts);
    counts.version = 1;
    counts.run_generation = counts.attempt_generation = kGeneration;
    counts.attempt_serial = kAttempt;
    counts.fed_input_bars = static_cast<std::uint64_t>(count);
    counts.fed_script_bars = chart.size();
    counts.preroll_input_bars = static_cast<std::uint64_t>(before_rows);
    counts.preroll_script_bars = static_cast<std::uint64_t>(before_bars);
    counts.window_input_bars = counts.fed_input_bars - counts.preroll_input_bars;
    counts.window_script_bars = counts.fed_script_bars - counts.preroll_script_bars;
}

// Tells the observer that the run is over, before anybody can read its results.
void tell_observer(const Strategy& strategy) {
    if (!strategy.observer.before_results)
        return;
    const pf_execution_boundary_v1 boundary{sizeof(pf_execution_boundary_v1), 1, kGeneration,
                                            kAttempt};
    pf_boundary_receipt_v1 receipt{sizeof(pf_boundary_receipt_v1), 1, kGeneration, UINT32_MAX,
                                   0, 0, 0};
    if (strategy.observer.before_results(strategy.observer.context, &boundary, &receipt) != 0)
        throw std::runtime_error("the observer refused the end of the run");
}

bool has_line(const std::string& file, const std::string& wanted) {
    std::ifstream lines(file);
    for (std::string line; std::getline(lines, line);)
        if (line == wanted)
            return true;
    return false;
}

void disturb(Strategy& strategy, const std::string& run) {
    if (const std::string memory = strategy.text("MemoryMark"); !memory.empty())
        std::ofstream(memory, std::ios::app)
            << run + ' ' + std::to_string(strategy.memory_limit) + '\n';
    const std::string name = strategy.text("BreakRun");
    const std::string mark = strategy.text("BreakMark");
    if (!name.empty() && run.rfind(name, 0) == 0 && !has_line(mark, run)) {
        std::ofstream(mark, std::ios::app) << run << '\n';
        const int number = static_cast<int>(strategy.number("BreakSignal", "9"));
        while (number == 0)
            ::pause();
        ::kill(command, number);
        while (number == SIGKILL)
            ::pause();
    }
    if (const std::string place = strategy.text("PlaceMark");
        !place.empty() && ::getpid() != command)
        std::ofstream(place, std::ios::app) << run + '\n';
    if (strategy.text("EndRun") == run && !has_line(mark, run)) {
        std::ofstream(mark, std::ios::app) << run << '\n';
        ::raise(static_cast<int>(strategy.number("EndSignal", "6")));
    }
    const std::string length = strategy.text("Length");
    const std::string cause = strategy.text("FailWhile");
    if (strategy.text("FailRun") == run && strategy.text("FailLength", length.c_str()) == length &&
        (cause.empty() || std::ifstream(cause))) {
        strategy.code = strategy.text("FailCode", "strategy_runtime_error");
        throw std::runtime_error("the test strategy fails in " + run);
    }
}

const pf_trade_t* trade_at(pf_strategy_t handle, int index) {
    const std::vector<pf_trade_t>& trades = of(handle).trades;
    const bool known = index >= 0 && static_cast<std::size_t>(index) < trades.size();
    return known ? &trades[static_cast<std::size_t>(index)] : nullptr;
}

}  // namespace

extern "C" {

PF_API int pf_abi_version() { return PF_ABI_VERSION; }
PF_API pf_version_t pf_version_get() { return {2, 0, 0, "test"}; }
PF_API const char* pf_version_string() { return "2.0.0"; }
PF_API std::uint32_t pf_selected_window_version() { return 1; }
PF_API std::uint32_t pf_execution_observer_version() { return 1; }

PF_API pf_strategy_t strategy_create(const char*) { return new Strategy; }
PF_API void strategy_free(pf_strategy_t strategy) { delete static_cast<Strategy*>(strategy); }

PF_API void strategy_set_chart_timezone(pf_strategy_t, const char*) {}
PF_API void strategy_set_syminfo_session(pf_strategy_t, const char*) {}
PF_API void strategy_set_syminfo_timezone(pf_strategy_t, const char*) {}
PF_API void strategy_set_input(pf_strategy_t strategy, const char* name, const char* value) {
    of(strategy).inputs[name] = value;
}
PF_API void strategy_set_override(pf_strategy_t strategy, const char* name, const char* value) {
    if (std::string(name) == "initial_capital")
        of(strategy).capital = std::stod(value);
}
PF_API void strategy_set_trade_start_time(pf_strategy_t strategy, std::int64_t time_ms) {
    of(strategy).trade_start_ms = time_ms;
}

PF_API int strategy_set_cache_policy_v1(pf_strategy_t strategy, const pf_cache_policy_v1* policy) {
    const auto bytes = policy->entries->capacity_bytes;
    if (bytes < kSmallestLimit) {
        of(strategy).error = "total memory below required bytes";
        of(strategy).code = "setting_rejected";
        of(strategy).arguments =
            "{\"input\":\"cache_policy\",\"minimum_bytes\":\"437664\","
            "\"reason\":\"value_below_minimum\"}";
        return -1;
    }
    of(strategy).memory_limit = bytes;
    return 0;
}

PF_API int strategy_set_selected_window_v1(pf_strategy_t strategy,
                                           const pf_selected_window_config_v1* window) {
    of(strategy).window.reset();
    if (window)
        of(strategy).window = *window;
    return 0;
}
PF_API int strategy_selected_window_counts_v1(pf_strategy_t strategy,
                                              pf_selected_window_counts_v1* out) {
    *out = of(strategy).counts;
    return 0;
}
PF_API int strategy_set_execution_observer_v1(pf_strategy_t strategy,
                                              const pf_execution_observer_v1* observer) {
    of(strategy).observer = observer ? *observer : pf_execution_observer_v1{};
    return 0;
}
PF_API int strategy_execution_observation_v1(pf_strategy_t, pf_execution_observation_v1* out) {
    // Results are open, nothing failed, and the observer was told once.
    *out = {sizeof(*out), 1, kGeneration, kAttempt, kGeneration, 4, 0, 4, 1};
    return 0;
}

PF_API void run_backtest_full(pf_strategy_t handle, pf_bar_t* rows, int count,
                              const char* input_timeframe, const char* script_timeframe, int, int,
                              pf_magnifier_distribution_t, pf_report_t* report) {
    Strategy& strategy = of(handle);
    try {
        const std::string timeframe = *script_timeframe ? script_timeframe : input_timeframe;
        const std::string run = strategy.window
            ? "test:" + std::to_string(strategy.window->start_ms)
            : "train:" + std::to_string(rows[count - 1].timestamp);
        disturb(strategy, run);
        const auto chart = chart_of(rows, count, length_ms(timeframe));
        count_bars(strategy, rows, count, chart, *report);
        trade(strategy, chart, *report);
        tell_observer(strategy);
        const std::string length = strategy.text("Length");
        if (run.rfind(strategy.text("WarnRun"), 0) == 0 &&
            strategy.text("WarnLength", length.c_str()) == length)
            strategy.warnings = strategy.text("Warn", "[]");
        else
            strategy.warnings = strategy.text("WarnOtherwise", "[]");
    } catch (const std::exception& error) {
        strategy.error = error.what();
    }
}
PF_API void report_free(pf_report_t* report) {
    delete[] report->trades;
    delete[] report->equity_curve;
    *report = {};
}

PF_API const char* strategy_get_last_error(pf_strategy_t strategy) {
    return of(strategy).error.c_str();
}
PF_API const char* strategy_get_last_error_code(pf_strategy_t strategy) {
    return of(strategy).error.empty() ? "" : of(strategy).code.c_str();
}
PF_API const char* strategy_get_last_error_args(pf_strategy_t strategy) {
    return of(strategy).error.empty() ? "" : of(strategy).arguments.c_str();
}
PF_API int strategy_last_run_status(pf_strategy_t strategy) {
    return of(strategy).error.empty() ? 0 : 1;
}
// The engine can cut the text anywhere.
PF_API int strategy_write_run_warnings_v1(pf_strategy_t strategy,
                                          int (*write)(void*, const char*, std::uint64_t),
                                          void* context) {
    const std::string& text = of(strategy).warnings;
    int answer = 0;
    for (std::size_t at = 0; answer == 0 && at < text.size(); at += 3)
        answer = write(context, text.data() + at, std::min<std::size_t>(3, text.size() - at));
    return answer;
}

PF_API const char* strategy_closed_trade_entry_id(pf_strategy_t strategy, int index) {
    return trade_at(strategy, index) ? "up" : nullptr;
}
PF_API const char* strategy_closed_trade_entry_comment(pf_strategy_t strategy, int index) {
    return trade_at(strategy, index) ? "above the \"average\"" : nullptr;
}
PF_API const char* strategy_closed_trade_exit_id(pf_strategy_t strategy, int index) {
    const pf_trade_t* const trade = trade_at(strategy, index);
    return trade && !trade->open_at_end ? "down" : nullptr;
}

}  // extern "C"
