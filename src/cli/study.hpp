#pragma once

#include <pineforge/hpo/dataset.hpp>
#include <pineforge/hpo/objective.hpp>
#include <pineforge/hpo/pruner.hpp>
#include <pineforge/hpo/sampler.hpp>
#include <pineforge/hpo/search_space.hpp>
#include <pineforge/hpo/strategy_plugin.hpp>
#include <pineforge/hpo/trial_executor.hpp>

#include "candidate_list.hpp"
#include "continuation.hpp"
#include "engine_warnings.hpp"
#include "sobol_continuation.hpp"
#include "symbol_bindings.hpp"

#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pineforge::hpo::detail {
struct ResultDocument;
}

namespace pineforge::hpo::cli {

enum class Direction { kMaximize, kMinimize };
enum class RowSpace : std::uint8_t { kFull, kHash, kNone };

// Reserved integration seam for a verified public engine contract. No implementation is
// supplied here: the current adapter cannot bind or attest primary ticker and quote currency.
// Public bound admission must require this contract and apply it on every fresh handle.
class PrimaryChartIdentityContract {
public:
    virtual ~PrimaryChartIdentityContract() = default;
    virtual void require_supported(
        const StrategyPlugin&, const detail::ChartSymbolFacts&) const = 0;
    virtual void bind_and_verify(const StrategyPlugin&, pf_strategy_t,
                                 const detail::ChartSymbolFacts&) const = 0;
};

// Internal callers supply admitted settings, never argv or a StudySpec field. Selection only
// maps the complete candidate's categorical value to its declared ordinal and catalogue ID.
// It consumes no sampler state and does not establish the primary-chart contract above.
class ContextSelector final {
public:
    using ConfigurationForContext =
        std::function<BacktestConfiguration(const detail::BoundTrialContext&)>;

    ContextSelector(std::shared_ptr<const detail::AdmittedDataCatalogue> catalogue,
                    SearchSpace space, std::string input_title,
                    const ConfigurationForContext& configuration);

    detail::DataContextId resolve(const Candidate& candidate) const;
    const detail::AdmittedDataCatalogue& catalogue() const noexcept { return *catalogue_; }
    const BacktestConfiguration& configuration(detail::DataContextId id) const;

private:
    std::shared_ptr<const detail::AdmittedDataCatalogue> catalogue_;
    SearchSpace space_;
    std::string input_title_;
    std::vector<ParameterValue> choices_;
    std::vector<detail::DataContextId> ordinal_contexts_;
    std::vector<BacktestConfiguration> configurations_;
};

#ifdef PINEFORGE_HPO_PROOF_CURVES
class ProofCurveWriter;
#endif

// Single-TU rule: every translation unit that sees Options must include this header with the
// same PINEFORGE_HPO_PROOF_CURVES setting.
struct Options {
    std::filesystem::path strategy;
    std::filesystem::path ohlcv;
    std::filesystem::path ohlcv_bin;
    BinaryVerification verify_bin = BinaryVerification::Full;
    std::filesystem::path output;
    bool overwrite = false;
    std::filesystem::path trials_file;
    std::filesystem::path warm_start;
    std::shared_ptr<const detail::WarmHistory> warm_history;
    bool warm_feeds_differ = false;
    std::filesystem::path candidates;
    std::shared_ptr<const detail::CandidateList> candidate_list;
    std::shared_ptr<const std::string> space_json;
    std::string space_hash;
    bool tpe_warm_restored = false;
    std::string tpe_sampler_state;
    std::string numeric_build_identity;
    std::string parent_numeric_build_identity;
    std::string trials_out = "all";
    RowSpace row_space = RowSpace::kFull;
    // Inclusive byte bound: omitted/zero uses min(UINT64_MAX, 2*B); nullopt is unlimited.
    // B counts UTF-8 bytes of the complete descriptor already constructed and serialized.
    // The automatic bound never refuses that descriptor; only an operator-set positive bound can.
    // This check does not protect allocations used to construct or serialize the descriptor.
    std::optional<std::uint64_t> max_recorded_space_bytes = 0;
    std::uint64_t best_k = 10;
    std::filesystem::path syminfo;
    std::filesystem::path session_calendar;
    std::filesystem::path symbol_feeds_path;
    std::filesystem::path symbol_feeds_spec;
    std::shared_ptr<const SymbolFeeds> symbol_feeds;
    // The chart symbol's own finer bars; the record below names them beside the symbol feeds.
    std::filesystem::path aux_security_path;
    detail::AuxSecurityFeed aux_security_feed;
    std::optional<detail::Json> symbol_feeds_record;
    // Supplied only by internal callers; no public parser constructs a selector.
    std::shared_ptr<const ContextSelector> context_selector = nullptr;
    std::string objective;
    std::vector<std::string> constraints;
    std::vector<std::string> recorded_metrics;
    std::vector<Dimension> dimensions;
    std::map<std::string, std::vector<ParameterValue>> categorical_choices;
    std::vector<std::string> categorical_order;
    ParameterValues fixed_inputs;
    ParameterValues strategy_overrides;
    std::string sampler = "grid";
    CandidatePolicy candidate_policy = CandidatePolicy::SamplerDefault;
    std::string artifact_key;
    // Which builds of the strategy have made the trials, for the result (strategy_builds.hpp).
    detail::Json strategies;
    detail::Json script_identity;
    detail::Json scoring_identity;
    OwnWarnings own_warnings;
    // What an older version made of these inputs, for a user who goes on with its trials.
    std::string unlike_older_trials;
    std::string input_timeframe;
    std::string script_timeframe;
    std::string chart_timezone;
    std::optional<std::int64_t> trade_start_ms;
    std::optional<TimeWindow> window;
    // Only for diagnostics and unit recognition; saved studies use milliseconds.
    std::string trade_start_iso, window_start_iso, window_end_iso;
    std::uint64_t seed = 0;
    std::uint64_t max_trials = 0;
    // Presence of --max-trials, kept apart from the zero that means "not given" elsewhere.
    bool max_trials_given = false;
    // Sobol sampler: the scramble spelling, the run's descriptor (identity, columns, numeric
    // identity), the part's first index (the parent's next ID, 0 when fresh) and whether the
    // admitted parent holds exactly the IDs 0..first_index-1.
    std::string sobol_scramble = "digital_shift";
    bool sobol_scramble_given = false;
    std::shared_ptr<const detail::SobolDescriptor> sobol_descriptor;
    std::uint64_t sobol_first_index = 0;
    bool sobol_parent_exact = true;
    detail::Json sobol_builds = detail::array_json();
    bool sobol_build_changed = false;
    // Return-statistics series named by an objective, constraint or recorded metric.
    bool return_stats_bar = false;
    bool return_stats_monthly = false;
    std::uint32_t pbo_blocks = 0;
#ifdef PINEFORGE_HPO_PROOF_CURVES
    std::filesystem::path proof_curves;
    std::shared_ptr<ProofCurveWriter> proof_curve_writer;
#endif
    std::uint64_t no_improvement_trials = 0;
    bool fail_fast = false;
    unsigned workers = 1;
    // PINEFORGE_MEMORY_LIMIT_BYTES, for the stores of each run. Without it the runs share what
    // is free when not all of them can have the engine's usual sizes.
    std::optional<std::uint64_t> memory_limit;
    // Whether runs may go into processes of their own. The command says so; a caller that looks
    // into its own process for what its runs have done keeps them there.
    bool processes = false;
    // Open files that such a process closes first, such as the lock on a folder: it is free then as
    // soon as this program has ended.
    std::vector<int> only_here;
    bool seccomp = false;
    int progress_fd = -1;
    // Members that open every row on the progress stream, each followed by a comma and a space;
    // the trials file keeps the plain rows. Set by a command that runs several studies.
    std::string progress_fields;
    double max_wall_seconds = 0.0;
    double wall_grace_seconds = 30.0;
    double trial_timeout_seconds = 0.0;
    std::uint64_t batch_size = 0;
    unsigned batch_lag = 0;
    // execution.schedule, forwarded as --schedule. "batches" is the default and keeps the bytes of
    // 0.12.0; "rolling" refills a free worker slot at once. The *_given flags record that a flag
    // was present, so --schedule rolling can refuse an explicit --batch-size or --batch-lag even
    // when its value is the default (presence, not value).
    std::string schedule = "batches";
    bool batch_size_given = false;
    bool batch_lag_given = false;
    std::filesystem::path scheduler_stats;
    // A study that keeps its own folder (docs/study-folder.md). Without the folder nothing below
    // has a meaning.
    std::filesystem::path study_dir;
    std::filesystem::path walk_directory;
    std::filesystem::path walk_planner;
    std::vector<std::string> walk_modes;
    double study_commit_seconds = 60.0;
    bool keep_replaced = false;
    bool no_join = false;
    bool accept_new_strategy = false;
    // The first trial that this part of the study runs.
    std::uint64_t first_trial_id = 0;
    PrunerKind pruner = PrunerKind::None;
    std::string pruner_name = "none";
    std::vector<double> pruner_rungs{0.25, 0.5};
    unsigned pruner_eta = 2;
    std::optional<bool> bar_magnifier;
    int magnifier_samples = 4;
    pf_magnifier_distribution_t magnifier_distribution = PF_MAGNIFIER_ENDPOINTS;
    Direction direction = Direction::kMaximize;
    EvaluationPolicy evaluation_policy;
    TpeSamplerConfig tpe_config;
};

// Admission is performed once. No sampler, archive, worker pool or spool lives here. The pruner
// is the admitted initial history (including warm-start rungs), copied into each study.
// Ordinary calls retain the admitted output defaults. Explicit StudyOutputs replace those
// trial/proof destinations and never borrow the admitted proof writer.
struct PreparedStudy {
    Options options;
    SearchSpace space;
    std::optional<std::uint64_t> finite_cardinality;
    Pruner pruner;
    MetricExpression objective;
    std::vector<MetricExpression> constraints;
    std::vector<MetricExpression> recorded_metrics;
    std::shared_ptr<const StrategyPlugin> plugin;
    std::shared_ptr<const Dataset> dataset;
    BacktestConfiguration configuration;
    std::shared_ptr<const ContextSelector> context_selector = nullptr;
    // One for all studies that are made of this one, such as the searches of a walk-forward.
    std::shared_ptr<WarningsOnScreen> warnings = std::make_shared<WarningsOnScreen>();
    // The words of the script for which its runs can't share a process, see time_zone_runs.hpp;
    // empty if they can.
    std::string zone_words = {};

    void verify_unchanged() const {
        if (context_selector)
            context_selector->catalogue().verify_unchanged();
        else
            dataset->verify_unchanged();
    }
};

using StudyClock = std::chrono::steady_clock;

struct StudyStatistics {
    double worker_seconds = 0.0;
    double busy_seconds = 0.0;
    double proposal_seconds = 0.0;
    double barrier_seconds = 0.0;
    double progress_serialization_seconds = 0.0;
    double progress_write_seconds = 0.0;
    std::uint64_t progress_bytes = 0;
    StudyClock::time_point render_started;
};

// Publication is synchronous while the study owns its sealed spool. A callback must consume
// the borrowed ResultDocument before returning and may not retain it. The result below contains
// only owned data. Cancellation, input verification and process termination are outer concerns;
// the ordinary CLI supplies its existing signal latch, owner guard and timeout exit handlers.
struct StudyCallbacks {
    // May be queried by workers and the progress writer; the supplied callable must be thread-safe.
    std::function<bool()> cancelled;
    std::function<void()> before_publish;
    std::function<void(const detail::ResultDocument&, const StudyStatistics&)> publish;
    std::function<void(const detail::ResultDocument&)> timeout_publish;
    // Both timeout handlers must terminate the outer run and must not return.
    std::function<void(std::exception_ptr)> timeout_exit;
    std::function<void(const std::exception&)> timeout_failure;
};

struct StudyResult {
    std::optional<Candidate> best_candidate;
    std::optional<double> best_value;
    // The rest of the best trial's row; without a best trial the ID is empty.
    std::optional<std::uint64_t> best_trial_id;
    double best_net_profit = 0.0;
    int best_total_trades = 0;
    std::map<std::string, double> best_metrics;
    std::uint64_t trials_completed = 0;
    // Those of them that ended because memory or disk space ran out.
    std::uint64_t trials_out_of_room = 0;
    EngineWarnings engine_warnings;
    // cancelled, deadline, no_improvement or trial_failed; empty after the whole budget or space.
    std::string stop_reason;
    std::optional<std::uint64_t> failed_trial_id;
    std::exception_ptr progress_failure;
    int exit_code = 2;
};

// Internal per-invocation destinations, not CLI flags. Empty paths disable the corresponding
// output, including an inherited default. Nonempty paths must be fresh, distinct files: explicit
// studies never clobber an existing destination or an admitted input. Publication of the borrowed
// result document remains the caller's synchronous responsibility.
struct StudyOutputs {
    std::filesystem::path trials_file;
#ifdef PINEFORGE_HPO_PROOF_CURVES
    std::filesystem::path proof_curves;
#endif
};

PreparedStudy prepare(Options options);

// Puts the build of the strategy into the study's options, behind those of its older trials, for
// the result. Tells the user if the older trials come from other versions.
void name_strategies(PreparedStudy& prepared);

// Each invocation owns and destroys its sampler, pruner history, archive, spool, progress writer
// and workers, plus any explicit trial/proof output resources through publication. The
// dataset/plugin in prepare are reused; a view may also retain another admitted Dataset with the
// same execution configuration. No process-global latch is read or reset here.
StudyResult run_study(const PreparedStudy& prepared, DatasetView view,
                      const StudyCallbacks& callbacks = {},
                      StudyClock::time_point started = StudyClock::now(),
                      std::optional<StudyOutputs> outputs = std::nullopt);

// Internal bound entry point. The selector must already be prepared; the public run path
// continues to use the single-view overload above.
StudyResult run_study(const PreparedStudy& prepared, const StudyCallbacks& callbacks,
                      StudyClock::time_point started = StudyClock::now(),
                      std::optional<StudyOutputs> outputs = std::nullopt);

}  // namespace pineforge::hpo::cli
