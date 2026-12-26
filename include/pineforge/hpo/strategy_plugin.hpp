#pragma once

#include <pineforge/pineforge.h>
#include <pineforge/execution_observer.h>
#include <pineforge/memory_plan.h>
#include <pineforge/selected_window.h>
#include <pineforge/hpo/symbol_feeds.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pineforge {
namespace hpo {

/// Embedded runtime identity admitted for selected-window execution.
struct EngineVersion {
    /// Numeric major release from the plugin's own metadata.
    std::uint32_t major = 0;
    /// Numeric minor release from the plugin's own metadata.
    std::uint32_t minor = 0;
    /// Numeric patch release from the plugin's own metadata.
    std::uint32_t patch = 0;
    /// Complete version, including any git-describe suffix.
    std::string full;
    /// Commit reported by the plugin; empty when the runtime does not know it.
    std::string commit_sha;
};

/// Parses and cross-checks embedded metadata without loading a plugin or consulting build headers.
///
/// Requires a stable engine version of 1.6.2 or later. Parses `X.Y.Z[-rc.N][-D-gSHA][-dirty]`;
/// dirty suffixes are admitted with or without git distance, but release candidates are refused.
/// A supplied manifest version must match the full embedded string exactly.
/// Missing, malformed, unsupported and mismatched identities raise
/// `hpo_walkforward_unavailable` with the corresponding engine reason.
EngineVersion validate_selected_engine_version(
    const std::optional<pf_version_t>& numbers,
    const std::optional<std::string>& full,
    const std::optional<std::string>& expected_manifest_version = std::nullopt);

/// Price bands shared by trials of the same instrument.
struct PriceTickTable final {
    /// Requires positive finite values, strictly increasing edges and one tick per band.
    PriceTickTable(std::vector<double> edges, std::vector<double> increments);
    /// Ascending price boundaries in the order expected by the C ABI.
    const std::vector<double> thresholds;
    /// Tick below the first boundary, followed by the tick for each successive band.
    const std::vector<double> ticks;
};

/// Rates between two currencies: what one unit of `from` is worth in `to`, from each time on.
struct CurrencyRateSeries {
    std::string from;                 ///< Currency code, such as `EUR`.
    std::string to;                   ///< Currency code, such as `JPY`.
    std::vector<std::int64_t> times;  ///< Epoch milliseconds, oldest first.
    std::vector<double> rates;        ///< One rate for each time.
};

/// Optional instrument metadata applied after trial inputs and runtime overrides.
struct SymbolInfo {
    /// Positive instrument price tick size.
    std::optional<double> mintick;
    /// Positive money-per-price-point multiplier.
    std::optional<double> pointvalue;
    /// Smallest tradable quantity (TradingView `syminfo.mincontract`), applied as the metadata
    /// key `mincontract`; unset means nothing is applied. Without a `qty_step` the engine also
    /// cuts order sizes to it.
    std::optional<double> mincontract;
    /// Exchange timezone, distinct from the chart timezone; empty means unchanged.
    std::string timezone;
    /// Trading session; empty means unchanged.
    std::string session;
    /// Positive epoch milliseconds (below 2^53) of the first bar of the reference series.
    /// Applied as the metadata key `series_origin_ms`; unset means nothing is applied.
    std::optional<std::int64_t> series_origin_ms = std::nullopt;
    /// Optional price bands from `syminfo.variable_tick_size`; null uses the ordinary tick.
    std::shared_ptr<const PriceTickTable> variable_tick_size = nullptr;
    /// Trading days of the symbol's session calendar, oldest first: one pair of open and
    /// close epoch milliseconds per day, each below 2^53 in magnitude. A day closes after it
    /// opens and opens no earlier than the previous day closes. Applied as the metadata key
    /// `symbol_calendar_days` (the day count), then per day the keys `symbol_calendar_open:`
    /// and `symbol_calendar_close:` suffixed with the zero-based day index; empty means
    /// nothing is applied.
    std::vector<std::pair<std::int64_t, std::int64_t>> session_calendar;
    /// Positive step that order sizes are cut to, applied as the metadata key `qty_step`; unset
    /// leaves the step to the engine, which then goes by #mincontract.
    std::optional<double> qty_step = std::nullopt;
    /// Text members of `syminfo`, each a name the engine's `strategy_set_syminfo_string` knows
    /// (such as `country`, `tickerid`, `type` or `regular_hours`) and a value that isn't empty.
    /// They are applied in this order, so a later entry replaces an earlier one of the same name.
    std::vector<std::pair<std::string, std::string>> strings = {};
    /// Further numbers of `syminfo`, each a metadata key and its value, applied in this order, so
    /// a later entry replaces an earlier one of the same key. NaN and infinities reach the engine
    /// as they are.
    std::vector<std::pair<std::string, double>> metadata = {};
    /// Single days with other trading hours, such as an early close: a local date written
    /// YYYYMMDD and the session text of that day.
    std::vector<std::pair<std::int32_t, std::string>> session_corrections = {};
    /// Local days without trading, each written YYYYMMDD.
    std::vector<std::int32_t> session_holidays = {};
    /// Rates between currencies (`syminfo.currency_rates`), each pair handed to
    /// `strategy_set_currency_rate_series` in this order, so a later entry replaces an earlier
    /// one of the same two currencies. The engine checks the codes, the times and the rates.
    std::vector<CurrencyRateSeries> currency_rates = {};
    /// Every other text and number of the symbol's record, by name, as the engine's report hands
    /// them over: texts through `strategy_set_syminfo_string` and numbers as metadata, in this
    /// order and before #strings and #metadata, so those replace an entry of the same name. A
    /// plugin without the setter runs on without the entry.
    std::vector<SymbolFact> other_fields = {};
};

/// The most bytes that one run holds in memory, as its engine counts them before the run.
struct RunMemoryPlan {
    /// Trade, order, report and script stores at the engine's usual sizes. What is more goes to
    /// the run's work files.
    std::uint64_t stores = 0;
    /// What every run has beside them: its work space, its copies of bars and the periods that its
    /// requests read ahead.
    std::uint64_t outside = 0;
    /// The most waiting orders and open lots that the script can have, its largest call and its
    /// own lists, each filled to its end.
    std::uint64_t most = 0;
};

/// Names of one trade as the report's list of trades shows them. A name is empty when the script
/// gave none or the plugin can't tell it.
struct TradeNames {
    std::string entry_id;       ///< Id of the order that opened the trade.
    std::string entry_comment;  ///< Comment of that order.
    std::string exit_id;        ///< Name of the exit.
    std::string exit_comment;   ///< Comment of the exit.
};

/// @brief RAII wrapper around one compiled PineForge strategy plugin.
///
/// The dynamic library is loaded and ABI-validated once. It may serve concurrent calls made with
/// distinct strategy handles, but each `pf_strategy_t` must remain confined to one trial. Reports
/// and strategy handles must be released through this wrapper before the plugin is destroyed.
class StrategyPlugin final {
public:
    /// Loads @p path and checks `pf_abi_version` before resolving public strategy entries.
    /// @throws std::invalid_argument when the path is empty.
    /// @throws std::runtime_error when loading, symbol resolution, or ABI validation fails.
    explicit StrategyPlugin(std::filesystem::path path);
    ~StrategyPlugin();

    StrategyPlugin(const StrategyPlugin&) = delete;
    StrategyPlugin& operator=(const StrategyPlugin&) = delete;
    StrategyPlugin(StrategyPlugin&& other) noexcept;
    StrategyPlugin& operator=(StrategyPlugin&& other) noexcept;

    /// Returns the dynamic-library path supplied at construction.
    const std::filesystem::path& path() const noexcept { return path_; }
    /// Returns the ABI version reported by the validated plugin.
    int abi_version() const noexcept { return abi_version_value_; }

    /// Creates a fresh strategy handle owned by the caller.
    /// Prefers optional checked creation and otherwise uses the legacy factory.
    /// @throws std::runtime_error when the plugin returns a null handle.
    pf_strategy_t create_strategy() const;

    /// Releases a handle returned by create_strategy(); safe to call during cleanup.
    void free_strategy(pf_strategy_t strategy) const noexcept;

    /// Applies one serialized Pine input before the backtest starts.
    /// Uses the optional checked setter when exported; refuses rejected settings.
    /// @throws std::invalid_argument for a null handle or an embedded NUL in key/value.
    /// @throws std::runtime_error for an engine-rejected setting.
    void set_input(pf_strategy_t strategy, const std::string& key, const std::string& value) const;

    /// Applies one serialized runtime strategy override before the backtest starts.
    /// Uses the optional checked setter when exported; refuses rejected settings.
    /// @throws std::invalid_argument for a null handle or an embedded NUL in key/value.
    /// @throws std::runtime_error for an engine-rejected setting.
    void set_override(pf_strategy_t strategy,
                      const std::string& key,
                      const std::string& value) const;

    /// Sets the chart timezone when non-empty and supported by the plugin.
    ///
    /// An empty timezone is a no-op. A non-empty value requires the optional
    /// `strategy_set_chart_timezone` entry.
    /// @throws std::invalid_argument for a null handle or embedded NUL.
    /// @throws std::runtime_error when the loaded plugin lacks timezone support.
    void set_chart_timezone(pf_strategy_t strategy, const std::string& timezone) const;

    /// Applies what @p info holds, after checking all of it: the metadata keys `qty_step`,
    /// `mincontract` and `series_origin_ms`, the session calendar metadata keys, the text
    /// members, the further metadata numbers, mintick, pointvalue, exchange timezone, session,
    /// the days with other hours, the holidays and last the variable tick table.
    /// `qty_step` and `mincontract` are handed over as they are: the engine decides which of the
    /// two order sizes are cut to.
    /// @throws std::runtime_error when a requested optional setter is unavailable or the plugin
    ///         refuses a tick table.
    /// @throws EngineError when the engine refuses `session_kind`, `regular_hours`,
    ///         `extended_hours`, a day with other hours or a holiday. Another text member that
    ///         the engine doesn't keep changes nothing.
    /// @throws std::invalid_argument for a null handle, non-positive numbers, an origin at or
    ///         above 2^53, a session calendar day out of range or out of order, or embedded NUL.
    void set_symbol_info(pf_strategy_t strategy, const SymbolInfo& info) const;

    /// Installs fixed other-symbol facts and bars, and the chart's own bars of other timeframes,
    /// into a fresh strategy handle.
    ///
    /// The engine reads the bars of other symbols where they are: keep @p symbols alive and
    /// unchanged until free_strategy(). A plugin without the borrowing setter copies them, and
    /// the chart's own bars are always copied.
    /// @throws std::runtime_error naming a missing setter or refused symbol/timeframe.
    void set_symbol_feeds(pf_strategy_t strategy, const SymbolFeeds& symbols) const;

    /// Ignores the script's order commands on bars before @p timestamp_ms (Unix milliseconds).
    /// Those bars still run the script and warm up its indicators.
    /// @throws std::runtime_error when the loaded plugin lacks the setter.
    void set_trade_start_time(pf_strategy_t strategy, std::int64_t timestamp_ms) const;

    /// Installs finer bars of the chart's own symbol. Only the script's `request.security` calls
    /// on that symbol read them; the chart and its fills stay on the chart's own bars.
    ///
    /// The engine reads @p bars where they are: keep them alive and unchanged until
    /// free_strategy(). A plugin without the borrowing setter copies them.
    /// @throws std::runtime_error when the loaded plugin lacks both setters.
    /// @throws EngineError when the engine refuses the bars or their timeframe.
    void set_aux_security_feed(pf_strategy_t strategy, const pf_bar_t* bars, std::size_t bar_count,
                               const std::string& input_timeframe) const;

    /// Installs backend 1 with all-zero maxima; the engine expands its default tier at begin.
    /// @throws HpoError with engine code `strategy_library_incompatible` if the setter is absent.
    /// @throws EngineError when the engine refuses the descriptor.
    void set_scratch_tables_bounded_default(pf_strategy_t strategy) const;

    /// Admits the inherited arena using the engine's environment and backing checks.
    /// The first successful attach ignores SIGXFSZ process-wide; reattachment is idempotent.
    /// @throws HpoError with engine code `strategy_library_incompatible` if admission is absent.
    /// @throws EngineError preserving the engine's code and raw argument JSON on refusal.
    void require_scratch_arena(pf_strategy_t strategy) const;

    /// Returns whether the plugin can count and limit what a run holds in memory.
    bool can_limit_memory() const noexcept {
        return strategy_memory_plan_v1_ && strategy_set_cache_policy_v1_;
    }

    /// Reads what a run with the settings of @p strategy holds in memory at most. The parameters
    /// are those of run_backtest_full(). Empty when the plugin can't say.
    std::optional<RunMemoryPlan> memory_plan(pf_strategy_t strategy,
                                             std::size_t bar_count,
                                             const std::string& input_timeframe,
                                             const std::string& script_timeframe,
                                             std::optional<bool> bar_magnifier,
                                             int magnifier_samples) const;

    /// Limits what the next run's stores hold in memory to @p bytes, or to the engine's smallest
    /// limit when that is more. The rest goes to the run's work files, and the results stay the
    /// same.
    /// @returns the limit that holds.
    /// @throws std::runtime_error when the plugin can't limit its stores.
    /// @throws EngineError when the engine refuses the limit for another reason.
    std::uint64_t set_memory_limit(pf_strategy_t strategy, std::uint64_t bytes) const;

    /// Invokes the plugin's full backtest entry point using immutable OHLCV input.
    ///
    /// The report remains caller-owned and must later be released with free_report().
    /// An empty @p bar_magnifier follows the script's `use_bar_magnifier` declaration.
    /// @throws std::invalid_argument for invalid pointers/counts or embedded-NUL timeframes.
    void run_backtest_full(pf_strategy_t strategy,
                           const pf_bar_t* bars,
                           int bar_count,
                           const std::string& input_timeframe,
                           const std::string& script_timeframe,
                           std::optional<bool> bar_magnifier,
                           int magnifier_samples,
                           pf_magnifier_distribution_t magnifier_distribution,
                           pf_report_t* report) const;
    /// Returns the plugin's last error for @p strategy, or an empty string when none exists.
    /// @throws std::invalid_argument for a null handle.
    std::string last_error(pf_strategy_t strategy) const;

    /// Returns an engine code, or nullopt when the optional getter is unavailable.
    std::optional<std::string> last_error_code(pf_strategy_t strategy) const;
    /// Returns raw engine argument JSON, or nullopt when its getter is unavailable.
    std::optional<std::string> last_error_args(pf_strategy_t strategy) const;
    /// Returns the optional run status; status 1 denotes a failed execution.
    std::optional<std::int32_t> last_run_status(pf_strategy_t strategy) const;

    /// Returns what the engine warns of in the run whose results @p strategy holds, as the JSON
    /// array of its `args` and `code`. Of the warnings with one code, the first eight are in it.
    /// Empty when there is none, or when the plugin has no list of warnings.
    std::string run_warnings(pf_strategy_t strategy) const;

    /// Returns the names of trade @p index of the last run's report. Read them before the next
    /// run and before free_strategy().
    /// @throws std::invalid_argument for a null handle.
    TradeNames trade_names(pf_strategy_t strategy, std::int32_t index) const;

    /// Returns whether all six selected-window/observer exports exist; does not admit a revision.
    bool selected_window_available() const noexcept;

    /// Requires all six exports in protocol order, ABI versions 1, then an admitted engine.
    /// The diagnostic lists every absent protocol export; the reason names the first.
    /// @throws HpoError with code `hpo_walkforward_unavailable` on admission failure.
    void require_selected_window(
        const std::optional<std::string>& expected_manifest_version = std::nullopt) const;

    /// Reads and validates this plugin's embedded runtime identity, optionally against a manifest.
    /// @throws HpoError with code `hpo_walkforward_unavailable` for invalid metadata or revision.
    EngineVersion engine_version(
        const std::optional<std::string>& expected_manifest_version = std::nullopt) const;

    /// Configures the next selected run's half-open interval using the engine's v1 descriptor.
    /// Setter -2 is unavailable, -4 is engine `out_of_memory`; other refusals are invariants.
    /// Callers outside `SelectedEvaluation::evaluate` must call require_selected_window() first;
    /// this method does not enforce admission when its own symbol exists.
    void set_selected_window(pf_strategy_t strategy, std::int64_t start_ms,
                             std::int64_t end_ms) const;
    /// Clears pending selection; subject to the same checked status rules as its setter.
    /// Callers outside `SelectedEvaluation::evaluate` must call require_selected_window() first;
    /// this method does not enforce admission when its own symbol exists.
    void clear_selected_window(pf_strategy_t strategy) const;
    /// Reads native counts with initialized and checked engine headers.
    /// Any getter refusal, including -2 after a successful run, is `hpo_invariant`.
    /// Callers outside `SelectedEvaluation::evaluate` must call require_selected_window() first;
    /// this method does not enforce admission when its own symbol exists.
    pf_selected_window_counts_v1 selected_window_counts(pf_strategy_t strategy) const;
    /// Registers an observer, or removes it when @p observer is null.
    /// Borrowed callback/context lifetime follows the engine header, including removal refusal.
    /// Setter -2 is unavailable, -4 is engine `out_of_memory`; other refusals are invariants.
    /// Callers outside `SelectedEvaluation::evaluate` must call require_selected_window() first;
    /// this method does not enforce admission when its own symbol exists.
    void set_execution_observer(pf_strategy_t strategy,
                                const pf_execution_observer_v1* observer) const;
    /// Reads the execution snapshot; a refusal or changed header is `hpo_invariant`.
    /// Callers outside `SelectedEvaluation::evaluate` must call require_selected_window() first;
    /// this method does not enforce admission when its own symbol exists.
    pf_execution_observation_v1 execution_observation(pf_strategy_t strategy) const;
    /// Returns optional version-1 effective-settings JSON using the bounded two-call protocol.
    /// An absent getter or unusable receipt is nullopt, never a settings attestation.
    std::optional<std::string> effective_settings(pf_strategy_t strategy) const;

    /// Releases report-owned allocations populated by run_backtest_full().
    void free_report(pf_report_t* report) const noexcept;

private:
    using StrategyCreateFn = pf_strategy_t (*)(const char*);
    using StrategyFreeFn = void (*)(pf_strategy_t);
    using StrategySetInputFn = void (*)(pf_strategy_t, const char*, const char*);
    using StrategySetOverrideFn = void (*)(pf_strategy_t, const char*, const char*);
    using StrategySetChartTimezoneFn = void (*)(pf_strategy_t, const char*);
    using StrategySetSymbolDoubleFn = void (*)(pf_strategy_t, double);
    using StrategySetSymbolMetadataFn = void (*)(pf_strategy_t, const char*, double);
    using StrategySetSymbolStringFn = void (*)(pf_strategy_t, const char*);
    using StrategySetSymbolMemberFn = int (*)(pf_strategy_t, const char*, const char*);
    using StrategyAddSessionCorrectionFn = int (*)(pf_strategy_t, std::int32_t, const char*);
    using StrategyAddSessionHolidayFn = int (*)(pf_strategy_t, std::int32_t);
    using StrategySetCurrencyRatesFn = int (*)(pf_strategy_t, const char*, const char*,
                                               const std::int64_t*, const double*, std::int64_t);
    using StrategySetTickTableFn = int (*)(pf_strategy_t, const double*, const double*, int);
    using StrategySetSymbolFactsFn = int (*)(pf_strategy_t, const char*, const char*, const char*);
    using StrategySetSymbolFeedFn = int (*)(pf_strategy_t, const char*, const char*,
                                           const pf_bar_t*, const std::int64_t*, std::int32_t);
    using StrategySetChartFeedFn = int (*)(pf_strategy_t, const char*, const pf_bar_t*, int);
    using StrategySetTradeStartFn = void (*)(pf_strategy_t, std::int64_t);
    using StrategySetAuxFeedFn = int (*)(pf_strategy_t, const pf_bar_t*, int, const char*);
    // Mirror the additive C descriptor without requiring its declaration in older engine headers.
    struct ScratchTablesV1 {
        std::uint32_t struct_size;
        std::uint32_t version;
        std::uint32_t backend;
        std::uint32_t reserved;
        std::uint64_t maxima[11];
    };
    using StrategySetScratchTablesFn = int (*)(pf_strategy_t, const ScratchTablesV1*);
    using StrategyRequireScratchArenaFn = int (*)(pf_strategy_t);
    using StrategySetCachePolicyFn = int (*)(pf_strategy_t, const pf_cache_policy_v1*);
    using StrategyMemoryPlanFn =
        int (*)(pf_strategy_t, const pf_memory_plan_input_v1*, pf_memory_plan_v1*);
    using RunBacktestFullFn = void (*)(pf_strategy_t,
                                       pf_bar_t*,
                                       int,
                                       const char*,
                                       const char*,
                                       int,
                                       int,
                                       pf_magnifier_distribution_t,
                                       pf_report_t*);
    using StrategyDeclarationFn = int (*)();
    using StrategyGetLastErrorFn = const char* (*)(pf_strategy_t);
    using StrategyLastRunStatusFn = int (*)(pf_strategy_t);
    using StrategyWriteWarningsFn = int (*)(pf_strategy_t,
                                            int (*)(void*, const char*, std::uint64_t), void*);
    struct RunWarningFns {
        StrategyWriteWarningsFn write = nullptr;
        StrategyGetLastErrorFn get = nullptr;  // of an engine that has no other one
    };
    using StrategyTradeNameFn = const char* (*)(pf_strategy_t, int);
    struct TradeNameFns {
        StrategyTradeNameFn entry_id = nullptr;
        StrategyTradeNameFn entry_comment = nullptr;
        StrategyTradeNameFn exit_id = nullptr;
        StrategyTradeNameFn exit_comment = nullptr;
    };
    using StrategyCreateCheckedFn = int (*)(const char*, pf_strategy_t*, char*, std::size_t);
    using StrategySetCheckedFn =
        int (*)(pf_strategy_t, const char*, const char*, char*, std::size_t);
    using ReportFreeFn = void (*)(pf_report_t*);
    using AbiVersionFn = int (*)();
    using ProtocolVersionFn = std::uint32_t (*)();
    using SetSelectedWindowFn = int (*)(pf_strategy_t, const pf_selected_window_config_v1*);
    using SelectedWindowCountsFn = int (*)(pf_strategy_t, pf_selected_window_counts_v1*);
    using SetExecutionObserverFn = int (*)(pf_strategy_t, const pf_execution_observer_v1*);
    using ExecutionObservationFn = int (*)(pf_strategy_t, pf_execution_observation_v1*);
    using VersionGetFn = pf_version_t (*)();
    using VersionStringFn = const char* (*)();
    using EffectiveSettingsFn =
        int (*)(pf_strategy_t, char*, std::size_t, std::size_t*, char*, std::size_t);

    void close() noexcept;

    std::filesystem::path path_;
    void* library_handle_ = nullptr;
    int abi_version_value_ = 0;
    StrategyCreateFn strategy_create_ = nullptr;
    StrategyFreeFn strategy_free_ = nullptr;
    StrategySetInputFn strategy_set_input_ = nullptr;
    StrategySetOverrideFn strategy_set_override_ = nullptr;
    StrategySetChartTimezoneFn strategy_set_chart_timezone_ = nullptr;
    StrategySetSymbolDoubleFn strategy_set_syminfo_mintick_ = nullptr;
    StrategySetSymbolDoubleFn strategy_set_syminfo_pointvalue_ = nullptr;
    StrategySetSymbolMetadataFn strategy_set_syminfo_metadata_ = nullptr;
    StrategySetSymbolStringFn strategy_set_syminfo_timezone_ = nullptr;
    StrategySetSymbolStringFn strategy_set_syminfo_session_ = nullptr;
    StrategySetSymbolMemberFn strategy_set_syminfo_string_ = nullptr;
    StrategyAddSessionCorrectionFn strategy_add_syminfo_session_correction_ = nullptr;
    StrategyAddSessionHolidayFn strategy_add_syminfo_session_holiday_ = nullptr;
    StrategySetCurrencyRatesFn strategy_set_currency_rate_series_ = nullptr;
    StrategySetTickTableFn strategy_set_syminfo_tick_table_ = nullptr;
    StrategySetSymbolFactsFn strategy_set_symbol_facts_ = nullptr;
    StrategySetSymbolFeedFn strategy_set_symbol_feed_ = nullptr;
    StrategySetChartFeedFn strategy_set_native_security_feed_ = nullptr;
    StrategySetTradeStartFn strategy_set_trade_start_time_ = nullptr;
    StrategySetAuxFeedFn strategy_set_aux_security_feed_ = nullptr;
    StrategySetScratchTablesFn strategy_set_scratch_tables_v1_ = nullptr;
    StrategyRequireScratchArenaFn strategy_require_report_scratch_arena_v1_ = nullptr;
    StrategySetCachePolicyFn strategy_set_cache_policy_v1_ = nullptr;
    StrategyMemoryPlanFn strategy_memory_plan_v1_ = nullptr;
    RunBacktestFullFn run_backtest_full_ = nullptr;
    StrategyDeclarationFn strategy_declares_bar_magnifier_ = nullptr;
    StrategyGetLastErrorFn strategy_get_last_error_ = nullptr;
    StrategyGetLastErrorFn strategy_get_last_error_code_ = nullptr;
    StrategyGetLastErrorFn strategy_get_last_error_args_ = nullptr;
    StrategyLastRunStatusFn strategy_last_run_status_ = nullptr;
    RunWarningFns strategy_run_warnings_;
    TradeNameFns strategy_closed_trade_names_;
    StrategyCreateCheckedFn strategy_create_checked_ = nullptr;
    StrategySetCheckedFn strategy_set_input_checked_ = nullptr;
    StrategySetCheckedFn strategy_set_override_checked_ = nullptr;
    ReportFreeFn report_free_ = nullptr;
    AbiVersionFn pf_abi_version_ = nullptr;
    ProtocolVersionFn pf_selected_window_version_ = nullptr;
    SetSelectedWindowFn strategy_set_selected_window_v1_ = nullptr;
    SelectedWindowCountsFn strategy_selected_window_counts_v1_ = nullptr;
    ProtocolVersionFn pf_execution_observer_version_ = nullptr;
    SetExecutionObserverFn strategy_set_execution_observer_v1_ = nullptr;
    ExecutionObservationFn strategy_execution_observation_v1_ = nullptr;
    VersionGetFn pf_version_get_ = nullptr;
    VersionStringFn pf_version_string_ = nullptr;
    EffectiveSettingsFn strategy_get_effective_settings_ = nullptr;
};

}  // namespace hpo
}  // namespace pineforge
