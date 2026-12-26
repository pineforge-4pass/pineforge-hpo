#include <pineforge/hpo/error.hpp>
#include <pineforge/hpo/strategy_plugin.hpp>

#include "../core/json.hpp"
#include "run_warnings.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <locale>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <dlfcn.h>
#endif

namespace pineforge {
namespace hpo {
namespace {

#if defined(__unix__) || defined(__APPLE__)

std::string dynamic_loader_error() {
    const char* error = ::dlerror();
    return error != nullptr ? std::string(error) : std::string("unknown dynamic-loader error");
}

template <typename Function>
Function load_required_symbol(void* library, const std::filesystem::path& path, const char* name) {
    ::dlerror();
    void* const symbol = ::dlsym(library, name);
    const char* const error = ::dlerror();
    if (error != nullptr || symbol == nullptr) {
        throw TypedHpoError<std::runtime_error>(
            "hpo_plugin_invalid", {{"reason", "symbols"}},
            "strategy plugin '" + path.string() + "' is missing required symbol '" + name + "': " +
                (error != nullptr ? std::string(error) : std::string("symbol resolved to null")));
    }
    return reinterpret_cast<Function>(symbol);
}

template <typename Function>
Function load_optional_symbol(void* library, const char* name) {
    ::dlerror();
    void* const symbol = ::dlsym(library, name);
    const char* const error = ::dlerror();
    if (error != nullptr || symbol == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<Function>(symbol);
}

#endif

void reject_embedded_null(const std::string& value, const char* label) {
    if (value.find('\0') != std::string::npos) {
        throw TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "input"}},
            std::string(label) + " contains an embedded NUL byte");
    }
}

// A number as the engine's report writes it (Python's repr): the fewest digits that read back as
// the same number, with an exponent only below 1e-4 and from 1e16 on.
std::string report_number(double value) {
    std::string text;
    int digits = 1;
    for (;; ++digits) {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << std::scientific << std::setprecision(digits - 1) << value;
        text = out.str();
        if (digits == 17 || std::strtod(text.c_str(), nullptr) == value)
            break;
    }
    const int exponent = std::atoi(text.c_str() + text.find('e') + 1);
    if (exponent < -4 || exponent >= 16)
        return text;
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(std::max(digits - 1 - exponent, 1)) << value;
    return out.str();
}

enum class SettingKind { Input, Override };

void check_settings(const StrategyPlugin& plugin,
                    pf_strategy_t strategy,
                    int status,
                    SettingKind kind,
                    const char* diagnostic,
                    const std::string& key) {
    if (status == PF_SETTINGS_OK)
        return;
    std::string message(diagnostic);
    if (kind == SettingKind::Override)
        message += " for override '" + key + "'";
    else if (status == PF_SETTINGS_INVALID_ARGUMENT && !key.empty() &&
             (message == "value below minimum" || message == "value above maximum"))
        message += " for input '" + key + "'";
    const auto code = strategy ? plugin.last_error_code(strategy) : std::nullopt;
    if (code && !code->empty())
        throw EngineError(code, plugin.last_error_args(strategy), message);
    const auto entrypoint = kind == SettingKind::Override ? "strategy_set_override"
                                                         : "strategy_set_input";
    if (status == PF_SETTINGS_INVALID_ARGUMENT)
        throw TypedHpoError<>("setting_rejected", {{"entrypoint", entrypoint}}, message,
                              FailureOrigin::Engine);
    throw TypedHpoError<>(status == PF_SETTINGS_UNSUPPORTED ? "setting_unsupported"
                                                           : "engine_unclassified_error",
                          {}, message, FailureOrigin::Engine);
}

[[noreturn]] void selected_unavailable(const char* reason, const std::string& message) {
    throw TypedHpoError<>("hpo_walkforward_unavailable", {{"reason", reason}}, message);
}

void require_handle(pf_strategy_t strategy) {
    if (!strategy)
        throw TypedHpoError<>("hpo_invariant", {}, "selected execution requires a strategy handle");
}

void check_selected_setter(int status, const char* entrypoint, const char* contract_reason) {
    if (status == 0)
        return;
    const std::string message =
        std::string(entrypoint) + " refused with status " + std::to_string(status);
    if (status == -4)
        throw EngineError(std::string("out_of_memory"), std::string("{}"), message);
    if (status == -2)
        selected_unavailable(contract_reason, message);
    throw TypedHpoError<>("hpo_invariant", {}, message);
}

}  // namespace

EngineVersion validate_selected_engine_version(
    const std::optional<pf_version_t>& numbers,
    const std::optional<std::string>& full,
    const std::optional<std::string>& expected_manifest_version) {
    if (!numbers || !full) {
        selected_unavailable("engine_version_missing",
                             std::string("missing embedded engine metadata:") +
                                 (!numbers ? " pf_version_get" : "") +
                                 (!full ? " pf_version_string" : ""));
    }
    // Match the generator's MAJOR.MINOR.PATCH[-rc.N][-D-gSHA][-dirty] form.
    static const std::regex pattern(
        R"((0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*))"
        R"((-rc\.([1-9][0-9]*))?(-([0-9]+)-g[0-9a-fA-F]+)?(-dirty)?)");
    std::smatch match;
    if (!std::regex_match(*full, match, pattern))
        selected_unavailable("engine_version_invalid", "invalid embedded engine version: " + *full);
    const auto component = [&](std::size_t index) {
        const std::string text = match[index].str();
        std::uint32_t value = 0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
            value > static_cast<std::uint32_t>(std::numeric_limits<int>::max()))
            selected_unavailable("engine_version_invalid", "engine version component overflow");
        return value;
    };
    EngineVersion version;
    version.major = component(1);
    version.minor = component(2);
    version.patch = component(3);
    if (numbers->major < 0 || numbers->minor < 0 || numbers->patch < 0 ||
        version.major != static_cast<std::uint32_t>(numbers->major) ||
        version.minor != static_cast<std::uint32_t>(numbers->minor) ||
        version.patch != static_cast<std::uint32_t>(numbers->patch))
        selected_unavailable("engine_version_invalid",
                             "pf_version_get disagrees with pf_version_string");
    if (std::tie(version.major, version.minor, version.patch) < std::tuple{1u, 6u, 2u} ||
        match[4].matched)
        selected_unavailable("engine_revision",
                             "selected execution requires stable engine >= 1.6.2: " + *full);
    if (expected_manifest_version && *expected_manifest_version != *full)
        selected_unavailable("engine_identity",
                             "embedded engine version differs from the expected manifest version");
    version.full = *full;
    version.commit_sha = numbers->commit_sha ? numbers->commit_sha : "";
    return version;
}

PriceTickTable::PriceTickTable(std::vector<double> edges, std::vector<double> increments)
    : thresholds(std::move(edges)), ticks(std::move(increments)) {
    const auto invalid = [](const std::string& why) {
        return TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "study"}}, "syminfo.variable_tick_size " + why);
    };
    const auto max_count = static_cast<std::size_t>(std::numeric_limits<int>::max());
    if (thresholds.empty() || thresholds.size() > max_count ||
        ticks.size() != thresholds.size() + 1)
        throw invalid("needs at least one threshold and one more tick than thresholds");
    for (std::size_t i = 0; i < ticks.size(); ++i) {
        if (!std::isfinite(ticks[i]) || ticks[i] <= 0)
            throw invalid("tick " + std::to_string(i + 1) + " must be positive and finite");
    }
    for (std::size_t i = 0; i < thresholds.size(); ++i) {
        if (!std::isfinite(thresholds[i]) || thresholds[i] <= 0)
            throw invalid("threshold " + std::to_string(i + 1) + " must be positive and finite");
        if (i && thresholds[i] <= thresholds[i - 1])
            throw invalid("threshold " + std::to_string(i + 1) + " must be above threshold " +
                          std::to_string(i));
    }
}

StrategyPlugin::StrategyPlugin(std::filesystem::path path) : path_(std::move(path)) {
#if defined(__unix__) || defined(__APPLE__)
    if (path_.empty()) {
        throw TypedHpoError<std::invalid_argument>("hpo_plugin_invalid", {{"reason", "path"}},
                                                   "strategy plugin path is empty");
    }
    library_handle_ = ::dlopen(path_.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (library_handle_ == nullptr) {
        throw TypedHpoError<std::runtime_error>(
            "hpo_plugin_invalid", {{"reason", "load"}},
            "cannot load strategy plugin '" + path_.string() + "': " + dynamic_loader_error());
    }

    try {
        pf_abi_version_ =
            load_required_symbol<AbiVersionFn>(library_handle_, path_, "pf_abi_version");
        abi_version_value_ = pf_abi_version_();
        if (abi_version_value_ != PF_ABI_VERSION) {
            throw TypedHpoError<std::runtime_error>(
                "hpo_plugin_invalid", {{"reason", "abi"}},
                "strategy plugin '" + path_.string() + "' has PineForge ABI version " +
                    std::to_string(abi_version_value_) + ", expected " +
                    std::to_string(PF_ABI_VERSION));
        }

        strategy_create_ =
            load_required_symbol<StrategyCreateFn>(library_handle_, path_, "strategy_create");
        strategy_free_ =
            load_required_symbol<StrategyFreeFn>(library_handle_, path_, "strategy_free");
        strategy_set_input_ =
            load_required_symbol<StrategySetInputFn>(library_handle_, path_, "strategy_set_input");
        strategy_set_override_ = load_required_symbol<StrategySetOverrideFn>(
            library_handle_, path_, "strategy_set_override");
        strategy_set_chart_timezone_ = load_optional_symbol<StrategySetChartTimezoneFn>(
            library_handle_, "strategy_set_chart_timezone");
        strategy_set_syminfo_mintick_ = load_optional_symbol<StrategySetSymbolDoubleFn>(
            library_handle_, "strategy_set_syminfo_mintick");
        strategy_set_syminfo_pointvalue_ = load_optional_symbol<StrategySetSymbolDoubleFn>(
            library_handle_, "strategy_set_syminfo_pointvalue");
        strategy_set_syminfo_metadata_ = load_optional_symbol<StrategySetSymbolMetadataFn>(
            library_handle_, "strategy_set_syminfo_metadata");
        strategy_set_syminfo_timezone_ = load_optional_symbol<StrategySetSymbolStringFn>(
            library_handle_, "strategy_set_syminfo_timezone");
        strategy_set_syminfo_session_ = load_optional_symbol<StrategySetSymbolStringFn>(
            library_handle_, "strategy_set_syminfo_session");
        strategy_set_syminfo_string_ = load_optional_symbol<StrategySetSymbolMemberFn>(
            library_handle_, "strategy_set_syminfo_string");
        strategy_add_syminfo_session_correction_ =
            load_optional_symbol<StrategyAddSessionCorrectionFn>(
                library_handle_, "strategy_add_syminfo_session_correction");
        strategy_add_syminfo_session_holiday_ = load_optional_symbol<StrategyAddSessionHolidayFn>(
            library_handle_, "strategy_add_syminfo_session_holiday");
        strategy_set_currency_rate_series_ = load_optional_symbol<StrategySetCurrencyRatesFn>(
            library_handle_, "strategy_set_currency_rate_series");
        strategy_set_syminfo_tick_table_ = load_optional_symbol<StrategySetTickTableFn>(
            library_handle_, "strategy_set_syminfo_tick_table");
        strategy_set_symbol_facts_ = load_optional_symbol<StrategySetSymbolFactsFn>(
            library_handle_, "strategy_set_symbol_facts");
        strategy_set_symbol_feed_ = load_optional_symbol<StrategySetSymbolFeedFn>(
            library_handle_, "strategy_set_symbol_feed_borrowed_v1");
        if (strategy_set_symbol_feed_ == nullptr) {
            strategy_set_symbol_feed_ = load_optional_symbol<StrategySetSymbolFeedFn>(
                library_handle_, "strategy_set_symbol_feed");
        }
        strategy_set_native_security_feed_ = load_optional_symbol<StrategySetChartFeedFn>(
            library_handle_, "strategy_set_native_security_feed");
        strategy_set_trade_start_time_ = load_optional_symbol<StrategySetTradeStartFn>(
            library_handle_, "strategy_set_trade_start_time");
        strategy_set_aux_security_feed_ = load_optional_symbol<StrategySetAuxFeedFn>(
            library_handle_, "strategy_set_aux_security_feed_borrowed_v1");
        if (strategy_set_aux_security_feed_ == nullptr) {
            strategy_set_aux_security_feed_ = load_optional_symbol<StrategySetAuxFeedFn>(
                library_handle_, "strategy_set_aux_security_feed");
        }
        strategy_set_scratch_tables_v1_ = load_optional_symbol<StrategySetScratchTablesFn>(
            library_handle_, "strategy_set_scratch_tables_v1");
        strategy_require_report_scratch_arena_v1_ =
            load_optional_symbol<StrategyRequireScratchArenaFn>(
                library_handle_, "strategy_require_report_scratch_arena_v1");
        strategy_set_cache_policy_v1_ = load_optional_symbol<StrategySetCachePolicyFn>(
            library_handle_, "strategy_set_cache_policy_v1");
        strategy_memory_plan_v1_ = load_optional_symbol<StrategyMemoryPlanFn>(
            library_handle_, "strategy_memory_plan_v1");
        run_backtest_full_ =
            load_required_symbol<RunBacktestFullFn>(library_handle_, path_, "run_backtest_full");
        strategy_declares_bar_magnifier_ = load_optional_symbol<StrategyDeclarationFn>(
            library_handle_, "strategy_declares_bar_magnifier");
        strategy_get_last_error_ = load_required_symbol<StrategyGetLastErrorFn>(
            library_handle_, path_, "strategy_get_last_error");
        strategy_get_last_error_code_ = load_optional_symbol<StrategyGetLastErrorFn>(
            library_handle_, "strategy_get_last_error_code");
        strategy_get_last_error_args_ = load_optional_symbol<StrategyGetLastErrorFn>(
            library_handle_, "strategy_get_last_error_args");
        strategy_last_run_status_ = load_optional_symbol<StrategyLastRunStatusFn>(
            library_handle_, "strategy_last_run_status");
        strategy_run_warnings_.write = load_optional_symbol<StrategyWriteWarningsFn>(
            library_handle_, "strategy_write_run_warnings_v1");
        strategy_run_warnings_.get = load_optional_symbol<StrategyGetLastErrorFn>(
            library_handle_, "strategy_get_run_warnings");
        strategy_closed_trade_names_.entry_id = load_optional_symbol<StrategyTradeNameFn>(
            library_handle_, "strategy_closed_trade_entry_id");
        strategy_closed_trade_names_.entry_comment = load_optional_symbol<StrategyTradeNameFn>(
            library_handle_, "strategy_closed_trade_entry_comment");
        strategy_closed_trade_names_.exit_id = load_optional_symbol<StrategyTradeNameFn>(
            library_handle_, "strategy_closed_trade_exit_id");
        strategy_closed_trade_names_.exit_comment = load_optional_symbol<StrategyTradeNameFn>(
            library_handle_, "strategy_closed_trade_exit_comment");
        strategy_create_checked_ = load_optional_symbol<StrategyCreateCheckedFn>(
            library_handle_, "strategy_create_checked");
        strategy_set_input_checked_ = load_optional_symbol<StrategySetCheckedFn>(
            library_handle_, "strategy_set_input_checked");
        strategy_set_override_checked_ = load_optional_symbol<StrategySetCheckedFn>(
            library_handle_, "strategy_set_override_checked");
        pf_selected_window_version_ = load_optional_symbol<ProtocolVersionFn>(
            library_handle_, "pf_selected_window_version");
        strategy_set_selected_window_v1_ = load_optional_symbol<SetSelectedWindowFn>(
            library_handle_, "strategy_set_selected_window_v1");
        strategy_selected_window_counts_v1_ = load_optional_symbol<SelectedWindowCountsFn>(
            library_handle_, "strategy_selected_window_counts_v1");
        pf_execution_observer_version_ = load_optional_symbol<ProtocolVersionFn>(
            library_handle_, "pf_execution_observer_version");
        strategy_set_execution_observer_v1_ = load_optional_symbol<SetExecutionObserverFn>(
            library_handle_, "strategy_set_execution_observer_v1");
        strategy_execution_observation_v1_ = load_optional_symbol<ExecutionObservationFn>(
            library_handle_, "strategy_execution_observation_v1");
        pf_version_get_ = load_optional_symbol<VersionGetFn>(library_handle_, "pf_version_get");
        pf_version_string_ =
            load_optional_symbol<VersionStringFn>(library_handle_, "pf_version_string");
        strategy_get_effective_settings_ = load_optional_symbol<EffectiveSettingsFn>(
            library_handle_, "strategy_get_effective_settings");
        report_free_ = load_required_symbol<ReportFreeFn>(library_handle_, path_, "report_free");
    } catch (...) {
        close();
        throw;
    }
#else
    (void)path_;
    throw TypedHpoError<std::runtime_error>(
        "hpo_plugin_invalid", {{"reason", "platform"}},
        "StrategyPlugin currently supports only Unix dynamic libraries");
#endif
}

StrategyPlugin::~StrategyPlugin() {
    close();
}

StrategyPlugin::StrategyPlugin(StrategyPlugin&& other) noexcept
    : path_(std::move(other.path_)),
      library_handle_(other.library_handle_),
      abi_version_value_(other.abi_version_value_),
      strategy_create_(other.strategy_create_),
      strategy_free_(other.strategy_free_),
      strategy_set_input_(other.strategy_set_input_),
      strategy_set_override_(other.strategy_set_override_),
      strategy_set_chart_timezone_(other.strategy_set_chart_timezone_),
      strategy_set_syminfo_mintick_(other.strategy_set_syminfo_mintick_),
      strategy_set_syminfo_pointvalue_(other.strategy_set_syminfo_pointvalue_),
      strategy_set_syminfo_metadata_(other.strategy_set_syminfo_metadata_),
      strategy_set_syminfo_timezone_(other.strategy_set_syminfo_timezone_),
      strategy_set_syminfo_session_(other.strategy_set_syminfo_session_),
      strategy_set_syminfo_string_(other.strategy_set_syminfo_string_),
      strategy_add_syminfo_session_correction_(other.strategy_add_syminfo_session_correction_),
      strategy_add_syminfo_session_holiday_(other.strategy_add_syminfo_session_holiday_),
      strategy_set_currency_rate_series_(other.strategy_set_currency_rate_series_),
      strategy_set_syminfo_tick_table_(other.strategy_set_syminfo_tick_table_),
      strategy_set_symbol_facts_(other.strategy_set_symbol_facts_),
      strategy_set_symbol_feed_(other.strategy_set_symbol_feed_),
      strategy_set_native_security_feed_(other.strategy_set_native_security_feed_),
      strategy_set_trade_start_time_(other.strategy_set_trade_start_time_),
      strategy_set_aux_security_feed_(other.strategy_set_aux_security_feed_),
      strategy_set_scratch_tables_v1_(other.strategy_set_scratch_tables_v1_),
      strategy_require_report_scratch_arena_v1_(other.strategy_require_report_scratch_arena_v1_),
      strategy_set_cache_policy_v1_(other.strategy_set_cache_policy_v1_),
      strategy_memory_plan_v1_(other.strategy_memory_plan_v1_),
      run_backtest_full_(other.run_backtest_full_),
      strategy_declares_bar_magnifier_(other.strategy_declares_bar_magnifier_),
      strategy_get_last_error_(other.strategy_get_last_error_),
      strategy_get_last_error_code_(other.strategy_get_last_error_code_),
      strategy_get_last_error_args_(other.strategy_get_last_error_args_),
      strategy_last_run_status_(other.strategy_last_run_status_),
      strategy_run_warnings_(other.strategy_run_warnings_),
      strategy_closed_trade_names_(other.strategy_closed_trade_names_),
      strategy_create_checked_(other.strategy_create_checked_),
      strategy_set_input_checked_(other.strategy_set_input_checked_),
      strategy_set_override_checked_(other.strategy_set_override_checked_),
      report_free_(other.report_free_),
      pf_abi_version_(other.pf_abi_version_),
      pf_selected_window_version_(other.pf_selected_window_version_),
      strategy_set_selected_window_v1_(other.strategy_set_selected_window_v1_),
      strategy_selected_window_counts_v1_(other.strategy_selected_window_counts_v1_),
      pf_execution_observer_version_(other.pf_execution_observer_version_),
      strategy_set_execution_observer_v1_(other.strategy_set_execution_observer_v1_),
      strategy_execution_observation_v1_(other.strategy_execution_observation_v1_),
      pf_version_get_(other.pf_version_get_),
      pf_version_string_(other.pf_version_string_),
      strategy_get_effective_settings_(other.strategy_get_effective_settings_) {
    other.library_handle_ = nullptr;
    other.abi_version_value_ = 0;
    other.strategy_create_ = nullptr;
    other.strategy_free_ = nullptr;
    other.strategy_set_input_ = nullptr;
    other.strategy_set_override_ = nullptr;
    other.strategy_set_chart_timezone_ = nullptr;
    other.strategy_set_syminfo_mintick_ = nullptr;
    other.strategy_set_syminfo_pointvalue_ = nullptr;
    other.strategy_set_syminfo_metadata_ = nullptr;
    other.strategy_set_syminfo_timezone_ = nullptr;
    other.strategy_set_syminfo_session_ = nullptr;
    other.strategy_set_syminfo_string_ = nullptr;
    other.strategy_add_syminfo_session_correction_ = nullptr;
    other.strategy_add_syminfo_session_holiday_ = nullptr;
    other.strategy_set_currency_rate_series_ = nullptr;
    other.strategy_set_syminfo_tick_table_ = nullptr;
    other.strategy_set_symbol_facts_ = nullptr;
    other.strategy_set_symbol_feed_ = nullptr;
    other.strategy_set_native_security_feed_ = nullptr;
    other.strategy_set_trade_start_time_ = nullptr;
    other.strategy_set_aux_security_feed_ = nullptr;
    other.strategy_set_scratch_tables_v1_ = nullptr;
    other.strategy_require_report_scratch_arena_v1_ = nullptr;
    other.strategy_set_cache_policy_v1_ = nullptr;
    other.strategy_memory_plan_v1_ = nullptr;
    other.run_backtest_full_ = nullptr;
    other.strategy_declares_bar_magnifier_ = nullptr;
    other.strategy_get_last_error_ = nullptr;
    other.strategy_get_last_error_code_ = nullptr;
    other.strategy_get_last_error_args_ = nullptr;
    other.strategy_last_run_status_ = nullptr;
    other.strategy_closed_trade_names_ = {};
    other.strategy_create_checked_ = nullptr;
    other.strategy_set_input_checked_ = nullptr;
    other.strategy_set_override_checked_ = nullptr;
    other.report_free_ = nullptr;
    other.pf_abi_version_ = nullptr;
    other.pf_selected_window_version_ = nullptr;
    other.strategy_set_selected_window_v1_ = nullptr;
    other.strategy_selected_window_counts_v1_ = nullptr;
    other.pf_execution_observer_version_ = nullptr;
    other.strategy_set_execution_observer_v1_ = nullptr;
    other.strategy_execution_observation_v1_ = nullptr;
    other.pf_version_get_ = nullptr;
    other.pf_version_string_ = nullptr;
    other.strategy_get_effective_settings_ = nullptr;
    other.strategy_run_warnings_ = {};
}

StrategyPlugin& StrategyPlugin::operator=(StrategyPlugin&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    close();
    path_ = std::move(other.path_);
    library_handle_ = other.library_handle_;
    abi_version_value_ = other.abi_version_value_;
    strategy_create_ = other.strategy_create_;
    strategy_free_ = other.strategy_free_;
    strategy_set_input_ = other.strategy_set_input_;
    strategy_set_override_ = other.strategy_set_override_;
    strategy_set_chart_timezone_ = other.strategy_set_chart_timezone_;
    strategy_set_syminfo_mintick_ = other.strategy_set_syminfo_mintick_;
    strategy_set_syminfo_pointvalue_ = other.strategy_set_syminfo_pointvalue_;
    strategy_set_syminfo_metadata_ = other.strategy_set_syminfo_metadata_;
    strategy_set_syminfo_timezone_ = other.strategy_set_syminfo_timezone_;
    strategy_set_syminfo_session_ = other.strategy_set_syminfo_session_;
    strategy_set_syminfo_string_ = other.strategy_set_syminfo_string_;
    strategy_add_syminfo_session_correction_ = other.strategy_add_syminfo_session_correction_;
    strategy_add_syminfo_session_holiday_ = other.strategy_add_syminfo_session_holiday_;
    strategy_set_currency_rate_series_ = other.strategy_set_currency_rate_series_;
    strategy_set_syminfo_tick_table_ = other.strategy_set_syminfo_tick_table_;
    strategy_set_symbol_facts_ = other.strategy_set_symbol_facts_;
    strategy_set_symbol_feed_ = other.strategy_set_symbol_feed_;
    strategy_set_native_security_feed_ = other.strategy_set_native_security_feed_;
    strategy_set_trade_start_time_ = other.strategy_set_trade_start_time_;
    strategy_set_aux_security_feed_ = other.strategy_set_aux_security_feed_;
    strategy_set_scratch_tables_v1_ = other.strategy_set_scratch_tables_v1_;
    strategy_require_report_scratch_arena_v1_ = other.strategy_require_report_scratch_arena_v1_;
    strategy_set_cache_policy_v1_ = other.strategy_set_cache_policy_v1_;
    strategy_memory_plan_v1_ = other.strategy_memory_plan_v1_;
    run_backtest_full_ = other.run_backtest_full_;
    strategy_declares_bar_magnifier_ = other.strategy_declares_bar_magnifier_;
    strategy_get_last_error_ = other.strategy_get_last_error_;
    strategy_get_last_error_code_ = other.strategy_get_last_error_code_;
    strategy_get_last_error_args_ = other.strategy_get_last_error_args_;
    strategy_last_run_status_ = other.strategy_last_run_status_;
    strategy_run_warnings_ = other.strategy_run_warnings_;
    strategy_closed_trade_names_ = other.strategy_closed_trade_names_;
    strategy_create_checked_ = other.strategy_create_checked_;
    strategy_set_input_checked_ = other.strategy_set_input_checked_;
    strategy_set_override_checked_ = other.strategy_set_override_checked_;
    report_free_ = other.report_free_;
    pf_abi_version_ = other.pf_abi_version_;
    pf_selected_window_version_ = other.pf_selected_window_version_;
    strategy_set_selected_window_v1_ = other.strategy_set_selected_window_v1_;
    strategy_selected_window_counts_v1_ = other.strategy_selected_window_counts_v1_;
    pf_execution_observer_version_ = other.pf_execution_observer_version_;
    strategy_set_execution_observer_v1_ = other.strategy_set_execution_observer_v1_;
    strategy_execution_observation_v1_ = other.strategy_execution_observation_v1_;
    pf_version_get_ = other.pf_version_get_;
    pf_version_string_ = other.pf_version_string_;
    strategy_get_effective_settings_ = other.strategy_get_effective_settings_;

    other.library_handle_ = nullptr;
    other.abi_version_value_ = 0;
    other.strategy_create_ = nullptr;
    other.strategy_free_ = nullptr;
    other.strategy_set_input_ = nullptr;
    other.strategy_set_override_ = nullptr;
    other.strategy_set_chart_timezone_ = nullptr;
    other.strategy_set_syminfo_mintick_ = nullptr;
    other.strategy_set_syminfo_pointvalue_ = nullptr;
    other.strategy_set_syminfo_metadata_ = nullptr;
    other.strategy_set_syminfo_timezone_ = nullptr;
    other.strategy_set_syminfo_session_ = nullptr;
    other.strategy_set_syminfo_string_ = nullptr;
    other.strategy_add_syminfo_session_correction_ = nullptr;
    other.strategy_add_syminfo_session_holiday_ = nullptr;
    other.strategy_set_currency_rate_series_ = nullptr;
    other.strategy_set_syminfo_tick_table_ = nullptr;
    other.strategy_set_symbol_facts_ = nullptr;
    other.strategy_set_symbol_feed_ = nullptr;
    other.strategy_set_native_security_feed_ = nullptr;
    other.strategy_set_trade_start_time_ = nullptr;
    other.strategy_set_aux_security_feed_ = nullptr;
    other.strategy_set_scratch_tables_v1_ = nullptr;
    other.strategy_require_report_scratch_arena_v1_ = nullptr;
    other.strategy_set_cache_policy_v1_ = nullptr;
    other.strategy_memory_plan_v1_ = nullptr;
    other.run_backtest_full_ = nullptr;
    other.strategy_declares_bar_magnifier_ = nullptr;
    other.strategy_get_last_error_ = nullptr;
    other.strategy_get_last_error_code_ = nullptr;
    other.strategy_get_last_error_args_ = nullptr;
    other.strategy_last_run_status_ = nullptr;
    other.strategy_closed_trade_names_ = {};
    other.strategy_create_checked_ = nullptr;
    other.strategy_set_input_checked_ = nullptr;
    other.strategy_set_override_checked_ = nullptr;
    other.report_free_ = nullptr;
    other.pf_abi_version_ = nullptr;
    other.pf_selected_window_version_ = nullptr;
    other.strategy_set_selected_window_v1_ = nullptr;
    other.strategy_selected_window_counts_v1_ = nullptr;
    other.pf_execution_observer_version_ = nullptr;
    other.strategy_set_execution_observer_v1_ = nullptr;
    other.strategy_execution_observation_v1_ = nullptr;
    other.pf_version_get_ = nullptr;
    other.pf_version_string_ = nullptr;
    other.strategy_get_effective_settings_ = nullptr;
    other.strategy_run_warnings_ = {};
    return *this;
}

pf_strategy_t StrategyPlugin::create_strategy() const {
    pf_strategy_t strategy = nullptr;
    if (strategy_create_checked_) {
        std::array<char, 4096> error{};
        const auto status =
            strategy_create_checked_(nullptr, &strategy, error.data(), error.size());
        if (status != PF_SETTINGS_OK) {
            if (strategy)
                free_strategy(strategy);
            throw TypedHpoError<>("hpo_strategy_create_failed", {}, error.data());
        }
    } else {
        strategy = strategy_create_(nullptr);
    }
    if (strategy == nullptr) {
        throw TypedHpoError<std::runtime_error>(
            "hpo_strategy_create_failed", {},
            "strategy_create returned null for plugin '" + path_.string() + "'");
    }
    return strategy;
}

void StrategyPlugin::free_strategy(pf_strategy_t strategy) const noexcept {
    if (strategy_free_ != nullptr) {
        strategy_free_(strategy);
    }
}

void StrategyPlugin::set_input(pf_strategy_t strategy,
                               const std::string& key,
                               const std::string& value) const {
    if (strategy == nullptr) {
        throw TypedHpoError<std::invalid_argument>("hpo_invariant", {},
                                                   "cannot set input on a null strategy handle");
    }
    reject_embedded_null(key, "input key");
    reject_embedded_null(value, "input value");
    if (strategy_set_input_checked_) {
        std::array<char, 4096> error{};
        const auto status = strategy_set_input_checked_(strategy, key.c_str(), value.c_str(),
                                                        error.data(), error.size());
        check_settings(*this, strategy, status, SettingKind::Input, error.data(), key);
    } else {
        strategy_set_input_(strategy, key.c_str(), value.c_str());
    }
}

void StrategyPlugin::set_override(pf_strategy_t strategy,
                                  const std::string& key,
                                  const std::string& value) const {
    if (strategy == nullptr) {
        throw TypedHpoError<std::invalid_argument>("hpo_invariant", {},
                                                   "cannot set override on a null strategy handle");
    }
    reject_embedded_null(key, "override key");
    reject_embedded_null(value, "override value");
    if (strategy_set_override_checked_) {
        std::array<char, 4096> error{};
        const auto status = strategy_set_override_checked_(strategy, key.c_str(), value.c_str(),
                                                           error.data(), error.size());
        check_settings(*this, strategy, status, SettingKind::Override, error.data(), key);
    } else {
        strategy_set_override_(strategy, key.c_str(), value.c_str());
    }
}

void StrategyPlugin::set_chart_timezone(pf_strategy_t strategy, const std::string& timezone) const {
    if (timezone.empty()) {
        return;
    }
    if (strategy == nullptr) {
        throw TypedHpoError<std::invalid_argument>(
            "hpo_invariant", {}, "cannot set chart timezone on a null strategy handle");
    }
    reject_embedded_null(timezone, "chart timezone");
    if (strategy_set_chart_timezone_ == nullptr) {
        throw TypedHpoError<std::runtime_error>(
            "hpo_plugin_invalid", {{"reason", "setter_missing"}},
            "strategy plugin '" + path_.string() + "' does not support a chart timezone");
    }
    strategy_set_chart_timezone_(strategy, timezone.c_str());
}

void StrategyPlugin::set_symbol_info(pf_strategy_t strategy, const SymbolInfo& info) const {
    if (strategy == nullptr)
        throw TypedHpoError<std::invalid_argument>(
            "hpo_invariant", {}, "cannot set symbol info on a null strategy handle");
    for (const auto& value : {info.mintick, info.pointvalue, info.qty_step, info.mincontract}) {
        if (value && (!std::isfinite(*value) || *value <= 0.0))
            throw TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "backtest"}},
                "symbol numbers must be finite and positive");
    }
    if (info.series_origin_ms && (*info.series_origin_ms < 1 ||
                                 *info.series_origin_ms >= (std::int64_t{1} << 53))) {
        throw TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "study"}},
            "syminfo.series_origin_ms must be a positive integer");
    }
    const auto& calendar = info.session_calendar;
    if (!calendar.empty()) {
        const auto invalid = [](const std::string& why) {
            return TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "study"}}, "syminfo." + why);
        };
        const auto key = [](const char* side, std::size_t day) {
            return std::string("symbol_calendar_") + side + ':' + std::to_string(day);
        };
        // The engine reads at most nine index digits; doubles hold integers below 2^53 exactly.
        constexpr std::int64_t limit = std::int64_t{1} << 53;
        if (calendar.size() > 999999999)
            throw invalid("symbol_calendar_days must be a positive integer below 1000000000");
        for (std::size_t day = 0; day < calendar.size(); ++day) {
            const auto open = calendar[day].first;
            const auto close = calendar[day].second;
            if (open <= -limit || open >= limit)
                throw invalid(key("open", day) + " must be an integer below 2^53 in magnitude");
            if (close <= -limit || close >= limit)
                throw invalid(key("close", day) + " must be an integer below 2^53 in magnitude");
            if (close <= open)
                throw invalid(key("close", day) + " must be after syminfo." + key("open", day));
            if (day > 0 && open < calendar[day - 1].second)
                throw invalid(key("open", day) + " must not be before syminfo." +
                              key("close", day - 1));
        }
    }
    reject_embedded_null(info.timezone, "symbol timezone");
    reject_embedded_null(info.session, "symbol session");
    for (const auto& [key, value] : info.strings) {
        reject_embedded_null(key, "symbol text member");
        reject_embedded_null(value, "symbol text member value");
    }
    for (const auto& entry : info.metadata)
        reject_embedded_null(entry.first, "symbol metadata key");
    for (const auto& field : info.other_fields) {
        reject_embedded_null(field.field, "symbol field");
        if (const auto* text = std::get_if<std::string>(&field.value))
            reject_embedded_null(*text, "symbol field value");
    }
    for (const auto& entry : info.session_corrections)
        reject_embedded_null(entry.second, "session correction");
    for (const auto& pair : info.currency_rates) {
        reject_embedded_null(pair.from, "currency code");
        reject_embedded_null(pair.to, "currency code");
        // The engine reads both arrays by one count.
        if (pair.times.size() != pair.rates.size())
            throw TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "study"}},
                "syminfo.currency_rates needs one rate for each time");
    }
    const auto require_setter = [](bool available, const std::string& key, const char* setter) {
        if (!available)
            throw TypedHpoError<std::runtime_error>(
                "hpo_plugin_invalid", {{"reason", "setter_missing"}},
                "strategy plugin does not support requested symbol info: syminfo." + key +
                    " needs " + setter);
    };
    const char* const metadata_setter = "strategy_set_syminfo_metadata";
    if (info.qty_step)
        require_setter(strategy_set_syminfo_metadata_, "qty_step", metadata_setter);
    if (info.mincontract)
        require_setter(strategy_set_syminfo_metadata_, "mincontract", metadata_setter);
    if (info.series_origin_ms)
        require_setter(strategy_set_syminfo_metadata_, "series_origin_ms", metadata_setter);
    if (!calendar.empty())
        require_setter(strategy_set_syminfo_metadata_, "symbol_calendar_days", metadata_setter);
    if (!info.metadata.empty())
        require_setter(strategy_set_syminfo_metadata_, info.metadata.front().first,
                       metadata_setter);
    if (!info.strings.empty())
        require_setter(strategy_set_syminfo_string_, info.strings.front().first,
                       "strategy_set_syminfo_string");
    if (!info.session_corrections.empty())
        require_setter(strategy_add_syminfo_session_correction_, "session_corrections",
                       "strategy_add_syminfo_session_correction");
    if (!info.session_holidays.empty())
        require_setter(strategy_add_syminfo_session_holiday_, "session_holidays",
                       "strategy_add_syminfo_session_holiday");
    if (!info.currency_rates.empty())
        require_setter(strategy_set_currency_rate_series_, "currency_rates",
                       "strategy_set_currency_rate_series");
    if ((info.mintick && !strategy_set_syminfo_mintick_) ||
        (info.pointvalue && !strategy_set_syminfo_pointvalue_) ||
        (!info.timezone.empty() && !strategy_set_syminfo_timezone_) ||
        (!info.session.empty() && !strategy_set_syminfo_session_)) {
        throw TypedHpoError<std::runtime_error>(
            "hpo_plugin_invalid", {{"reason", "setter_missing"}},
            "strategy plugin does not support requested symbol info");
    }
    if (info.variable_tick_size && !strategy_set_syminfo_tick_table_) {
        throw TypedHpoError<std::runtime_error>(
            "hpo_plugin_invalid", {{"reason", "setter_missing"}},
            "syminfo.variable_tick_size needs strategy_set_syminfo_tick_table");
    }
    const auto check_accepted = [&](int status, const std::string& what) {
        if (status == 0)
            return;
        const auto error = last_error(strategy);
        throw EngineError(last_error_code(strategy), last_error_args(strategy),
                          "the engine refused syminfo." + what + (error.empty() ? "" : ": " + error));
    };
    // The engine alone decides which of the two order sizes are cut to.
    if (info.qty_step)
        strategy_set_syminfo_metadata_(strategy, "qty_step", *info.qty_step);
    if (info.mincontract)
        strategy_set_syminfo_metadata_(strategy, "mincontract", *info.mincontract);
    if (info.series_origin_ms) {
        strategy_set_syminfo_metadata_(strategy, "series_origin_ms",
                                      static_cast<double>(*info.series_origin_ms));
    }
    if (!calendar.empty()) {
        strategy_set_syminfo_metadata_(strategy, "symbol_calendar_days",
                                      static_cast<double>(calendar.size()));
        for (std::size_t day = 0; day < calendar.size(); ++day) {
            const auto index = std::to_string(day);
            strategy_set_syminfo_metadata_(strategy, ("symbol_calendar_open:" + index).c_str(),
                                          static_cast<double>(calendar[day].first));
            strategy_set_syminfo_metadata_(strategy, ("symbol_calendar_close:" + index).c_str(),
                                          static_cast<double>(calendar[day].second));
        }
    }
    // As the engine's report does, a plugin without the setter runs on without the field.
    for (const auto& field : info.other_fields) {
        if (const auto* text = std::get_if<std::string>(&field.value)) {
            if (strategy_set_syminfo_string_)
                strategy_set_syminfo_string_(strategy, field.field.c_str(), text->c_str());
        } else if (strategy_set_syminfo_metadata_) {
            strategy_set_syminfo_metadata_(strategy, field.field.c_str(),
                                          std::get<double>(field.value));
        }
    }
    for (const auto& [key, value] : info.strings) {
        const int status = strategy_set_syminfo_string_(strategy, key.c_str(), value.c_str());
        // A strategy that doesn't keep one of the other members, or doesn't know it, says so by
        // the same status and runs on without it. These three decide when the script trades.
        if (key == "session_kind" || key == "regular_hours" || key == "extended_hours")
            check_accepted(status, key);
    }
    for (const auto& [key, value] : info.metadata)
        strategy_set_syminfo_metadata_(strategy, key.c_str(), value);
    if (info.mintick)
        strategy_set_syminfo_mintick_(strategy, *info.mintick);
    if (info.pointvalue)
        strategy_set_syminfo_pointvalue_(strategy, *info.pointvalue);
    if (!info.timezone.empty())
        strategy_set_syminfo_timezone_(strategy, info.timezone.c_str());
    if (!info.session.empty())
        strategy_set_syminfo_session_(strategy, info.session.c_str());
    for (const auto& [date, hours] : info.session_corrections)
        check_accepted(strategy_add_syminfo_session_correction_(strategy, date, hours.c_str()),
                       "session_corrections date " + std::to_string(date));
    for (const auto date : info.session_holidays)
        check_accepted(strategy_add_syminfo_session_holiday_(strategy, date),
                       "session_holidays date " + std::to_string(date));
    for (const auto& pair : info.currency_rates)
        check_accepted(strategy_set_currency_rate_series_(
                           strategy, pair.from.c_str(), pair.to.c_str(), pair.times.data(),
                           pair.rates.data(), static_cast<std::int64_t>(pair.times.size())),
                       "currency_rates from " + pair.from + " to " + pair.to);
    if (const auto& table = info.variable_tick_size) {
        const int status = strategy_set_syminfo_tick_table_(
            strategy, table->thresholds.data(), table->ticks.data(),
            static_cast<int>(table->thresholds.size()));
        if (status != 0)
            throw TypedHpoError<std::runtime_error>(
                "hpo_plugin_invalid", {{"reason", "validation"}},
                "strategy_set_syminfo_tick_table refused syminfo.variable_tick_size with status " +
                    std::to_string(status));
    }
}

void StrategyPlugin::set_scratch_tables_bounded_default(pf_strategy_t strategy) const {
    if (!strategy_set_scratch_tables_v1_)
        throw TypedHpoError<std::runtime_error>(
            "strategy_library_incompatible", {{"reason", "setter_missing"}},
            "jailed execution requires strategy_set_scratch_tables_v1", FailureOrigin::Engine);
    if (!strategy)
        throw TypedHpoError<std::invalid_argument>(
            "hpo_invariant", {}, "cannot set scratch tables on a null strategy handle");
    static_assert(sizeof(ScratchTablesV1) == 104,
                  "scratch-table v1 has four uint32 headers and eleven uint64 maxima");
    static_assert(offsetof(ScratchTablesV1, maxima) == 16,
                  "scratch-table v1 maxima begin at byte 16");
    ScratchTablesV1 descriptor{};
    descriptor.struct_size = sizeof(descriptor);
    descriptor.version = 1;
    descriptor.backend = 1;
    if (strategy_set_scratch_tables_v1_(strategy, &descriptor) != 0)
        throw EngineError(last_error_code(strategy), last_error_args(strategy),
                          "the engine refused its bounded-memory scratch tables: " +
                              last_error(strategy));
}

void StrategyPlugin::require_scratch_arena(pf_strategy_t strategy) const {
    if (!strategy_require_report_scratch_arena_v1_)
        throw TypedHpoError<std::runtime_error>(
            "strategy_library_incompatible", {{"reason", "symbol_missing"}},
            "jailed execution requires strategy_require_report_scratch_arena_v1",
            FailureOrigin::Engine);
    if (!strategy)
        throw TypedHpoError<std::invalid_argument>(
            "hpo_invariant", {}, "cannot admit a scratch arena on a null strategy handle");
    if (strategy_require_report_scratch_arena_v1_(strategy) != 0)
        throw EngineError(last_error_code(strategy), last_error_args(strategy),
                          "the engine refused the scratch arena: " + last_error(strategy));
}

std::optional<RunMemoryPlan> StrategyPlugin::memory_plan(pf_strategy_t strategy,
                                                         std::size_t bar_count,
                                                         const std::string& input_timeframe,
                                                         const std::string& script_timeframe,
                                                         std::optional<bool> bar_magnifier,
                                                         int magnifier_samples) const {
    if (!strategy || !can_limit_memory())
        return std::nullopt;
    pf_memory_plan_input_v1 input{};
    input.struct_size = sizeof(input);
    input.version = 1;
    input.chart_bars = static_cast<std::int64_t>(bar_count);
    input.input_tf = input_timeframe.c_str();
    input.script_tf = script_timeframe.c_str();
    input.bar_magnifier = bar_magnifier.value_or(
        strategy_declares_bar_magnifier_ && strategy_declares_bar_magnifier_() == 1);
    input.magnifier_samples = magnifier_samples;
    pf_memory_plan_v1 plan{};
    plan.struct_size = sizeof(plan);
    plan.version = 1;
    if (strategy_memory_plan_v1_(strategy, &input, &plan) != 0)
        return std::nullopt;
    // The engine writes its largest number for a part without an end. Sums need smaller ones.
    const auto counted = [](std::uint64_t bytes) {
        return std::min(bytes, std::uint64_t{1} << 50U);
    };
    RunMemoryPlan result;
    result.stores = counted(plan.store_bytes);
    for (const auto bytes : {plan.fixed_bytes, plan.feed_bytes, plan.request_bytes})
        result.outside += counted(bytes);
    for (const auto bytes : {plan.position_bytes, plan.order_bytes, plan.script_bytes,
                             plan.list_bytes})
        result.most += counted(bytes);
    return result;
}

std::uint64_t StrategyPlugin::set_memory_limit(pf_strategy_t strategy, std::uint64_t bytes) const {
    if (!strategy_set_cache_policy_v1_)
        throw TypedHpoError<std::runtime_error>(
            "hpo_plugin_invalid", {{"reason", "setter_missing"}},
            "strategy library has no strategy_set_cache_policy_v1; "
            "the memory of a run can't be limited");
    if (!strategy)
        throw TypedHpoError<std::invalid_argument>(
            "hpo_invariant", {}, "cannot limit the memory of a null strategy handle");
    const auto accepted = [&](std::uint64_t total) {
        const pf_cache_policy_entry_v1 all_stores{PF_CACHE_KIND_TOTAL_MEMORY, 0, total};
        const pf_cache_policy_v1 policy{sizeof(policy), 1, 1, &all_stores, {0, 0}};
        return strategy_set_cache_policy_v1_(strategy, &policy) == 0;
    };
    if (accepted(bytes))
        return bytes;
    const auto code = last_error_code(strategy);
    const auto args = last_error_args(strategy);
    const auto message = "the engine refused a memory limit of " + std::to_string(bytes) +
                         " bytes: " + last_error(strategy);
    // It names its smallest limit when it refuses a smaller one.
    std::smatch smallest;
    if (args && std::regex_search(*args, smallest,
                                  std::regex(R"re("minimum_bytes":"([0-9]{1,18})")re"))) {
        const auto least = std::stoull(smallest[1].str());
        if (least > bytes && accepted(least))
            return least;
    }
    throw EngineError(code, args, message);
}

void StrategyPlugin::run_backtest_full(pf_strategy_t strategy,
                                       const pf_bar_t* bars,
                                       int bar_count,
                                       const std::string& input_timeframe,
                                       const std::string& script_timeframe,
                                       std::optional<bool> bar_magnifier,
                                       int magnifier_samples,
                                       pf_magnifier_distribution_t magnifier_distribution,
                                       pf_report_t* report) const {
    if (strategy == nullptr) {
        throw TypedHpoError<std::invalid_argument>("hpo_invariant", {},
                                                   "cannot run a null strategy handle");
    }
    if (bar_count < 0 || (bar_count > 0 && bars == nullptr)) {
        throw TypedHpoError<std::invalid_argument>("hpo_invariant", {},
                                                   "invalid OHLCV array passed to strategy plugin");
    }
    if (report == nullptr) {
        throw TypedHpoError<std::invalid_argument>("hpo_invariant", {}, "report pointer is null");
    }
    reject_embedded_null(input_timeframe, "input timeframe");
    reject_embedded_null(script_timeframe, "script timeframe");

    // Only a script that declares the magnifier has this export. The engine's own -1 for "not
    // given" is no substitute: a library from an older generator reads any number but 0 as on.
    const bool magnify = bar_magnifier.value_or(
        strategy_declares_bar_magnifier_ && strategy_declares_bar_magnifier_() == 1);

    // The engine consumes bars as immutable input. Its legacy public ABI has a
    // non-const pointer, so the const_cast is kept at this single boundary.
    run_backtest_full_(strategy, const_cast<pf_bar_t*>(bars), bar_count, input_timeframe.c_str(),
                       script_timeframe.c_str(), magnify ? 1 : 0, magnifier_samples,
                       magnifier_distribution, report);
}

void StrategyPlugin::set_trade_start_time(pf_strategy_t strategy,
                                          std::int64_t timestamp_ms) const {
    if (strategy == nullptr)
        throw TypedHpoError<std::invalid_argument>("hpo_invariant", {},
                                                   "--trade-start-ms: null strategy handle");
    if (strategy_set_trade_start_time_ == nullptr)
        throw TypedHpoError<std::runtime_error>(
            "hpo_plugin_invalid", {{"reason", "setter_missing"}},
            "--trade-start-ms: strategy library has no strategy_set_trade_start_time");
    strategy_set_trade_start_time_(strategy, timestamp_ms);
}

void StrategyPlugin::set_aux_security_feed(pf_strategy_t strategy, const pf_bar_t* bars,
                                           std::size_t bar_count,
                                           const std::string& input_timeframe) const {
    if (strategy == nullptr)
        throw TypedHpoError<std::invalid_argument>("hpo_invariant", {},
                                                   "--aux-security-feed: null strategy handle");
    if (bar_count > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw TypedHpoError<std::invalid_argument>(
            "hpo_dataset_invalid", {},
            "--aux-security-feed exceeds the PineForge C ABI bar-count limit");
    reject_embedded_null(input_timeframe, "--aux-security-input-tf");
    if (strategy_set_aux_security_feed_ == nullptr)
        throw TypedHpoError<std::runtime_error>(
            "hpo_plugin_invalid", {{"reason", "setter_missing"}},
            "--aux-security-feed: strategy library has no strategy_set_aux_security_feed");
    if (strategy_set_aux_security_feed_(strategy, bars, static_cast<int>(bar_count),
                                        input_timeframe.c_str()) != 0) {
        const auto error = last_error(strategy);
        throw EngineError(
            last_error_code(strategy), last_error_args(strategy),
            "--aux-security-feed: the engine refused the bars" + (error.empty() ? "" : ": " + error));
    }
}

void StrategyPlugin::set_symbol_feeds(pf_strategy_t strategy, const SymbolFeeds& symbols) const {
    if (symbols.empty())
        return;
    const auto own = [](const SymbolData& symbol) { return symbol.symbol.empty(); };
    if (std::any_of(symbols.begin(), symbols.end(), own) && !strategy_set_native_security_feed_)
        throw TypedHpoError<std::runtime_error>(
            "hpo_plugin_invalid", {{"reason", "setter_missing"}},
            "--symbol-feeds: strategy library has no strategy_set_native_security_feed; "
            "the chart's own feeds cannot be installed");
    if (!std::all_of(symbols.begin(), symbols.end(), own) &&
        (!strategy_set_symbol_facts_ || !strategy_set_symbol_feed_))
        throw TypedHpoError<std::runtime_error>(
            "hpo_plugin_invalid", {{"reason", "setter_missing"}},
            "--symbol-feeds: strategy library has no " +
                std::string(!strategy_set_symbol_facts_ ? "strategy_set_symbol_facts " : "") +
                (!strategy_set_symbol_feed_ ? "strategy_set_symbol_feed" : "") +
                "; other symbols' bars cannot be installed (engine 1.0.0 or later)");
    if (!strategy)
        throw TypedHpoError<std::invalid_argument>("hpo_invariant", {},
                                                   "--symbol-feeds: null strategy handle");
    const auto refused = [&](const std::string& what) {
        const auto error = last_error(strategy);
        throw EngineError(
            last_error_code(strategy), last_error_args(strategy),
            "--symbol-feeds: the engine refused " + what + (error.empty() ? "" : ": " + error));
    };
    for (const auto& symbol : symbols) {
        reject_embedded_null(symbol.symbol, "symbol key");
        if (own(symbol) && !symbol.facts.empty())
            throw TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "symbol_feeds"}},
                "--symbol-feeds: the chart's own symbol takes its facts from the symbol info");
        for (const auto& fact : symbol.facts) {
            std::string value;
            if (const auto* number = std::get_if<double>(&fact.value)) {
                value = report_number(*number);
            } else {
                value = std::get<std::string>(fact.value);
            }
            reject_embedded_null(fact.field, "symbol fact");
            reject_embedded_null(value, "symbol fact value");
            if (strategy_set_symbol_facts_(strategy, symbol.symbol.c_str(), fact.field.c_str(),
                                           value.c_str()) != 0)
                refused("the " + fact.field + " of " + symbol.symbol);
        }
        for (const auto& feed : symbol.feeds) {
            const auto name = own(symbol) ? "the chart's own feed at " + feed.timeframe
                                          : "the feed " + symbol.symbol + "@" + feed.timeframe;
            if (feed.bars.size() != feed.close_ms.size() ||
                feed.bars.size() > static_cast<std::size_t>(INT32_MAX))
                refused(name + " (invalid bar/close count)");
            reject_embedded_null(feed.timeframe, "symbol timeframe");
            const auto count = static_cast<std::int32_t>(feed.bars.size());
            // The setter for the chart's own bars takes no closing times.
            const int status = own(symbol)
                ? strategy_set_native_security_feed_(strategy, feed.timeframe.c_str(),
                                                     feed.bars.data(), count)
                : strategy_set_symbol_feed_(strategy, symbol.symbol.c_str(),
                                            feed.timeframe.c_str(), feed.bars.data(),
                                            feed.close_ms.data(), count);
            if (status != 0)
                refused(name);
        }
    }
}

std::string StrategyPlugin::last_error(pf_strategy_t strategy) const {
    if (strategy == nullptr) {
        throw TypedHpoError<std::invalid_argument>(
            "hpo_invariant", {}, "cannot read the error from a null strategy handle");
    }
    const char* const error = strategy_get_last_error_(strategy);
    return error != nullptr ? std::string(error) : std::string();
}

void StrategyPlugin::free_report(pf_report_t* report) const noexcept {
    if (report_free_ != nullptr) {
        report_free_(report);
    }
}

std::optional<std::string> StrategyPlugin::last_error_code(pf_strategy_t strategy) const {
    if (!strategy_get_last_error_code_)
        return std::nullopt;
    const auto* code = strategy_get_last_error_code_(strategy);
    return code ? std::optional<std::string>(code) : std::nullopt;
}

std::optional<std::string> StrategyPlugin::last_error_args(pf_strategy_t strategy) const {
    if (!strategy_get_last_error_args_)
        return std::nullopt;
    const auto* args = strategy_get_last_error_args_(strategy);
    return args ? std::optional<std::string>(args) : std::nullopt;
}

std::optional<std::int32_t> StrategyPlugin::last_run_status(pf_strategy_t strategy) const {
    if (!strategy_last_run_status_)
        return std::nullopt;
    return strategy_last_run_status_(strategy);
}

std::string StrategyPlugin::run_warnings(pf_strategy_t strategy) const {
    detail::RunWarningList list;
    const auto take = [](void* context, const char* text, std::uint64_t size) noexcept {
        try {
            static_cast<detail::RunWarningList*>(context)->add(
                {text, static_cast<std::size_t>(size)});
            return 0;
        } catch (const std::exception&) {
            return 1;
        }
    };
    if (strategy_run_warnings_.write) {
        if (strategy_run_warnings_.write(strategy, take, &list) != 0)
            return detail::kWarningsUnavailable;
    } else if (strategy_run_warnings_.get) {
        if (const char* const text = strategy_run_warnings_.get(strategy))
            list.add(text);
    }
    return list.text();
}

TradeNames StrategyPlugin::trade_names(pf_strategy_t strategy, std::int32_t index) const {
    if (strategy == nullptr) {
        throw TypedHpoError<std::invalid_argument>("hpo_invariant", {},
                                                   "cannot read trades of a null strategy handle");
    }
    const auto name = [strategy, index](StrategyTradeNameFn getter) {
        const char* const text = getter ? getter(strategy, index) : nullptr;
        return std::string(text ? text : "");
    };
    return {name(strategy_closed_trade_names_.entry_id),
            name(strategy_closed_trade_names_.entry_comment),
            name(strategy_closed_trade_names_.exit_id),
            name(strategy_closed_trade_names_.exit_comment)};
}

bool StrategyPlugin::selected_window_available() const noexcept {
    return pf_selected_window_version_ && strategy_set_selected_window_v1_ &&
        strategy_selected_window_counts_v1_ && pf_execution_observer_version_ &&
        strategy_set_execution_observer_v1_ && strategy_execution_observation_v1_;
}

void StrategyPlugin::require_selected_window(
    const std::optional<std::string>& expected_manifest_version) const {
    const std::array<std::pair<bool, const char*>, 6> exports{{
        {pf_selected_window_version_ != nullptr, "pf_selected_window_version"},
        {strategy_set_selected_window_v1_ != nullptr, "strategy_set_selected_window_v1"},
        {strategy_selected_window_counts_v1_ != nullptr, "strategy_selected_window_counts_v1"},
        {pf_execution_observer_version_ != nullptr, "pf_execution_observer_version"},
        {strategy_set_execution_observer_v1_ != nullptr, "strategy_set_execution_observer_v1"},
        {strategy_execution_observation_v1_ != nullptr, "strategy_execution_observation_v1"}}};
    std::string first;
    std::string missing;
    for (const auto& entry : exports) {
        if (!entry.first) {
            if (first.empty())
                first = "missing_" + std::string(entry.second);
            missing += " " + std::string(entry.second);
        }
    }
    if (!missing.empty())
        selected_unavailable(first.c_str(), "missing selected execution exports:" + missing);
    if (pf_selected_window_version_() != 1)
        selected_unavailable("selected_window_version", "selected-window ABI version is not 1");
    if (pf_execution_observer_version_() != 1)
        selected_unavailable("execution_observer_version",
                             "execution-observer ABI version is not 1");
    (void)engine_version(expected_manifest_version);
}

EngineVersion StrategyPlugin::engine_version(
    const std::optional<std::string>& expected_manifest_version) const {
    const std::optional<pf_version_t> numbers =
        pf_version_get_ ? std::optional<pf_version_t>(pf_version_get_()) : std::nullopt;
    const char* const full = pf_version_string_ ? pf_version_string_() : nullptr;
    return validate_selected_engine_version(
        numbers, full ? std::optional<std::string>(full) : std::nullopt,
        expected_manifest_version);
}

void StrategyPlugin::set_selected_window(pf_strategy_t strategy, std::int64_t start_ms,
                                          std::int64_t end_ms) const {
    require_handle(strategy);
    if (!strategy_set_selected_window_v1_)
        require_selected_window();
    const pf_selected_window_config_v1 config{
        sizeof(pf_selected_window_config_v1), 1, start_ms, end_ms};
    check_selected_setter(strategy_set_selected_window_v1_(strategy, &config),
                          "strategy_set_selected_window_v1", "selected_window_contract");
}

void StrategyPlugin::clear_selected_window(pf_strategy_t strategy) const {
    require_handle(strategy);
    if (!strategy_set_selected_window_v1_)
        require_selected_window();
    check_selected_setter(strategy_set_selected_window_v1_(strategy, nullptr),
                          "strategy_set_selected_window_v1(clear)", "selected_window_contract");
}

pf_selected_window_counts_v1 StrategyPlugin::selected_window_counts(pf_strategy_t strategy) const {
    require_handle(strategy);
    if (!strategy_selected_window_counts_v1_)
        require_selected_window();
    pf_selected_window_counts_v1 counts{};
    counts.struct_size = sizeof(counts);
    counts.version = 1;
    const int status = strategy_selected_window_counts_v1_(strategy, &counts);
    if (status != 0 || counts.struct_size != sizeof(counts) || counts.version != 1)
        throw TypedHpoError<>("hpo_invariant", {},
                              "selected counts refused or changed header: " +
                                  std::to_string(status));
    return counts;
}

void StrategyPlugin::set_execution_observer(pf_strategy_t strategy,
                                            const pf_execution_observer_v1* observer) const {
    require_handle(strategy);
    if (!strategy_set_execution_observer_v1_)
        require_selected_window();
    check_selected_setter(strategy_set_execution_observer_v1_(strategy, observer),
                          "strategy_set_execution_observer_v1", "execution_observer_contract");
}

pf_execution_observation_v1 StrategyPlugin::execution_observation(pf_strategy_t strategy) const {
    require_handle(strategy);
    if (!strategy_execution_observation_v1_)
        require_selected_window();
    pf_execution_observation_v1 observation{};
    observation.struct_size = sizeof(observation);
    observation.version = 1;
    const int status = strategy_execution_observation_v1_(strategy, &observation);
    if (status != 0 || observation.struct_size != sizeof(observation) || observation.version != 1)
        throw TypedHpoError<>("hpo_invariant", {},
                              "execution observation refused or changed header: " +
                                  std::to_string(status));
    return observation;
}

std::optional<std::string> StrategyPlugin::effective_settings(pf_strategy_t strategy) const {
    require_handle(strategy);
    if (!strategy_get_effective_settings_)
        return std::nullopt;
    constexpr std::size_t limit = 16 * 1024 * 1024;
    std::size_t required = 0;
    std::array<char, 4096> error{};
    if (strategy_get_effective_settings_(strategy, nullptr, 0, &required, error.data(),
                                         error.size()) != PF_SETTINGS_BUFFER_TOO_SMALL ||
        required == 0 || required > limit)
        return std::nullopt;
    std::vector<char> buffer(required);
    if (strategy_get_effective_settings_(strategy, buffer.data(), buffer.size(), &required,
                                         error.data(), error.size()) != PF_SETTINGS_OK ||
        required == 0 || required > buffer.size() || buffer[required - 1] != '\0')
        return std::nullopt;
    const std::string text(buffer.data(), required - 1);
    try {
        const auto receipt = detail::parse_json(text, limit);
        if (receipt.kind != detail::Json::Kind::Object)
            return std::nullopt;
        const auto* version = receipt.find("version");
        if (!version || version->kind != detail::Json::Kind::Number || version->real() != 1)
            return std::nullopt;
    } catch (const HpoError&) {
        return std::nullopt;
    }
    return text;
}

void StrategyPlugin::close() noexcept {
#if defined(__unix__) || defined(__APPLE__)
    if (library_handle_ != nullptr) {
        ::dlclose(library_handle_);
        library_handle_ = nullptr;
    }
#endif
}

}  // namespace hpo
}  // namespace pineforge
