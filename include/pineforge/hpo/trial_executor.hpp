#pragma once

#include <pineforge/pineforge.h>

#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <pineforge/hpo/dataset.hpp>
#include <pineforge/hpo/return_stats.hpp>
#include <pineforge/hpo/strategy_plugin.hpp>

namespace pineforge {
namespace hpo {

/// Serialized Pine input or runtime-override values keyed by strategy parameter name.
using ParameterValues = std::map<std::string, std::string>;

/// A stretch of time in Unix milliseconds.
struct TimeWindow {
    std::int64_t start_ms = 0;  ///< Its first instant.
    std::int64_t end_ms = 0;    ///< The first instant behind it.
};

/// Immutable engine settings applied to every execution owned by a TrialExecutor.
struct BacktestConfiguration {
    /// Timeframe represented by the input Dataset bars.
    std::string input_timeframe;
    /// Pine strategy execution timeframe; may differ from the input timeframe.
    std::string script_timeframe;
    /// Optional chart timezone applied through the strategy plugin.
    std::string chart_timezone;
    /// Switches PineForge bar-magnifier sampling; empty follows the script's `use_bar_magnifier`.
    std::optional<bool> bar_magnifier;
    /// Positive number of magnifier samples per sub-bar.
    int magnifier_samples = 4;
    /// Distribution used to place magnifier samples.
    pf_magnifier_distribution_t magnifier_distribution = PF_MAGNIFIER_ENDPOINTS;

    /// Whether ReportSnapshot owns a copy of the report equity curve.
    ///
    /// Scalar-only HPO can disable this copy. The default retains it for portfolio and custom
    /// objective consumers.
    bool capture_equity_curve = true;
    /// Whether ReportSnapshot owns the complete C-ABI trade records (off in the HPO hot loop).
    bool capture_trades = false;
    /// Computes the `returns.bar` statistics from the report's equity curve (see
    /// docs/return-stats.md). Both return-statistics flags false, the default, means no
    /// reduction, no canary and no stored value: the executor behaves as before.
    bool return_stats_bar = false;
    /// Computes the `returns.monthly` statistics. Their months are those of the chart timezone
    /// above, never of the process's own timezone; its rules are read once, before any trial.
    bool return_stats_monthly = false;
    /// Number of blocks S of the `bar` series to reduce per completed trial, and 0, the default,
    /// means the blocks are not requested.
    ///
    /// Blocks are reduced from the full-window equity curve before the report is released, on the
    /// full window only: a pruned prefix is a different, shorter series and is never reduced
    /// against the S of the full window. A request that cannot be served, an odd S, a curve with
    /// fewer intervals than S and the like, is reported through the snapshot's block status and
    /// never as a trial error, so requesting blocks cannot move the optimizer's history.
    std::uint32_t pbo_blocks = 0;
    /// Optional instrument metadata, applied after inputs and overrides.
    std::optional<SymbolInfo> symbol_info;
    /// Fixed bars of other symbols and the chart's own bars of other timeframes, loaded once,
    /// validated before trials, and shared read-only.
    std::shared_ptr<const SymbolFeeds> symbol_feeds;
    /// The script's order commands have no effect on bars before this time, in Unix milliseconds.
    /// A selected window sets its own start and refuses this one.
    std::optional<std::int64_t> trade_start_ms;
    /// The part of the bars that every run of a TrialExecutor is about; empty means all of them.
    ///
    /// Earlier bars only warm the script up. When the window begins, the strategy has no position
    /// and its first capital, and every trade, figure and curve point is of the window alone. What
    /// the script orders on the earlier bars, the engine drops. An engine before 2.0.0 fills what
    /// the last of them has ordered, at the window's first open. Bars that open at or behind the
    /// end are left out. It can't stand beside #trade_start_ms, and SelectedEvaluation::evaluate(),
    /// which has bounds of its own, refuses it.
    std::optional<TimeWindow> window;
    /// Bars of the chart's own symbol, finer than the chart, for the script's `request.security`
    /// calls. The engine's contract for them wants the chart's own bars as input and no bar
    /// magnifier. Offered to the engine once before trials, and shared read-only.
    std::shared_ptr<const Dataset> aux_security_feed;
    /// Timeframe of aux_security_feed.
    std::string aux_security_input_timeframe;
    /// The most bytes that the stores of one run hold in memory; the rest goes to its work files.
    /// Empty means the engine's usual sizes. The results are the same with every limit.
    std::optional<std::uint64_t> memory_limit;
};

/// Refuses return statistics in a build whose identity is unbound.
///
/// Return statistics are published only by a build whose identity is bound to the compile
/// commands that produced the reducer (see docs/internal/return-stats-identity.md). When it is
/// not, because of a multi-configuration generator, a compiler launcher, a disabled compilation
/// database, a CMake older than 3.19 and the like, this throws `hpo_toolchain_unavailable`
/// (reason `native_runner`) whose text names the exact unbound reason. Every ordinary run, which
/// requests no return statistics, never calls it and is unaffected. TrialExecutor calls it when a
/// series is requested; the command line calls it earlier, before any plugin or dataset is loaded.
void require_return_stats_identity();

/// Published fields of one return-statistics series, in wire order: count, skipped,
/// periods_per_year, mean, std, sharpe_per_period, skew, kurt_raw, status.
///
/// Every entry is NaN, which the metric layer publishes as null, until the series is computed.
/// The values are the only thing kept: the equity curve they came from is not copied.
struct ReturnStatsFields {
    /// True when the series was requested and computed from a report's equity curve.
    bool computed = false;
    /// Field values in wire order; NaN stands for null.
    std::array<double, 9> values{{
        std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN()}};
};

/// @brief Owning report snapshot detached from strategy and C-ABI report lifetimes.
///
/// When requested, the equity curve supports independent sleeve alignment and approximate
/// portfolio aggregation. It is not a shared-account simulation: completed reports cannot
/// reconstruct shared cash, margin admission, or cross-strategy order ordering.
struct ReportSnapshot {
    /// Number of completed trades.
    std::int32_t total_trades = 0;
    /// Report-level net profit in account currency.
    double net_profit = 0.0;

    /// Number of input-timeframe bars processed by the engine.
    std::int64_t input_bars_processed = 0;
    /// Number of script-timeframe bars processed by the strategy.
    std::int64_t script_bars_processed = 0;
    /// Number of requested secondary security feeds.
    std::int64_t security_feeds_total = 0;
    /// Number of complete secondary-feed observations.
    std::int64_t security_complete_total = 0;
    /// Number of partial secondary-feed observations.
    std::int64_t security_partial_total = 0;
    /// Total magnifier sub-bars processed.
    std::int64_t magnifier_sub_bars_total = 0;
    /// Total synthetic magnifier ticks sampled.
    std::int64_t magnifier_sample_ticks_total = 0;

    /// Input timeframe duration in seconds.
    std::int32_t input_tf_seconds = 0;
    /// Script timeframe duration in seconds.
    std::int32_t script_tf_seconds = 0;
    /// Integer aggregation ratio reported by the engine.
    std::int32_t script_tf_ratio = 0;
    /// Whether the engine aggregated input bars for script execution.
    bool needs_aggregation = false;
    /// Whether bar magnification was active.
    bool bar_magnifier_enabled = false;

    /// Complete detached PineForge metrics structure.
    pf_metrics_t metrics{};
    /// Optional owned copy controlled by BacktestConfiguration::capture_equity_curve.
    std::vector<pf_equity_point_t> equity_curve;
    /// Optional owned trade records controlled by BacktestConfiguration::capture_trades.
    std::vector<pf_trade_t> trades;
    /// Bar-return statistics, computed before the report was released when requested.
    ReturnStatsFields return_bar;
    /// Monthly-return statistics, computed before the report was released when requested.
    ReturnStatsFields return_monthly;
    /// Block layout of the full-window equity curve, computed before the report was released when
    /// blocks were requested; the default, not usable, layout when they were not.
    ReturnBlockLayout return_block_layout;
    /// Per-block moments of the full-window equity curve; status NotRequested when blocks were
    /// not requested.
    ReturnBlockMoments return_blocks;

    /// Resolves a canonical objective path without allocating a string map.
    ///
    /// Public fields under `metrics.all`, `metrics.longs`, `metrics.shorts`, and
    /// `metrics.equity` are supported, along with selected `report.*` counters. Integer metrics
    /// are converted losslessly to double for objective arithmetic. Unknown paths return
    /// `std::nullopt`. `metrics.equity.sharpe_tv` and `metrics.equity.sortino_tv`, the
    /// pre-1.0 engine names of `sharpe_monthly` and `sortino_monthly`, resolve as aliases.
    /// The eighteen names `returns.{bar,monthly}.{count,skipped,periods_per_year,mean,std,
    /// sharpe_per_period,skew,kurt_raw,status}` always resolve; a series that was not computed
    /// (not requested, or no report) reads NaN, which is published as null.
    std::optional<double> metric(std::string_view path) const noexcept;
};

namespace detail {

/// Internal adapter owner shared by ordinary trials and selected evaluations.
/// Report allocations always die before their strategy handle.
class TrialResources final {
public:
    /// Takes ownership of an already-created handle belonging to @p plugin.
    TrialResources(const StrategyPlugin& plugin, pf_strategy_t strategy)
        : plugin_(plugin), strategy_(strategy) {}
    /// Releases the report first and then the handle.
    ~TrialResources() {
        plugin_.free_report(&report);
        plugin_.free_strategy(strategy_);
    }
    /// Resource ownership cannot be copied.
    TrialResources(const TrialResources&) = delete;
    /// Resource ownership cannot be assigned.
    TrialResources& operator=(const TrialResources&) = delete;
    /// Returns the owned handle.
    pf_strategy_t strategy() const noexcept { return strategy_; }
    /// Zero-initialized engine report, also released after a failed run.
    pf_report_t report{};

private:
    const StrategyPlugin& plugin_;
    pf_strategy_t strategy_;
};

/// Internal common setter sequence; preserves the ordinary trial's exact call order.
void apply_trial_settings(const StrategyPlugin& plugin, pf_strategy_t strategy,
                          const ParameterValues& inputs, const ParameterValues& overrides,
                          const BacktestConfiguration& configuration);
/// Internal: whether a report is that of the window that was set for its run. The curve of a window
/// has a point at the window's start and then one for every chart bar that the run counts in it.
bool is_window_report(const pf_selected_window_counts_v1& counts,
                      const pf_report_t& report) noexcept;
/// Internal months of the chart timezone for the requested monthly statistics of runs over `bars`.
std::vector<ChartMonth> run_months(const BacktestConfiguration& configuration,
                                   const pf_bar_t* bars, std::size_t count);
/// Internal checked snapshot capture while the engine report is still alive; `months` is what
/// run_months() gives for the run.
ReportSnapshot copy_report(const pf_report_t& report, const BacktestConfiguration& configuration,
                           const std::vector<ChartMonth>& months, bool reduce_blocks);

}  // namespace detail

/// Terminal status of one native strategy execution.
enum class TrialExecutionStatus : std::uint8_t {
    kSucceeded = 0,   ///< Backtest completed and a detached snapshot is available.
    kEngineError = 1,  ///< Strategy reported an error; no comparable snapshot is available.
};

/// Result envelope returned by TrialExecutor::execute().
struct TrialExecutionResult {
    /// Machine-readable terminal status.
    TrialExecutionStatus status = TrialExecutionStatus::kEngineError;
    /// Strategy error text when status is TrialExecutionStatus::kEngineError.
    std::string error;
    /// Engine-owned failure code; absent for plugins without the optional getter.
    std::optional<std::string> error_code;
    /// Raw engine argument JSON; consumers must validate it before serialization.
    std::optional<std::string> error_args;
    /// Detached report populated when execution succeeds.
    ReportSnapshot report;
    /// What the engine warns of in a run that succeeded, see StrategyPlugin::run_warnings().
    std::string warnings;

    /// Returns whether status is TrialExecutionStatus::kSucceeded.
    bool succeeded() const noexcept { return status == TrialExecutionStatus::kSucceeded; }
};

/// @brief Deterministic one-shot adapter from serialized parameters to a detached report.
///
/// execute() is const and may be called concurrently: every call creates a fresh strategy handle
/// while all calls share only the immutable plugin function table and DatasetView. Report-owned
/// resources are released before the strategy handle on every path.
class TrialExecutor final {
public:
    /// Binds a validated plugin, immutable dataset view, and execution configuration.
    ///
    /// With a BacktestConfiguration::window the bars at or behind its end leave the view.
    ///
    /// @throws std::invalid_argument for a null plugin, an ABI-incompatible view size,
    /// non-positive magnifier samples, an unknown magnifier distribution, or a window that has no
    /// bar, doesn't start before it ends or stands beside a trade start.
    /// @throws std::runtime_error for a window that the strategy library can't run.
    TrialExecutor(std::shared_ptr<const StrategyPlugin> plugin,
                  DatasetView view,
                  BacktestConfiguration configuration = {});

    /// Binds the whole dataset as a view, preserving existing callers' pointer and length.
    /// @throws std::invalid_argument for null dependencies or invalid execution settings.
    TrialExecutor(std::shared_ptr<const StrategyPlugin> plugin,
                  std::shared_ptr<const Dataset> dataset,
                  BacktestConfiguration configuration = {});

    /// Runs one fresh strategy instance with overrides applied before ordinary inputs.
    ///
    /// Strategy-reported errors are returned as TrialExecutionStatus::kEngineError. Adapter and
    /// plugin contract violations may throw.
    TrialExecutionResult execute(const ParameterValues& inputs,
                                 const ParameterValues& strategy_overrides = {}) const;

    /// Runs the exact full-backtest engine path on an immutable bar prefix.
    /// The prefix must contain between one and view().size() bars. An empty view cannot run.
    TrialExecutionResult execute_prefix(const ParameterValues& inputs,
                                        const ParameterValues& strategy_overrides,
                                        std::size_t bar_count) const;

    /// Returns what one run over the whole view holds in memory at most, or empty when the
    /// strategy library can't say.
    std::optional<RunMemoryPlan> memory_plan(const ParameterValues& strategy_overrides = {}) const;

    /// Returns this executor with BacktestConfiguration::memory_limit set to @p bytes, or to the
    /// engine's smallest limit when that is more.
    TrialExecutor with_memory_limit(std::uint64_t bytes) const;

    /// Returns the immutable per-execution configuration.
    const BacktestConfiguration& configuration() const noexcept { return configuration_; }
    /// Returns the shared immutable owner; its size may exceed the execution view.
    const Dataset& dataset() const noexcept { return *view_.owner; }
    /// Returns the immutable execution range.
    const DatasetView& view() const noexcept { return view_; }
    /// Returns how many bars of view() open before the window of configuration(), 0 without one.
    std::size_t earlier_bars() const noexcept { return earlier_bars_; }
    /// Returns the loaded strategy plugin.
    const StrategyPlugin& plugin() const noexcept { return *plugin_; }

private:
    std::shared_ptr<const StrategyPlugin> plugin_;
    DatasetView view_;
    BacktestConfiguration configuration_;
    std::size_t earlier_bars_ = 0;
    std::vector<ChartMonth> months_;
};

}  // namespace hpo
}  // namespace pineforge
