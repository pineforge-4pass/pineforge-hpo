#include <pineforge/hpo/dataset.hpp>
#include <pineforge/hpo/error.hpp>
#include <pineforge/hpo/objective.hpp>
#include <pineforge/hpo/pruner.hpp>
#include <pineforge/hpo/return_stats.hpp>
#include <pineforge/hpo/return_stats_identity.hpp>
#include <pineforge/hpo/sampler.hpp>
#include <pineforge/hpo/search_space.hpp>
#include <pineforge/hpo/sobol_identity.hpp>
#include <pineforge/hpo/strategy_plugin.hpp>
#include <pineforge/hpo/trial_executor.hpp>
#include <pineforge/hpo/types.hpp>

#include "../core/ordinal_set.hpp"
#include "batch_executor.hpp"
#include "candidate_list.hpp"
#include "continuation.hpp"
#include "early_stop.hpp"
#include "editor_text.hpp"
#include "failure_json.hpp"
#include "json.hpp"
#include "moment.hpp"
#include "output_kind.hpp"
#include "run_room.hpp"
#include "runner_seccomp.hpp"
#include "say.hpp"
#include "search_summary.hpp"
#include "sobol_continuation.hpp"
#include "stop_notice.hpp"
#include "symbol_feeds.hpp"
#include "trial_spool.hpp"
#include "trial_turns.hpp"
#include "worker_processes.hpp"
#include "study.hpp"
#include "command.hpp"
#include "walk_forward.hpp"
#include "study_command.hpp"
#include "study_run.hpp"
#include "time_zone_runs.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

namespace pfh = pineforge::hpo;

// Both headers are included here on purpose: the contract bound into the identity at build time
// and the reducer's own constant must agree, and neither header may define the other's names.
static_assert(pfh::return_stats_contract() == pfh::kReturnStatsContract,
              "the return-statistics identity is bound to a different contract than the reducer");

#ifndef PINEFORGE_HPO_VERSION
#define PINEFORGE_HPO_VERSION "unknown"
#endif

namespace pineforge::hpo::cli {

// Explicit study destinations are created once without truncation, including when a path is
// replaced between preflight and open. Ordinary CLI streams keep their existing open contract.
class StudyOutputFile final {
public:
    explicit StudyOutputFile(const std::filesystem::path& path)
        : descriptor_(::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666)) {
        if (descriptor_ < 0)
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_output_io_failed", {}, "cannot create study output: " + path.string());
    }

    ~StudyOutputFile() { ::close(descriptor_); }
    StudyOutputFile(const StudyOutputFile&) = delete;
    StudyOutputFile& operator=(const StudyOutputFile&) = delete;

    void write(const std::string& line) {
        std::size_t written = 0;
        while (written < line.size()) {
            const auto count = ::write(descriptor_, line.data() + written, line.size() - written);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                throw pfh::TypedHpoError<std::runtime_error>(
                    "hpo_output_io_failed", {}, "failed writing study output");
            written += static_cast<std::size_t>(count);
        }
    }

private:
    int descriptor_;
};

#ifdef PINEFORGE_HPO_PROOF_CURVES
// Owns only the proof artifact. Each call receives the original full-window snapshot while
// evaluate_candidate still holds it; no execution or reduction is performed by this writer.
class ProofCurveWriter {
public:
    explicit ProofCurveWriter(const std::filesystem::path& path, bool exclusive = false) {
        if (exclusive) {
            study_output_ = std::make_unique<StudyOutputFile>(path);
        } else {
            output_.open(path, std::ios::binary | std::ios::trunc);
            if (!output_)
                throw std::runtime_error("cannot open proof curves file: " + path.string());
        }
    }

    void write(std::uint64_t trial_id, const std::vector<pf_equity_point_t>& curve) {
        if (curve.empty())
            throw std::runtime_error("completed proof trial has no original equity curve");
        std::ostringstream line;
        line << "{\"trial_id\":" << trial_id << ",\"curve\":[";
        for (std::size_t index = 0; index < curve.size(); ++index) {
            if (index != 0)
                line << ',';
            const auto& point = curve[index];
            std::uint64_t bits = 0;
            static_assert(sizeof(bits) == sizeof(point.equity), "binary64 equity required");
            static_assert(std::numeric_limits<double>::is_iec559 &&
                          std::numeric_limits<double>::digits == 53,
                          "IEEE 754 binary64 equity required");
            std::memcpy(&bits, &point.equity, sizeof(bits));
            line << '[' << std::dec << point.time_ms << ",\"" << std::hex
                 << std::setfill('0') << std::setw(16) << bits << "\"]";
        }
        line << "]}\n";
        std::lock_guard<std::mutex> lock(mutex_);
        if (study_output_) {
            study_output_->write(line.str());
        } else {
            output_ << line.str();
            output_.flush();
            if (!output_)
                throw std::runtime_error("cannot write original proof equity curve");
        }
    }

private:
    std::ofstream output_;
    std::unique_ptr<StudyOutputFile> study_output_;
    std::mutex mutex_;
};
#endif

struct TrialContextIdentity {
    pfh::detail::DataContextId id;
    std::string symbol;
    std::string dataset_id;
    std::string values_sha256;
    std::string data_context_sha256;
};

struct TrialRecord {
    RowSpace row_space = RowSpace::kFull;
    std::shared_ptr<const std::string> space_json;
    std::string space_hash;
    bool tpe_enabled = false;
    std::optional<std::uint64_t> tpe_history_switch;
    std::uint64_t trial_id = 0;
    pfh::Candidate candidate;
    std::optional<TrialContextIdentity> data_context;
    std::string status = "pending";
    std::string error;
    pfh::detail::FailureDetails failure;
    // The trial ended because memory or disk space ran out.
    bool out_of_room = false;
    // So it did when the system killed the process of its run.
    bool killed = false;
    bool feasible = false;
    std::optional<double> objective;
    std::vector<std::optional<double>> constraint_values;
    int total_trades = 0;
    // For the closing notice only. The row still lists just the requested metrics.
    int closed_trades = study::kMissingCount;
    double net_profit = std::numeric_limits<double>::quiet_NaN();
    std::int64_t input_bars_processed = 0;
    std::int64_t script_bars_processed = 0;
    std::int64_t magnifier_sample_ticks_total = 0;
    std::int32_t input_tf_seconds = 0;
    std::int32_t script_tf_seconds = 0;
    std::int32_t script_tf_ratio = 0;
    bool needs_aggregation = false;
    bool aggregation_known = true;  // Only an imported trial can lack the flag.
    std::map<std::string, double> metrics;
    std::vector<std::optional<double>> rung_scores;
    std::int64_t bars_processed_total = 0;
    std::int64_t script_bars_processed_total = 0;
    std::int64_t magnifier_ticks_total = 0;
    std::optional<double> pruning_cut;
    bool pruning_enabled = false;
    // Moment vectors are constructed only for a requested completed full window.
    std::optional<pfh::ReturnBlockMoments> return_blocks;
    std::shared_ptr<const pfh::ReturnBlockLayout> return_block_layout;
    // What the engine warns of in the trial's last run. The study counts it; no row has it.
    std::string warnings;
};

static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<int>::is_always_lock_free);
std::atomic<int> signal_cancelled{0};
std::atomic<bool> result_publication_started{false};

extern "C" void pfh_request_stop(int number) {
    int none = 0;
    signal_cancelled.compare_exchange_strong(none, number, std::memory_order_relaxed);
}

[[noreturn]] void usage_error(const std::string& message) {
    throw pfh::TypedHpoError<std::invalid_argument>(
        "hpo_cli_usage", {}, message + "\nRun `pineforge-hpo-native --help` for usage.");
}

std::string require_value(int argc, char** argv, int& index, const std::string& option) {
    if (index + 1 >= argc)
        usage_error(option + " requires a value");
    return argv[++index];
}

std::int64_t parse_i64(const std::string& text, const std::string& where,
                       const std::string& hint = {}) {
    std::size_t consumed = 0;
    try {
        const auto value = std::stoll(text, &consumed);
        if (consumed != text.size())
            throw pfh::TypedHpoError<std::invalid_argument>("hpo_cli_usage", {},
                                                            "trailing characters");
        return value;
    } catch (const std::exception&) {
        usage_error(where + " requires an integer, got `" + text + "`" + hint);
    }
}

std::int64_t parse_moment(const std::string& text, const std::string& option, std::string& iso) {
    if (const auto ms = iso_moment_ms(text)) {
        iso = text;
        return *ms;
    }
    iso.clear();
    return parse_i64(text, option, ". Give the date and time in UTC, for example 2024-01-12T09:30Z.");
}

std::string moment_as_given(const std::optional<std::int64_t>& value, const std::string& iso) {
    return iso.empty() && value ? std::to_string(*value) : iso;
}

std::uint64_t parse_u64(const std::string& text, const std::string& where) {
    if (!text.empty() && text.front() == '-') {
        usage_error(where + " requires a non-negative integer, got `" + text + "`");
    }
    std::size_t consumed = 0;
    try {
        const auto value = std::stoull(text, &consumed);
        if (consumed != text.size())
            throw pfh::TypedHpoError<std::invalid_argument>("hpo_cli_usage", {},
                                                            "trailing characters");
        return value;
    } catch (const std::exception&) {
        usage_error(where + " requires a non-negative integer, got `" + text + "`");
    }
}

std::uint32_t parse_pbo_blocks(const std::string& text) {
    const auto invalid = [] {
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "study"}},
            "--pbo-blocks requires an even integer from 2 to 4294967294");
    };
    if (text.empty())
        invalid();
    std::uint32_t value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9')
            invalid();
        const auto digit = static_cast<std::uint32_t>(ch - '0');
        if (value > (std::numeric_limits<std::uint32_t>::max() - digit) / 10)
            invalid();
        value = value * 10 + digit;
    }
    if (value < 2 || value % 2 != 0)
        invalid();
    return value;
}

double parse_double(const std::string& text, const std::string& where) {
    std::size_t consumed = 0;
    try {
        const double value = std::stod(text, &consumed);
        if (consumed != text.size() || !std::isfinite(value)) {
            throw pfh::TypedHpoError<std::invalid_argument>("hpo_cli_usage", {},
                                                            "invalid finite number");
        }
        return value;
    } catch (const std::exception&) {
        usage_error(where + " requires a finite number, got `" + text + "`");
    }
}

bool parse_bool(const std::string& text, const std::string& where) {
    if (text == "true" || text == "1")
        return true;
    if (text == "false" || text == "0")
        return false;
    usage_error(where + " requires true/false, got `" + text + "`");
}

pf_magnifier_distribution_t parse_distribution(const std::string& text) {
    if (text == "uniform")
        return PF_MAGNIFIER_UNIFORM;
    if (text == "cosine")
        return PF_MAGNIFIER_COSINE;
    if (text == "triangle")
        return PF_MAGNIFIER_TRIANGLE;
    if (text == "endpoints")
        return PF_MAGNIFIER_ENDPOINTS;
    if (text == "front_loaded")
        return PF_MAGNIFIER_FRONT_LOADED;
    if (text == "back_loaded")
        return PF_MAGNIFIER_BACK_LOADED;
    usage_error("unknown magnifier distribution `" + text + "`");
}

pfh::CandidatePolicy parse_candidate_policy(const std::string& text) {
    if (text == "sampler_default")
        return pfh::CandidatePolicy::SamplerDefault;
    if (text == "without_replacement")
        return pfh::CandidatePolicy::WithoutReplacement;
    if (text == "exhaustive")
        return pfh::CandidatePolicy::Exhaustive;
    usage_error("--candidate-policy must be sampler_default, without_replacement, or exhaustive");
}

void print_help() {
    std::cout << "pineforge-hpo-native — native PineForge HPO runner\n\n"
              << "Usage:\n"
              << "  pineforge-hpo-native run --strategy FILE (--ohlcv FILE | --ohlcv-bin FILE) "
                 "--objective EXPR [options]\n"
              << "  pineforge-hpo-native walk-forward --output-dir DIR --wf-train LENGTH "
                 "--wf-test LENGTH [options]\n"
              << "  pineforge-hpo-native space-info --spec FILE [--warm-start FILE] "
              << "[--symbol-feeds FILE]\n"
              << "  pineforge-hpo-native warm-encode --spec FILE --input FILE "
                 "--output FILE [--overwrite] [--block-trials N] [--symbol-feeds FILE]\n"
              << "  pineforge-hpo-native study info DIR\n"
              << "  pineforge-hpo-native study plan DIR --trials N [--max-wall-seconds S] "
                 "[--study-commit-seconds S]\n"
              << "  pineforge-hpo-native study check DIR [--needed]\n"
              << "  pineforge-hpo-native study join DIR [--keep-replaced]\n"
              << "  pineforge-hpo-native study export DIR [--from ID] [--to ID] "
                 "[--output FILE [--overwrite]]\n\n"
              << "Warm history options:\n"
              << "  --warm-start FILE           binary v2 blocks or v0.5 JSON/JSONL\n"
              << "  --warm-details              space-info: counts and next trial ID\n"
              << "  --warm-digest               space-info: compute warm object SHA-256\n"
              << "  --block-trials N            warm-encode: maximum rows per block\n\n"
              << "A study that keeps its own folder:\n"
              << "  --study-dir DIR             add --max-trials N trials to the study in DIR;\n"
              << "                              without one there a new study begins\n"
              << "  --study-commit-seconds S    time between two commits; default: 60\n"
              << "  --keep-replaced             leave files in DIR that others have replaced\n"
              << "  --no-join                   put off joining small files\n"
              << "  --accept-new-strategy       go on with another build of the strategy\n\n"
              << "Search-space options (repeatable):\n"
              << "  --int-dim NAME LOW HIGH STEP\n"
              << "  --log-int-dim NAME LOW HIGH\n"
              << "  --real-dim NAME LOW HIGH STEP|continuous\n"
              << "  --log-real-dim NAME LOW HIGH\n"
              << "  --bool-dim NAME\n"
              << "  --categorical-choice NAME VALUE          string choice\n"
              << "  --categorical-int-choice NAME VALUE      integer choice\n"
              << "  --categorical-real-choice NAME VALUE     real choice\n"
              << "  --categorical-bool-choice NAME VALUE     boolean choice\n"
              << "  --fixed-input NAME VALUE\n"
              << "  --symbol-feeds FILE        fixed bars of other symbols and the chart's own bars\n"
              << "                              of higher timeframes: feed index (loaded once)\n"
              << "  --strategy-override NAME VALUE\n\n"
              << "Study options:\n"
              << "  --sampler grid|random|tpe|dlib_global|candidates|sobol  default: grid\n"
              << "  --sobol-scramble digital_shift|none  sobol: 64-bit digital shift keyed by\n"
              << "                              --seed (default) or the unscrambled sequence\n"
              << "  --candidates FILE           candidates: ordered JSONL of complete parameter\n"
              << "                              vectors, validated whole before any trial;\n"
              << "                              --max-trials absent or exactly the line count\n"
              << "  --candidate-policy sampler_default|without_replacement|exhaustive\n"
              << "  --max-trials N              0: grid exhaustive; adaptive deadline only\n"
              << "  --no-improvement-trials N   ordered patience; 0 disables (default)\n"
              << "  --fail-fast                 end the study at its first failed trial; exits 3\n"
              << "  --seed N                    sampler seed; dlib max 2147483647\n"
              << "  --workers N                 execution threads\n"
              << "  --seccomp                   Linux process/exec denylist before plugin load;\n"
              << "                              opt-in, default: off; outer jail still required\n"
              << "  --schedule batches|rolling  proposal schedule; rolling refills a free\n"
              << "                              worker slot at once (default: batches)\n"
              << "  --batch-size N              proposals per batch; default: workers\n"
              << "  --batch-lag 0|1             fixed feedback lag; default: 0\n"
              << "  --scheduler-stats FILE      timing sidecar; add --overwrite for a different file kind\n"
              << "  --trials-out all|best-k|none final trial retention; default: all\n"
              << "  --row-space full|hash|none  row space metadata; default: full\n"
              << "  --max-recorded-space-bytes N|unlimited  emitted space JSON byte limit;\n"
              << "                              default/0: automatic min(UINT64_MAX, 2*B), where\n"
              << "                              B is the full pre-trial descriptor's UTF-8 bytes;\n"
              << "                              positive N: hard cap; unlimited: bypass byte cap\n"
              << "  --pbo-blocks S              full-window bar-return blocks; even S >= 2\n"
#ifdef PINEFORGE_HPO_PROOF_CURVES
              << "  --proof-curves FILE         original full-window equity bits (proof only)\n"
#endif
              << "  --best-k N                  retained feasible winners; default: 10\n"
              << "  --trials-file FILE          terminal-trial NDJSON; add --overwrite for a different file kind\n"
              << "  --pruner none|median|halving default: none\n"
              << "  --pruner-rungs F,F          increasing prefixes; default: 0.25,0.5\n"
              << "  --pruner-eta N              elimination factor >= 2; default: 2\n"
              << "  --direction maximize|minimize\n"
              << "  --constraint EXPR           comparison expression; repeatable\n"
              << "  --division-by-zero reject|ieee\n"
              << "  --non-finite reject|allow\n\n"
              << "  --record-metric PATH        additional report metric; repeatable\n"
              << "                              returns.{bar,monthly}.{count,skipped,"
                 "periods_per_year,\n"
              << "                              mean,std,sharpe_per_period,skew,kurt_raw,status}\n"
              << "                              are return statistics, computed only when named\n"
              << "  --max-wall-seconds S        positive study wall limit; stop new trials at S\n"
              << "  --wall-grace-seconds G      non-negative drain grace; default: 30 (0 allowed)\n"
              << "                              unfinished trials at S+G time out and exit 3\n"
              << "  --trial-timeout-seconds T   positive per-trial limit; exits 3 on timeout\n\n"
              << "TPE options:\n"
              << "  --tpe-startup-trials N      random observations before model fitting\n"
              << "  --tpe-ei-candidates N       candidates scored by log l(x)/g(x)\n"
              << "  --tpe-max-threads N        fit/score workers; 0: min(8, available CPUs)\n"
              << "  --tpe-history-switch N     completed observations before bounded TPE"
                 " (default unset: never switch; JSON null)\n"
              << "                              with --study-dir default: 1000; never: no switch\n"
              << "  --tpe-scale-ei-candidates N acquisition draws after the history switch\n"
              << "  --tpe-bad-reservoir-size N  older non-elite reservoir (default 448)\n"
              << "  --tpe-gamma-fraction X      good-observation fraction in (0, 1]\n"
              << "  --tpe-gamma-cap N           maximum good observations\n"
              << "  --tpe-prior-weight X        positive Parzen prior weight\n"
              << "  --tpe-constant-liar BOOL    place outstanding trials in g(x)\n\n"
              << "Backtest options:\n"
              << "  --ohlcv FILE                CSV chart bars\n"
              << "  --ohlcv-bin FILE            read-only mapped pf_bar_t/v1 chart + .json sidecar\n"
              << "  --verify-bin full|sidecar    binary digest verification (default: full)\n"
              << "  --syminfo FILE              flat or wrapped instrument JSON\n"
              << "  --session-calendar FILE     engine session calendar JSON\n"
              << "  --input-tf TF --script-tf TF --chart-timezone TZ\n"
              << "  --trade-start-ms MS         allow orders from this time onward\n"
              << "  --window-start-ms MS --window-end-ms MS\n"
              << "                              earlier bars only warm the script up. Give both\n"
              << "                              bounds without --trade-start-ms. The end is the first\n"
              << "                              moment that no longer belongs to the window.\n"
              << "  All three accept UTC dates (1900-2099): YYYY-MM-DD or YYYYMMDD at midnight,\n"
              << "  YYYY-MM-DDThh:mm[:ss][Z] or YYYYMMDDhhmmss. Unix milliseconds in the chart\n"
              << "  come first for numbers. Seconds, microseconds and nanoseconds also work.\n"
              << "  For June in UTC use --window-start-ms 20240601 --window-end-ms 20240701.\n"
              << "  Bars count by opening time. If July's first session opens the evening\n"
              << "  before, start at its opening, for example 2024-06-30T22:00 UTC.\n"
              << "  --aux-security-feed FILE    the chart symbol's finer CSV bars for"
                 " request.security\n"
              << "  --aux-security-input-tf TF  timeframe of these bars; both or neither\n"
              << "  --bar-magnifier true|false  default: use_bar_magnifier of the script\n"
              << "  --magnifier-samples N\n"
              << "  --magnifier-distribution "
                 "uniform|cosine|triangle|endpoints|front_loaded|back_loaded\n\n"
              << walk_forward_help()
              << "Output options:\n"
              << "  --output FILE               result JSON; add --overwrite for a different file kind\n"
              << "  --overwrite                 replace unrelated files, never protected inputs\n"
              << "  --progress-fd N             terminal trial JSONL; drain while running\n"
              << "  --artifact-key KEY          provenance label included in output\n\n"
              << "SIGTERM/SIGINT stop new trials (stop_reason cancelled); "
                 "completed trials remain.\n"
              << "Study wall cap: stop_reason deadline. "
                 "Trial cap: status/stop_reason trial_timeout.\n"
              << "Wall grace expiry records every unfinished trial as trial_timeout.\n"
              << "PINEFORGE_MEMORY_LIMIT_BYTES limits what the stores of each run hold in memory;\n"
              << "without it the runs share what is free when they could need more.\n"
              << "Stop reasons: trial_budget_reached, search_space_exhausted, sampler_stopped,\n"
              << "              no_improvement, trial_failed, cancelled, deadline, trial_timeout.\n"
              << "Exit codes: 0 best feasible trial; 1 initialization/I/O error;\n"
              << "            2 no feasible trial; 3 trial timeout or wall grace expiry\n"
              << "            (no worker join), a failed trial with --fail-fast, or trials that\n"
              << "            ended because memory or disk space ran out;\n"
              << "            4 warm-start incompatible, or DIR holds another study;\n"
              << "            5 space exhausted.\n";
}

void add_categorical_choice(Options& options, std::string name, pfh::ParameterValue value) {
    if (options.categorical_choices.find(name) == options.categorical_choices.end()) {
        options.categorical_order.push_back(name);
    }
    options.categorical_choices[std::move(name)].push_back(std::move(value));
}

// The options of a study that keeps its own folder. False if this is none of them.
bool parse_study_option(Options& out, const std::string& option, int argc, char** argv, int& i) {
    if (option == "--study-dir") {
        out.study_dir = require_value(argc, argv, i, option);
        if (out.study_dir.empty())
            usage_error("--study-dir takes a folder");
    } else if (option == "--study-commit-seconds") {
        out.study_commit_seconds = parse_double(require_value(argc, argv, i, option), option);
        if (out.study_commit_seconds < 0.0)
            usage_error("--study-commit-seconds must not be negative");
    } else if (option == "--keep-replaced") {
        out.keep_replaced = true;
    } else if (option == "--no-join") {
        out.no_join = true;
    } else if (option == "--accept-new-strategy") {
        out.accept_new_strategy = true;
    } else {
        return false;
    }
    return true;
}

// Puts the two bounds of a study's window together.
void take_window(Options& options, const std::optional<std::int64_t>& start_ms,
                 const std::optional<std::int64_t>& end_ms) {
    if (!start_ms && !end_ms)
        return;
    const auto start = "--window-start-ms " + moment_as_given(start_ms, options.window_start_iso);
    const auto end = "--window-end-ms " + moment_as_given(end_ms, options.window_end_iso);
    if (!end_ms)
        usage_error(start + " needs --window-end-ms as well");
    if (!start_ms)
        usage_error(end + " needs --window-start-ms as well");
    if (options.trade_start_ms)
        usage_error("--trade-start-ms " + moment_as_given(options.trade_start_ms, options.trade_start_iso) +
                    " can't be combined with " + start + ": a window has its own start of trading");
    options.window = pfh::TimeWindow{*start_ms, *end_ms};
}

// `companion` is one of those options besides the folder itself, if one was given.
void check_study_options(Options& options, const std::string& companion,
                         bool history_switch_given) {
    if (options.study_dir.empty()) {
        if (!companion.empty())
            usage_error(companion + " requires --study-dir");
        return;
    }
    if (options.sampler == "dlib_global")
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "sampler"}},
            "dlib_global can't be used with --study-dir: the library gives no way to take its "
            "model out and put it back");
    // Without a switch the state of TPE grows with every trial.
    if (options.sampler == "tpe" && !history_switch_given)
        options.tpe_config.history_switch = 1000;
}

Options parse_options(int argc, char** argv) {
    if (argc == 1 || std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h") {
        print_help();
        std::exit(0);
    }
    if (std::string(argv[1]) != "run")
        usage_error("expected `run` subcommand");

    Options out;
    bool ohlcv_given = false;
    bool ohlcv_bin_given = false;
    bool verify_bin_given = false;
    bool history_switch_given = false;
    std::string study_companion;
    std::optional<std::int64_t> window_start_ms;
    std::optional<std::int64_t> window_end_ms;
    for (int i = 2; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--strategy") {
            out.strategy = require_value(argc, argv, i, option);
        } else if (option == "--seccomp") {
            out.seccomp = true;
        } else if (option == "--ohlcv") {
            out.ohlcv = require_value(argc, argv, i, option);
            ohlcv_given = true;
        } else if (option == "--ohlcv-bin") {
            out.ohlcv_bin = require_value(argc, argv, i, option);
            ohlcv_bin_given = true;
        } else if (option == "--verify-bin") {
            const auto mode = require_value(argc, argv, i, option);
            verify_bin_given = true;
            if (mode == "full")
                out.verify_bin = pfh::BinaryVerification::Full;
            else if (mode == "sidecar")
                out.verify_bin = pfh::BinaryVerification::Sidecar;
            else
                usage_error("--verify-bin must be full or sidecar");
        } else if (option == "--output") {
            out.output = require_value(argc, argv, i, option);
        } else if (option == "--overwrite") {
            out.overwrite = true;
        } else if (option == "--artifact-key") {
            out.artifact_key = require_value(argc, argv, i, option);
        } else if (option == "--syminfo") {
            out.syminfo = require_value(argc, argv, i, option);
        } else if (option == "--session-calendar") {
            out.session_calendar = require_value(argc, argv, i, option);
        } else if (option == "--symbol-feeds") {
            out.symbol_feeds_path = require_value(argc, argv, i, option);
        } else if (option == "--symbol-feeds-spec") {
            out.symbol_feeds_spec = require_value(argc, argv, i, option);
        } else if (option == "--progress-fd") {
            const auto descriptor = parse_i64(require_value(argc, argv, i, option), option);
            if (descriptor < 0 || descriptor > std::numeric_limits<int>::max())
                usage_error("--progress-fd requires a non-negative file descriptor");
            out.progress_fd = static_cast<int>(descriptor);
            const int flags = ::fcntl(out.progress_fd, F_GETFL);
            if (flags < 0 || (flags & O_ACCMODE) == O_RDONLY)
                usage_error("--progress-fd must be an open writable descriptor");
        } else if (option == "--max-wall-seconds" || option == "--trial-timeout-seconds") {
            const double seconds = parse_double(require_value(argc, argv, i, option), option);
            if (seconds <= 0.0)
                usage_error(option + " requires a positive number");
            if (option == "--max-wall-seconds")
                out.max_wall_seconds = seconds;
            else
                out.trial_timeout_seconds = seconds;
        } else if (option == "--wall-grace-seconds") {
            const double seconds = parse_double(require_value(argc, argv, i, option), option);
            if (seconds < 0.0)
                usage_error(option + " requires a non-negative number");
            out.wall_grace_seconds = seconds;
        } else if (option == "--record-metric") {
            out.recorded_metrics.push_back(require_value(argc, argv, i, option));
        } else if (option == "--objective") {
            out.objective = require_value(argc, argv, i, option);
        } else if (option == "--constraint") {
            out.constraints.push_back(require_value(argc, argv, i, option));
        } else if (option == "--sampler") {
            out.sampler = require_value(argc, argv, i, option);
            if (out.sampler != "grid" && out.sampler != "random" && out.sampler != "tpe" &&
                out.sampler != "dlib_global" && out.sampler != "candidates" &&
                out.sampler != "sobol") {
                usage_error(
                    "--sampler must be grid, random, tpe, dlib_global, candidates, or sobol");
            }
        } else if (option == "--sobol-scramble") {
            out.sobol_scramble = require_value(argc, argv, i, option);
            out.sobol_scramble_given = true;
        } else if (option == "--candidates") {
            out.candidates = require_value(argc, argv, i, option);
        } else if (option == "--candidate-policy") {
            out.candidate_policy = parse_candidate_policy(require_value(argc, argv, i, option));
        } else if (option == "--max-trials") {
            out.max_trials = parse_u64(require_value(argc, argv, i, option), option);
            out.max_trials_given = true;
        } else if (option == "--no-improvement-trials") {
            const auto value = require_value(argc, argv, i, option);
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                usage_error(option + " requires an unsigned 64-bit integer");
            out.no_improvement_trials = parse_u64(value, option);
        } else if (option == "--fail-fast") {
            out.fail_fast = true;
        } else if (option == "--trials-out") {
            out.trials_out = require_value(argc, argv, i, option);
            if (out.trials_out != "all" && out.trials_out != "best-k" && out.trials_out != "none")
                usage_error("--trials-out must be all, best-k, or none");
        } else if (option == "--row-space") {
            const auto mode = require_value(argc, argv, i, option);
            if (mode == "full")
                out.row_space = RowSpace::kFull;
            else if (mode == "hash")
                out.row_space = RowSpace::kHash;
            else if (mode == "none")
                out.row_space = RowSpace::kNone;
            else
                usage_error("--row-space must be full, hash, or none");
        } else if (option == "--max-recorded-space-bytes") {
            const auto value = require_value(argc, argv, i, option);
            if (value == "unlimited") {
                out.max_recorded_space_bytes.reset();
            } else {
                if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                    usage_error(option +
                                " requires 0 (automatic), a positive uint64, or unlimited");
                out.max_recorded_space_bytes = parse_u64(value, option);
            }
        } else if (option == "--pbo-blocks") {
            out.pbo_blocks = parse_pbo_blocks(i + 1 < argc ? argv[++i] : "");
#ifdef PINEFORGE_HPO_PROOF_CURVES
        } else if (option == "--proof-curves") {
            out.proof_curves = require_value(argc, argv, i, option);
#endif
        } else if (option == "--best-k") {
            out.best_k = parse_u64(require_value(argc, argv, i, option), option);
            if (out.best_k == 0 || out.best_k > 1'000'000)
                usage_error("--best-k must be between 1 and 1000000");
        } else if (option == "--trials-file") {
            out.trials_file = require_value(argc, argv, i, option);
        } else if (option == "--seed") {
            out.seed = parse_u64(require_value(argc, argv, i, option), option);
        } else if (option == "--workers") {
            const auto value = parse_u64(require_value(argc, argv, i, option), option);
            if (value == 0 || value > std::numeric_limits<unsigned>::max()) {
                usage_error("--workers must be between 1 and the platform unsigned maximum");
            }
            out.workers = static_cast<unsigned>(value);
        } else if (option == "--warm-start") {
            out.warm_start = require_value(argc, argv, i, option);
        } else if (option == "--schedule") {
            const auto value = require_value(argc, argv, i, option);
            if (value != "batches" && value != "rolling")
                usage_error("--schedule must be batches or rolling");
            out.schedule = value;
        } else if (option == "--batch-size") {
            out.batch_size = parse_u64(require_value(argc, argv, i, option), option);
            if (out.batch_size == 0 || out.batch_size > 1'000'000)
                usage_error("--batch-size must be between 1 and 1000000");
            out.batch_size_given = true;
        } else if (option == "--batch-lag") {
            const auto value = parse_u64(require_value(argc, argv, i, option), option);
            if (value > 1)
                usage_error("--batch-lag must be 0 or 1");
            out.batch_lag = static_cast<unsigned>(value);
            out.batch_lag_given = true;
        } else if (option == "--scheduler-stats") {
            out.scheduler_stats = require_value(argc, argv, i, option);
        } else if (option == "--pruner") {
            out.pruner_name = require_value(argc, argv, i, option);
            if (out.pruner_name == "none")
                out.pruner = pfh::PrunerKind::None;
            else if (out.pruner_name == "median")
                out.pruner = pfh::PrunerKind::Median;
            else if (out.pruner_name == "halving")
                out.pruner = pfh::PrunerKind::Halving;
            else
                usage_error("--pruner must be none, median, or halving");
        } else if (option == "--pruner-rungs") {
            const auto value = require_value(argc, argv, i, option);
            std::istringstream source(value);
            std::string fraction;
            out.pruner_rungs.clear();
            while (std::getline(source, fraction, ','))
                out.pruner_rungs.push_back(parse_double(fraction, option));
            if (out.pruner_rungs.empty() || value.back() == ',')
                usage_error("--pruner-rungs requires comma-separated fractions");
        } else if (option == "--pruner-eta") {
            const auto value = parse_u64(require_value(argc, argv, i, option), option);
            if (value < 2 || value > std::numeric_limits<unsigned>::max())
                usage_error("--pruner-eta must be at least 2 and fit unsigned");
            out.pruner_eta = static_cast<unsigned>(value);
        } else if (option == "--direction") {
            const auto value = require_value(argc, argv, i, option);
            if (value == "maximize")
                out.direction = Direction::kMaximize;
            else if (value == "minimize")
                out.direction = Direction::kMinimize;
            else
                usage_error("--direction must be maximize or minimize");
        } else if (option == "--tpe-startup-trials") {
            out.tpe_config.startup_trials = parse_u64(require_value(argc, argv, i, option), option);
        } else if (option == "--tpe-ei-candidates") {
            out.tpe_config.ei_candidates = parse_u64(require_value(argc, argv, i, option), option);
        } else if (option == "--tpe-max-threads") {
            const auto count = parse_u64(require_value(argc, argv, i, option), option);
            if (count > 1024)
                usage_error("--tpe-max-threads must be between 0 and 1024");
            out.tpe_config.max_threads = static_cast<std::uint32_t>(count);
        } else if (option == "--tpe-history-switch") {
            const auto value = require_value(argc, argv, i, option);
            out.tpe_config.history_switch.reset();
            if (value != "never")
                out.tpe_config.history_switch = parse_u64(value, option);
            history_switch_given = true;
        } else if (option == "--tpe-scale-ei-candidates") {
            out.tpe_config.scale_ei_candidates =
                parse_u64(require_value(argc, argv, i, option), option);
        } else if (option == "--tpe-bad-reservoir-size") {
            out.tpe_config.bad_reservoir_size =
                parse_u64(require_value(argc, argv, i, option), option);
        } else if (option == "--tpe-gamma-fraction") {
            out.tpe_config.gamma_fraction =
                parse_double(require_value(argc, argv, i, option), option);
        } else if (option == "--tpe-gamma-cap") {
            out.tpe_config.gamma_cap = parse_u64(require_value(argc, argv, i, option), option);
        } else if (option == "--tpe-prior-weight") {
            out.tpe_config.prior_weight =
                parse_double(require_value(argc, argv, i, option), option);
        } else if (option == "--tpe-constant-liar") {
            out.tpe_config.constant_liar = parse_bool(require_value(argc, argv, i, option), option);
        } else if (option == "--input-tf") {
            out.input_timeframe = require_value(argc, argv, i, option);
        } else if (option == "--script-tf") {
            out.script_timeframe = require_value(argc, argv, i, option);
        } else if (option == "--chart-timezone") {
            out.chart_timezone = require_value(argc, argv, i, option);
        } else if (option == "--trade-start-ms") {
            out.trade_start_ms = parse_moment(require_value(argc, argv, i, option), option,
                                              out.trade_start_iso);
        } else if (option == "--window-start-ms") {
            window_start_ms = parse_moment(require_value(argc, argv, i, option), option,
                                           out.window_start_iso);
        } else if (option == "--window-end-ms") {
            window_end_ms = parse_moment(require_value(argc, argv, i, option), option,
                                         out.window_end_iso);
        } else if (option == "--aux-security-feed") {
            out.aux_security_path = require_value(argc, argv, i, option);
        } else if (option == "--aux-security-input-tf") {
            out.aux_security_feed.input_tf = require_value(argc, argv, i, option);
        } else if (option == "--bar-magnifier") {
            out.bar_magnifier = parse_bool(require_value(argc, argv, i, option), option);
        } else if (option == "--magnifier-samples") {
            const auto value = parse_i64(require_value(argc, argv, i, option), option);
            if (value <= 0 || value > std::numeric_limits<int>::max()) {
                usage_error("--magnifier-samples must be a positive int");
            }
            out.magnifier_samples = static_cast<int>(value);
        } else if (option == "--magnifier-distribution") {
            out.magnifier_distribution = parse_distribution(require_value(argc, argv, i, option));
        } else if (option == "--division-by-zero") {
            const auto value = require_value(argc, argv, i, option);
            if (value == "reject") {
                out.evaluation_policy.division_by_zero = pfh::DivisionByZeroPolicy::Reject;
            } else if (value == "ieee") {
                out.evaluation_policy.division_by_zero = pfh::DivisionByZeroPolicy::Ieee754;
            } else {
                usage_error("--division-by-zero must be reject or ieee");
            }
        } else if (option == "--non-finite") {
            const auto value = require_value(argc, argv, i, option);
            const auto policy =
                value == "allow" ? pfh::NonFinitePolicy::Allow : pfh::NonFinitePolicy::Reject;
            if (value != "allow" && value != "reject") {
                usage_error("--non-finite must be reject or allow");
            }
            out.evaluation_policy.non_finite_metric = policy;
            out.evaluation_policy.non_finite_result = policy;
        } else if (option == "--fixed-input") {
            const auto name = require_value(argc, argv, i, option);
            const auto value = require_value(argc, argv, i, option);
            if (!out.fixed_inputs.emplace(name, value).second) {
                usage_error("duplicate fixed input `" + name + "`");
            }
        } else if (option == "--strategy-override") {
            const auto name = require_value(argc, argv, i, option);
            const auto value = require_value(argc, argv, i, option);
            if (!out.strategy_overrides.emplace(name, value).second) {
                usage_error("duplicate strategy override `" + name + "`");
            }
        } else if (option == "--int-dim") {
            const auto name = require_value(argc, argv, i, option);
            const auto low = parse_i64(require_value(argc, argv, i, option), option);
            const auto high = parse_i64(require_value(argc, argv, i, option), option);
            const auto step = parse_i64(require_value(argc, argv, i, option), option);
            out.dimensions.emplace_back(pfh::IntegerDimension(name, low, high, step));
        } else if (option == "--log-int-dim") {
            const auto name = require_value(argc, argv, i, option);
            const auto low = parse_i64(require_value(argc, argv, i, option), option);
            const auto high = parse_i64(require_value(argc, argv, i, option), option);
            out.dimensions.emplace_back(pfh::IntegerDimension(name, low, high, 1, true));
        } else if (option == "--real-dim") {
            const auto name = require_value(argc, argv, i, option);
            const auto low = parse_double(require_value(argc, argv, i, option), option);
            const auto high = parse_double(require_value(argc, argv, i, option), option);
            const auto step_text = require_value(argc, argv, i, option);
            if (step_text == "continuous") {
                out.dimensions.emplace_back(pfh::RealDimension(name, low, high));
            } else {
                out.dimensions.emplace_back(
                    pfh::RealDimension(name, low, high, parse_double(step_text, option)));
            }
        } else if (option == "--log-real-dim") {
            const auto name = require_value(argc, argv, i, option);
            const auto low = parse_double(require_value(argc, argv, i, option), option);
            const auto high = parse_double(require_value(argc, argv, i, option), option);
            out.dimensions.emplace_back(pfh::RealDimension(name, low, high, std::nullopt, true));
        } else if (option == "--bool-dim") {
            out.dimensions.emplace_back(
                pfh::BooleanDimension(require_value(argc, argv, i, option)));
        } else if (option == "--categorical-choice") {
            const auto name = require_value(argc, argv, i, option);
            const auto value = require_value(argc, argv, i, option);
            add_categorical_choice(out, name, value);
        } else if (option == "--categorical-int-choice") {
            const auto name = require_value(argc, argv, i, option);
            const auto value = parse_i64(require_value(argc, argv, i, option), option);
            add_categorical_choice(out, name, value);
        } else if (option == "--categorical-real-choice") {
            const auto name = require_value(argc, argv, i, option);
            const auto value = parse_double(require_value(argc, argv, i, option), option);
            add_categorical_choice(out, name, value);
        } else if (option == "--categorical-bool-choice") {
            const auto name = require_value(argc, argv, i, option);
            const auto value = parse_bool(require_value(argc, argv, i, option), option);
            add_categorical_choice(out, name, value);
        } else if (parse_study_option(out, option, argc, argv, i)) {
            if (option != "--study-dir")
                study_companion = option;
        } else {
            usage_error("unknown option `" + option + "`");
        }
    }

    if (out.strategy.empty())
        usage_error("--strategy is required");
    if (ohlcv_given && ohlcv_bin_given)
        usage_error("--ohlcv and --ohlcv-bin are mutually exclusive");
    if (out.ohlcv.empty() && out.ohlcv_bin.empty())
        usage_error("one of --ohlcv or --ohlcv-bin is required");
    if (verify_bin_given && !ohlcv_bin_given)
        usage_error("--verify-bin requires --ohlcv-bin");
    if (out.aux_security_path.empty() != out.aux_security_feed.input_tf.empty())
        usage_error("--aux-security-feed and --aux-security-input-tf must be set together");
    std::set<std::string> told;
    for (auto* timeframe :
         {&out.input_timeframe, &out.script_timeframe, &out.aux_security_feed.input_tf}) {
        const auto plain = pfh::detail::plain_timeframe(*timeframe);
        if (plain != *timeframe && told.insert(*timeframe).second)
            pfh::cli::say("Took the timeframe " + *timeframe + " as " + plain +
                          (timeframe->back() == 'm' ? ", in minutes; a month is an M" : "") +
                          ". For a single backtest, engine 2.0.2 and older ones need " + plain + ".");
        *timeframe = plain;
    }
    take_window(out, window_start_ms, window_end_ms);
    if (out.objective.empty())
        usage_error("--objective is required");
    pfh::detail::require_candidate_list_settings(
        out.sampler == "candidates", !out.candidates.empty(), out.candidate_policy, out.pruner,
        out.no_improvement_trials, !out.warm_start.empty());
    if (out.sobol_scramble_given && out.sampler != "sobol")
        usage_error("--sobol-scramble requires --sampler sobol");
    if (out.sampler == "sobol" && !pfh::detail::sobol_scramble_from_name(out.sobol_scramble))
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "sampler"}},
            "--sobol-scramble must be digital_shift or none");
    if ((out.sampler == "random" || out.sampler == "tpe" || out.sampler == "dlib_global" ||
         out.sampler == "sobol") &&
        out.max_trials == 0 && out.max_wall_seconds == 0.0) {
        usage_error(out.sampler + " sampling requires --max-trials or --max-wall-seconds");
    }
    if (out.candidate_policy != pfh::CandidatePolicy::SamplerDefault && out.sampler != "tpe" &&
        out.sampler != "grid") {
        usage_error("finite candidate policies are supported only by tpe and grid samplers");
    }
    // In a folder a part ends with the last point if nobody asks for fewer trials.
    if (out.candidate_policy != pfh::CandidatePolicy::SamplerDefault && out.max_trials == 0 &&
        out.study_dir.empty()) {
        usage_error("finite candidate policies require --max-trials > 0");
    }
    check_study_options(out, study_companion, history_switch_given);
    if (out.sampler == "dlib_global" &&
        out.seed > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
        usage_error("dlib_global requires --seed in [0, 2147483647]");
    }
    if (out.tpe_config.startup_trials == 0)
        usage_error("--tpe-startup-trials must be greater than zero");
    if (out.tpe_config.ei_candidates == 0 || out.tpe_config.ei_candidates > 1'000'000)
        usage_error("--tpe-ei-candidates must be between 1 and 1000000");
    if (out.tpe_config.scale_ei_candidates == 0 ||
        out.tpe_config.scale_ei_candidates > 1'000'000)
        usage_error("--tpe-scale-ei-candidates must be between 1 and 1000000");
    if (out.tpe_config.history_switch && *out.tpe_config.history_switch == 0)
        usage_error("--tpe-history-switch must be positive");
    if (out.tpe_config.bad_reservoir_size > 65536)
        usage_error("--tpe-bad-reservoir-size must be between 0 and 65536");
    if (!(out.tpe_config.gamma_fraction > 0.0 && out.tpe_config.gamma_fraction <= 1.0))
        usage_error("--tpe-gamma-fraction must be in (0, 1]");
    if (out.tpe_config.gamma_cap == 0)
        usage_error("--tpe-gamma-cap must be greater than zero");
    if (!(out.tpe_config.prior_weight > 0.0))
        usage_error("--tpe-prior-weight must be greater than zero");
    for (const auto& name : out.categorical_order) {
        out.dimensions.emplace_back(
            pfh::CategoricalDimension(name, out.categorical_choices.at(name)));
    }
    constexpr auto limit_name = "PINEFORGE_MEMORY_LIMIT_BYTES";
    if (const char* limit = std::getenv(limit_name); limit && *limit)
        out.memory_limit = parse_u64(limit, limit_name);
    return out;
}

std::string json_escape(const std::string& value) {
    std::ostringstream out;
    for (const unsigned char ch : value) {
        switch (ch) {
        case '"':
            out << "\\\"";
            break;
        case '\\':
            out << "\\\\";
            break;
        case '\b':
            out << "\\b";
            break;
        case '\f':
            out << "\\f";
            break;
        case '\n':
            out << "\\n";
            break;
        case '\r':
            out << "\\r";
            break;
        case '\t':
            out << "\\t";
            break;
        default:
            if (ch < 0x20) {
                out << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                    << static_cast<int>(ch) << std::dec << std::setfill(' ');
            } else {
                out << static_cast<char>(ch);
            }
        }
    }
    return out.str();
}

std::string json_number(double value) {
    if (!std::isfinite(value))
        return "null";
    std::ostringstream out;
    out << std::setprecision(17) << value;
    return out.str();
}

void render_integer_array(std::ostream& out, const std::vector<std::int64_t>& values) {
    out << '[';
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index)
            out << ", ";
        out << values[index];
    }
    out << ']';
}

void render_real_array(std::ostream& out, const std::vector<double>& values) {
    out << '[';
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index)
            out << ", ";
        out << json_number(values[index]);
    }
    out << ']';
}

std::string parameter_json(const pfh::ParameterValue& value) {
    return std::visit(
        [](const auto& item) -> std::string {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, std::string>) {
                return "\"" + json_escape(item) + "\"";
            } else if constexpr (std::is_same_v<T, bool>) {
                return item ? "true" : "false";
            } else if constexpr (std::is_same_v<T, double>) {
                return json_number(item);
            } else {
                return std::to_string(item);
            }
        },
        value);
}

std::shared_ptr<const pfh::PriceTickTable> parse_variable_tick_size(const pfh::detail::Json* raw) {
    if (!raw || raw->kind == pfh::detail::Json::Kind::Null)
        return nullptr;
    const auto invalid = [](const std::string& why) {
        return pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "study"}}, "syminfo.variable_tick_size " + why);
    };
    if (raw->kind != pfh::detail::Json::Kind::String)
        throw invalid("must be a string of numbers");

    // Python str.split() includes the ASCII separators 0x1c..0x1f and Unicode whitespace.
    const auto text = pfh::detail::symbol_numeric_unicode(raw->value, false);
    constexpr auto whitespace = " \t\n\r\v\f\x1c\x1d\x1e\x1f";
    std::vector<std::string_view> tokens;
    for (auto start = text.find_first_not_of(whitespace); start != std::string::npos;) {
        const auto end = text.find_first_of(whitespace, start);
        tokens.push_back(std::string_view(text).substr(start, end - start));
        start = text.find_first_not_of(whitespace, end);
    }
    if (tokens.size() < 3 || tokens.size() % 2 == 0)
        throw invalid("must hold an odd count of at least 3 numbers, got " +
                      std::to_string(tokens.size()));

    std::vector<double> thresholds, ticks;
    thresholds.reserve(tokens.size() / 2);
    ticks.reserve(tokens.size() / 2 + 1);
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        const auto token = tokens[i];
        const auto point = token.find('.');
        if (token.find_first_not_of("0123456789.") != std::string_view::npos ||
            (point != std::string_view::npos &&
             (point + 1 == token.size() || token.find('.', point + 1) != std::string_view::npos)))
            throw invalid("number " + std::to_string(i + 1) + " is not a plain decimal number");
        // Each token ends at whitespace or the string terminator. ERANGE alone is not
        // a refusal: a decimal that rounds to a positive subnormal is a valid tick or edge.
        const double value = std::strtod(token.data(), nullptr);
        if (!std::isfinite(value))
            throw invalid("number " + std::to_string(i + 1) + " is out of range");
        (i % 2 ? thresholds : ticks).push_back(value);
    }
    return std::make_shared<const pfh::PriceTickTable>(std::move(thresholds), std::move(ticks));
}

// `syminfo.currency_rates`, as the engine's own report reads it: a list of
// {"from": "EUR", "to": "JPY", "times": [unix ms, ...], "rates": [number, ...]} with one rate for
// each time. Absent and null give nothing.
std::vector<pfh::CurrencyRateSeries> parse_currency_rates(const pfh::detail::Json* raw) {
    using Kind = pfh::detail::Json::Kind;
    std::vector<pfh::CurrencyRateSeries> result;
    if (!raw || raw->kind == Kind::Null)
        return result;
    const auto invalid = [] {
        return pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "study"}},
            "syminfo.currency_rates must be a list of pairs, each {\"from\": \"EUR\", \"to\": "
            "\"JPY\", \"times\": [unix ms, ...], \"rates\": [number, ...]} with one rate for each "
            "time");
    };
    const auto code = [&](const pfh::detail::Json& pair, const char* side) {
        const auto* value = pair.find(side);
        if (!value || value->kind != Kind::String || value->value.find('\0') != std::string::npos)
            throw invalid();
        return value->value;
    };
    const auto list = [&](const pfh::detail::Json& pair, const char* name) -> const auto& {
        const auto* value = pair.find(name);
        if (!value || value->kind != Kind::Array)
            throw invalid();
        return value->items;
    };
    if (raw->kind != Kind::Array)
        throw invalid();
    for (const auto& row : raw->items) {
        if (row.kind != Kind::Object)
            throw invalid();
        pfh::CurrencyRateSeries pair{code(row, "from"), code(row, "to"), {}, {}};
        const auto& times = list(row, "times");
        const auto& rates = list(row, "rates");
        if (times.size() != rates.size())
            throw invalid();
        for (const auto& time : times) {
            std::int64_t ms = 0;
            const char* end = time.value.data() + time.value.size();
            const auto [stop, error] = std::from_chars(time.value.data(), end, ms);
            // A fraction or an exponent stops the reading before the end.
            if (time.kind != Kind::Number || error != std::errc{} || stop != end)
                throw invalid();
            pair.times.push_back(ms);
        }
        for (const auto& rate : rates) {
            try {
                pair.rates.push_back(rate.real());
            } catch (const std::exception&) {
                throw invalid();
            }
        }
        result.push_back(std::move(pair));
    }
    return result;
}

// The engine's session calendar file (schema `pineforge-symbol-calendar/v1`): a non-empty
// `sessions` list of [open_ms, close_ms] pairs in epoch milliseconds, one per trading day, each
// closing after it opens and opening no earlier than the previous day closes. Its other
// members, such as `symbol` and `source`, are not read.
std::vector<std::pair<std::int64_t, std::int64_t>> read_session_calendar(
    const std::filesystem::path& file) {
    constexpr std::size_t limit = 16 * 1024 * 1024;
    std::ifstream input(file, std::ios::binary);
    if (!input)
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_input_file_invalid", {}, "cannot open session calendar: " + file.string());
    std::string content;
    char buffer[4096];
    while (input.read(buffer, sizeof(buffer)) || input.gcount() != 0) {
        content.append(buffer, static_cast<std::size_t>(input.gcount()));
        if (content.size() > limit)
            throw pfh::TypedHpoError<std::invalid_argument>("hpo_input_file_invalid", {},
                                                            "session calendar exceeds 16 MiB");
    }
    if (input.bad())
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_input_file_invalid", {}, "cannot read session calendar: " + file.string());
    const auto document = pfh::detail::parse_editor_json(content, limit);
    const auto invalid = [&](const std::string& why) {
        return pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "study"}},
            "session calendar " + file.string() + " " + why);
    };
    using Kind = pfh::detail::Json::Kind;
    const auto* schema = document.kind == Kind::Object ? document.find("schema") : nullptr;
    if (!schema || schema->kind != Kind::String ||
        schema->value != "pineforge-symbol-calendar/v1")
        throw invalid("must have schema pineforge-symbol-calendar/v1");
    const auto* sessions = document.find("sessions");
    if (!sessions || sessions->kind != Kind::Array || sessions->items.empty())
        throw invalid("must list its sessions as [open_ms, close_ms] pairs");
    std::vector<std::pair<std::int64_t, std::int64_t>> calendar;
    for (std::size_t index = 0; index < sessions->items.size(); ++index) {
        const auto& day = sessions->items[index];
        const auto at = "sessions[" + std::to_string(index) + "]";
        std::optional<std::int64_t> open;
        std::optional<std::int64_t> close;
        if (day.kind == Kind::Array && day.items.size() == 2) {
            open = pfh::detail::plain_json_integer(day.items[0]);
            close = pfh::detail::plain_json_integer(day.items[1]);
        }
        if (!open || !close)
            throw invalid(at + " must hold two integers below 2^53");
        if (*close <= *open)
            throw invalid(at + " must close after it opens");
        if (!calendar.empty() && *open < calendar.back().second)
            throw invalid(at + " opens before the previous day closes");
        calendar.emplace_back(*open, *close);
    }
    return calendar;
}

// The ticker in an ID: what stands behind the first colon of its symbol, or the whole symbol
// without one. An ID with data settings holds the symbol as a member, and that member can be such
// settings itself: ={"session":"extended","symbol":"X:ABC"}. Settings that can't be read hold none.
std::string ticker_of(const std::string& id) {
    using Kind = pfh::detail::Json::Kind;
    auto symbol = id;
    if (id.compare(0, 2, "={") == 0) {
        try {
            const auto settings = pfh::detail::parse_json(std::string_view(id).substr(1));
            const auto* held = settings.find("symbol");
            while (held && held->kind == Kind::Object)
                held = held->find("symbol");
            if (held && held->kind == Kind::String && held->value.find('\0') == std::string::npos)
                symbol = held->value;
        } catch (const std::exception&) {
        }
    }
    return symbol.substr(symbol.find(':') + 1);
}

// `ticker_of_id` hears whether the ticker had to be taken out of the ID.
pfh::SymbolInfo read_symbol_info(const std::filesystem::path& file, bool calendar_named = false,
                                 bool* ticker_of_id = nullptr) {
    std::ifstream input(file, std::ios::binary);
    if (!input)
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_input_file_invalid", {}, "cannot open symbol info: " + file.string());
    std::string content;
    char buffer[4096];
    while (input.read(buffer, sizeof(buffer)) || input.gcount() != 0) {
        content.append(buffer, static_cast<std::size_t>(input.gcount()));
        if (content.size() > 1024 * 1024)
            throw pfh::TypedHpoError<std::invalid_argument>("hpo_input_file_invalid", {},
                                                            "symbol info exceeds 1 MiB");
    }
    if (input.bad())
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_input_file_invalid", {}, "cannot read symbol info: " + file.string());
    pfh::detail::JsonMemberOrder member_order;
    const auto document = pfh::detail::parse_editor_json(content, 1024 * 1024, &member_order);
    const auto* wrapped = document.find("syminfo");
    const auto& symbol = wrapped ? *wrapped : document;
    using Kind = pfh::detail::Json::Kind;
    const auto* numbers = symbol.find("syminfo_metadata");
    // Beside --session-calendar the engine's `symbol_calendar_` members would be a second
    // calendar. Without it they are applied like the other numbers.
    if (calendar_named) {
        const std::string family = "symbol_calendar_";
        for (const auto* object : {&symbol, numbers}) {
            if (!object)
                continue;
            for (const auto& member : object->members)
                if (member.first.compare(0, family.size(), family) == 0)
                    throw pfh::TypedHpoError<std::invalid_argument>(
                        "hpo_cli_usage", {},
                        "--session-calendar cannot be combined with --syminfo " + file.string() +
                            ", which already holds symbol_calendar_ keys");
        }
    }
    pfh::SymbolInfo info;
    const auto number = [&](const char* name) -> std::optional<double> {
        const auto* value = symbol.find(name);
        if (!value)
            return std::nullopt;
        const double parsed = value->real();
        if (parsed <= 0.0)
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "backtest"}},
                std::string("syminfo.") + name + " must be positive");
        return parsed;
    };
    const auto bad_fact = [](const std::string& why) {
        return pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "study"}}, "syminfo." + why);
    };
    // The catalog carries `"mincontract": null` when the lot size is unknown: absent, no value.
    // Anything else in the object that is read must be a positive finite JSON number, or the
    // parse fails.
    const auto lot_size = [&](const std::string& name) -> std::optional<double> {
        const auto* value = symbol.find(name);
        if (!value || value->kind == Kind::Null)
            return std::nullopt;
        double parsed = 0.0;
        try {
            parsed = value->real();
        } catch (const std::exception&) {
        }
        if (!(parsed > 0.0))
            throw bad_fact(name + " must be a positive finite number");
        return parsed;
    };
    const auto series_origin = [&]() -> std::optional<std::int64_t> {
        const auto* value = symbol.find("series_origin_ms");
        if (!value || value->kind == pfh::detail::Json::Kind::Null)
            return std::nullopt;
        const auto invalid = [] {
            return pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "study"}},
                "syminfo.series_origin_ms must be a positive integer");
        };
        if (value->kind != pfh::detail::Json::Kind::Number)
            throw invalid();
        double parsed = 0.0;
        try {
            parsed = value->real();
        } catch (const std::exception&) {
            throw invalid();
        }
        if (!std::isfinite(parsed) || parsed < 1.0 || parsed >= 9007199254740992.0 ||
            std::floor(parsed) != parsed)
            throw invalid();
        // Check the decimal spelling too: binary64 rounding can hide a fractional tail.
        const auto exponent_at = value->value.find_first_of("eE");
        auto digits = value->value.substr(0, exponent_at);
        std::int64_t scale = 0;
        if (exponent_at != std::string::npos) {
            try {
                scale = std::stoll(value->value.substr(exponent_at + 1));
            } catch (const std::exception&) {
                throw invalid();
            }
        }
        const auto point = digits.find('.');
        if (point != std::string::npos) {
            scale -= static_cast<std::int64_t>(digits.size() - point - 1);
            digits.erase(point, 1);
        }
        while (scale < 0) {
            if (digits.empty() || digits.back() != '0')
                throw invalid();
            digits.pop_back();
            ++scale;
        }
        return static_cast<std::int64_t>(parsed);
    };
    const auto text = [&](const char* name) -> std::string {
        const auto* value = symbol.find(name);
        if (!value || value->kind == Kind::Null)
            return {};
        auto parsed = value->text();
        if (parsed.find('\0') != std::string::npos)
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "backtest"}},
                std::string("syminfo.") + name + " contains NUL");
        return parsed;
    };
    info.mintick = number("mintick");
    info.pointvalue = number("pointvalue");
    info.qty_step = lot_size("qty_step");
    info.mincontract = lot_size("mincontract");
    info.series_origin_ms = series_origin();
    info.timezone = text("timezone");
    info.session = text("session");
    info.variable_tick_size = parse_variable_tick_size(symbol.find("variable_tick_size"));
    info.currency_rates = parse_currency_rates(symbol.find("currency_rates"));
    // The members below, and their order, are the ones that the engine's own report reads: a trial
    // and the report of its settings trade the same market.
    info.other_fields = pfh::detail::other_fields(
        symbol, member_order,
        {"qty_step", "mincontract", "series_origin_ms", "variable_tick_size", "country",
         "session_kind", "regular_hours", "extended_hours", "tickerid", "pro_name", "mintick",
         "pointvalue", "timezone", "session"});
    const auto add_string = [&](const std::string& name, const std::string& value) {
        if ((name + value).find('\0') != std::string::npos)
            throw bad_fact(name + " contains NUL");
        info.strings.emplace_back(name, value);
    };
    for (const std::string name : {"country", "session_kind", "regular_hours", "extended_hours",
                                   "tickerid", "pro_name"}) {
        const auto* value = symbol.find(name);
        if (!value || value->kind == Kind::Null ||
            (name != "session_kind" && !pfh::detail::syminfo_value_given(value)))
            continue;
        if (value->kind != Kind::String)
            throw bad_fact(name + " must be text");
        if (name == "session_kind" && value->value != "regular" && value->value != "extended")
            throw bad_fact("session_kind must be regular or extended");
        add_string(name, value->value);
    }
    // A record without a ticker names it in its ID, as in the engine's own report.
    const bool names_ticker = std::any_of(
        info.other_fields.begin(), info.other_fields.end(), [](const pfh::SymbolFact& field) {
            return field.field == "ticker" && std::holds_alternative<std::string>(field.value);
        });
    if (const auto* id = symbol.find("tickerid"); id && id->kind == Kind::String && !names_ticker)
        if (const auto ticker = ticker_of(id->value); !ticker.empty()) {
            add_string("ticker", ticker);
            if (ticker_of_id)
                *ticker_of_id = true;
        }
    const auto* runner = symbol.find("_pineforge_runner_syminfo");
    if (runner && runner->kind == Kind::Object) {
        const auto add_member = [&](const std::string& name, const pfh::detail::Json& value) {
            if (value.kind == Kind::Array || value.kind == Kind::Object)
                throw bad_fact("_pineforge_runner_syminfo: " + name + " must be text");
            if (value.kind == Kind::Bool)
                add_string(name, value.value == "true" ? "True" : "False");
            else if (!value.value.empty())
                add_string(name, value.value);
        };
        if (const auto* type = runner->find("type"); pfh::detail::syminfo_value_given(type))
            add_member("type", *type);
        if (const auto* strings = runner->find("strings"); strings && strings->kind == Kind::Object)
            for (const auto* member : member_order)
                if (strings->find(member->first) == &member->second)
                    add_member(member->first, member->second);
    }
    // qty_step and mincontract are read above. A value that is no number is left out.
    if (numbers && numbers->kind == Kind::Object)
        for (const auto* member : member_order) {
            const auto& [key, value] = *member;
            if (numbers->find(key) != &value || key == "qty_step" || key == "mincontract")
                continue;
            if (key.find('\0') != std::string::npos)
                throw bad_fact("syminfo_metadata: a key contains NUL");
            if (const auto parsed = pfh::detail::syminfo_number(value))
                info.metadata.emplace_back(key, *parsed);
        }
    auto dates = pfh::detail::read_session_dates(
        symbol, [&](const std::string& why) { throw bad_fact(why); });
    info.session_corrections = std::move(dates.corrections);
    info.session_holidays = std::move(dates.holidays);
    return info;
}

TrialRecord make_trial_record(const pfh::Candidate& candidate, const Options& options) {
    std::optional<TrialContextIdentity> data_context;
    if (options.context_selector) {
        const auto id = options.context_selector->resolve(candidate);
        const auto& catalogue = options.context_selector->catalogue();
        const auto& context = catalogue.context(id);
        data_context = TrialContextIdentity{
            id, context.identity.symbol, context.identity.id, context.values_sha256,
            catalogue.data_context_sha256()};
    }
    TrialRecord record;
    record.row_space = options.row_space;
    record.space_json = options.space_json;
    record.space_hash = options.space_hash;
    if (options.sampler == "tpe") {
        record.tpe_enabled = true;
        record.tpe_history_switch = options.tpe_config.history_switch;
    }
    record.trial_id = candidate.id;
    record.candidate = candidate;
    record.data_context = std::move(data_context);
    record.constraint_values.resize(options.constraints.size());
    record.pruning_enabled = options.pruner != pfh::PrunerKind::None;
    for (const auto& name : options.recorded_metrics)
        record.metrics.emplace(name, std::numeric_limits<double>::quiet_NaN());
    return record;
}

void reset_pruning_report(TrialRecord& record) {
    if (!record.pruning_enabled)
        return;
    record.feasible = false;
    record.objective.reset();
    record.total_trades = 0;
    record.closed_trades = study::kMissingCount;
    record.net_profit = std::numeric_limits<double>::quiet_NaN();
    record.input_bars_processed = 0;
    record.script_bars_processed = 0;
    record.magnifier_sample_ticks_total = 0;
    record.input_tf_seconds = 0;
    record.script_tf_seconds = 0;
    record.script_tf_ratio = 0;
    record.needs_aggregation = false;
    for (auto& [name, value] : record.metrics)
        value = std::numeric_limits<double>::quiet_NaN();
}

bool completed_trial(const TrialRecord& trial) {
    return trial.status == "ok" || trial.status == "constraint_violation";
}

// The strategy, the objective or a constraint of this trial ended in an error.
bool failed_trial(const TrialRecord& trial) {
    return !completed_trial(trial) && trial.status != "pruned";
}

void validate_trial_return_blocks(const TrialRecord& trial,
                                  const pfh::ReturnBlockLayout& layout) {
    if (!completed_trial(trial) || !trial.return_block_layout ||
        !trial.return_block_layout->usable)
        return;
    const auto& own = *trial.return_block_layout;
    if (own.blocks != layout.blocks || own.intervals != layout.intervals ||
        own.n_b != layout.n_b || own.boundary_time_ms != layout.boundary_time_ms)
        throw pfh::TypedHpoError<std::runtime_error>(
            "hpo_report_invalid", {}, "completed trials disagree on the return-block layout");
    if (!trial.return_blocks)
        throw pfh::TypedHpoError<std::runtime_error>(
            "hpo_report_invalid", {}, "completed trial has no return-block moments");
    const auto& moments = *trial.return_blocks;
    if (moments.status == pfh::ReturnBlocksStatus::Ok &&
        (moments.count != layout.n_b || moments.sum.size() != layout.n_b.size() ||
         moments.m2.size() != layout.n_b.size()))
        throw pfh::TypedHpoError<std::runtime_error>(
            "hpo_report_invalid", {}, "return-block moments do not match the declared layout");
}

std::string render_trial(const TrialRecord& trial) {
    std::ostringstream out;
    if (trial.tpe_enabled)
        out << "{\"tpe_history_switch\": "
            << (trial.tpe_history_switch ? std::to_string(*trial.tpe_history_switch) : "null")
            << ", ";
    else
        out << "{";
    out << "\"trial_id\": " << trial.trial_id << ", \"status\": \""
        << json_escape(trial.status)
        << "\", \"feasible\": " << (trial.feasible ? "true" : "false") << ", \"objective\": ";
    if (trial.objective)
        out << json_number(*trial.objective);
    else
        out << "null";
    const auto count = [&](const char* label, std::int64_t value) {
        out << label;
        if (value == study::kMissingCount)
            out << "null";
        else
            out << value;
    };
    count(", \"total_trades\": ", trial.total_trades);
    out << ", \"net_profit\": " << json_number(trial.net_profit);
    // A binary history has no backtest object. Don't create one for readers comparing bars.
    if (trial.aggregation_known || trial.input_bars_processed != study::kMissingCount ||
        trial.script_bars_processed != study::kMissingCount ||
        trial.input_tf_seconds != study::kMissingCount ||
        trial.script_tf_seconds != study::kMissingCount ||
        trial.script_tf_ratio != study::kMissingCount ||
        trial.magnifier_sample_ticks_total != study::kMissingCount) {
        count(", \"backtest\": {\"input_bars_processed\": ", trial.input_bars_processed);
        count(", \"script_bars_processed\": ", trial.script_bars_processed);
        count(", \"input_tf_seconds\": ", trial.input_tf_seconds);
        count(", \"script_tf_seconds\": ", trial.script_tf_seconds);
        count(", \"script_tf_ratio\": ", trial.script_tf_ratio);
        out << ", \"needs_aggregation\": "
            << (!trial.aggregation_known ? "null" : trial.needs_aggregation ? "true" : "false");
        count(", \"magnifier_sample_ticks_total\": ", trial.magnifier_sample_ticks_total);
        out << '}';
    }
    out << ", \"parameters\": {";
    std::size_t parameter_index = 0;
    for (const auto& [name, value] : trial.candidate.values) {
        if (parameter_index++)
            out << ", ";
        out << "\"" << json_escape(name) << "\": " << parameter_json(value);
    }
    out << "}, \"constraint_values\": [";
    for (std::size_t index = 0; index < trial.constraint_values.size(); ++index) {
        if (index)
            out << ',';
        out << (trial.constraint_values[index] ? json_number(*trial.constraint_values[index]) :
                "null");
    }
    out << "], \"metrics\": {";
    std::size_t metric_index = 0;
    for (const auto& [name, value] : trial.metrics) {
        if (metric_index++)
            out << ", ";
        out << "\"" << json_escape(name) << "\": " << json_number(value);
    }
    out << "}, \"error\": \"" << json_escape(pfh::detail::capped_error(trial.error)) << "\""
        << ", \"failure_code\": "
        << (trial.failure.code ? "\"" + json_escape(*trial.failure.code) + "\"" : "null")
        << ", \"failure_args\": "
        << pfh::detail::canonical_failure_args(trial.failure.args).value_or("null")
        << ", \"failure_origin\": "
        << (trial.failure.origin.empty() ? "null" : "\"" + trial.failure.origin + "\"");
    if (trial.pruning_enabled) {
        out << ", \"pruning\": {\"method\": \"prefix_rerun\", \"rungs_completed\": "
            << trial.rung_scores.size();
        count(", \"bars_processed_total\": ", trial.bars_processed_total);
        count(", \"script_bars_processed_total\": ", trial.script_bars_processed_total);
        count(", \"magnifier_sample_ticks_total\": ", trial.magnifier_ticks_total);
        out << ", \"cut\": "
            << (trial.pruning_cut ? json_number(*trial.pruning_cut) : "null")
            << ", \"rung_scores\": [";
        for (std::size_t index = 0; index < trial.rung_scores.size(); ++index) {
            if (index)
                out << ',';
            out << (trial.rung_scores[index] ? json_number(*trial.rung_scores[index]) : "null");
        }
        out << "]}";
    }
    if (trial.return_blocks && trial.return_block_layout && trial.return_block_layout->usable &&
        completed_trial(trial)) {
        const auto status = pfh::return_blocks_status_text(trial.return_blocks->status);
        if (status.empty())
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_report_invalid", {}, "return-block payload has no wire status");
        out << ", \"block_returns\": {\"status\": \"" << status << '"';
        if (trial.return_blocks->status == pfh::ReturnBlocksStatus::Ok) {
            out << ", \"count\": ";
            render_integer_array(out, trial.return_blocks->count);
            out << ", \"sum\": ";
            render_real_array(out, trial.return_blocks->sum);
            out << ", \"m2\": ";
            render_real_array(out, trial.return_blocks->m2);
        }
        out << '}';
    }
    if (trial.data_context) {
        out << ", \"symbol\": \"" << json_escape(trial.data_context->symbol)
            << "\", \"dataset_id\": \"" << json_escape(trial.data_context->dataset_id)
            << "\", \"values_sha256\": \"" << trial.data_context->values_sha256
            << "\", \"data_context_sha256\": \"" << trial.data_context->data_context_sha256
            << '"';
    }
    if (trial.space_json && trial.row_space != RowSpace::kNone) {
        out << ", \"space_hash_version\": " << pfh::detail::space_hash_version
            << ", \"space_hash\": \"" << trial.space_hash << '"';
        if (trial.row_space == RowSpace::kFull)
            out << ", \"space\": " << *trial.space_json;
    }
    out << "}";
    return out.str();
}

enum class StopReason : std::uint8_t { kNone, kCancelled, kDeadline, kTrialTimeout };

bool ranks_history(const Options& options) {
    return options.warm_history && !options.warm_history->binary && options.trials_out == "all";
}

void set_winner(StudyResult& result, const TrialRecord& best) {
    result.best_candidate = best.candidate;
    result.best_trial_id = best.trial_id;
    result.best_net_profit = best.net_profit;
    result.best_total_trades = best.total_trades;
    result.best_metrics = best.metrics;
}

class TrialArchive final {
public:
    TrialArchive(const Options& options, const pfh::SearchSpace& space, bool finite)
        : options_(options), space_(space), finite_(finite),
          ordinals_(finite ? space.finite_cardinality().value_or(0) : 0) {
        if (options.trials_out == "all")
            spool_.emplace(options.output, options.warm_history ? options.warm_history->next_id
                                                                : options.first_trial_id);
        if (options.candidate_list)
            coverage_.emplace(options.candidate_list->size());
        if (options.sobol_descriptor)
            sobol_part_.emplace();
        if (options.warm_history) {
            const auto& parent = *options.warm_history;
            objective_coverage = parent.completed == parent.size();
            // The summary can stop visiting earlier rows as soon as scores differ.
            // A partial history cannot establish that an input never mattered.
            summary_.disable_input_effects();
            const bool rank = ranks_history(options);
            for (std::uint64_t row = 0; row < parent.size(); ++row) {
                if (finite_)
                    ordinals_.insert(parent.trials->ordinal(space, row));
                if (rank) {
                    const auto score = parent.trials->objective(row);
                    if (score && consider(parent.trials->id(row), *score))
                        warm_winner = row;
                }
                if (summary_.needs_history() && parent.trials->state(row) <= 1) {
                    int trades = study::kMissingCount;
                    if (!parent.binary && !summary_.has_trade()) {
                        const auto record = parent.trials->record(row);
                        trades = study::trade_count(&record, "total_trades");
                    }
                    summary_.observe(parent.trials->observation(space, row).candidate,
                                     parent.trials->recorded_objective(row), trades);
                }
            }
            if (rank)
                engine_warnings = EngineWarnings::from_parent(parent, best_trial_id);
        }
    }

    // Goes on with a study whose earlier parts have finished every trial below `end` that isn't
    // open. How many of those were scored matters here, not which ones.
    void go_on(const std::vector<std::uint64_t>& open, std::uint64_t end, std::uint64_t scored,
               std::shared_ptr<const pfh::ReturnBlockLayout> layout) {
        for (std::uint64_t position = 0; coverage_ && position < end; ++position) {
            if (std::binary_search(open.begin(), open.end(), position))
                continue;
            coverage_->record(position, scored != 0);
            scored -= scored != 0 ? 1 : 0;
        }
        if (layout) {
            return_block_layout_ = std::move(layout);
            return_block_layout_trial_id_ = 0;
        }
    }

    // The result of a study in a folder counts all its trials, not only those of this part.
    void speak_for_study(const pfh::study::Session& session,
                         std::optional<std::uint64_t> points) {
        of_study_ = true;
        study_points_ = points;
        completed = session.trials();
        counts = session.by_status();
        out_of_room = session.out_of_room().trials;
        out_of_room_ids = session.out_of_room().ids;
        engine_warnings = session.engine_warnings();
        summary_ = session.summary();
        objective_coverage = session.objective_coverage();
        best_trial_id.reset();
        best_value.reset();
        if (!session.best().rows().empty()) {
            const auto& best = session.best().rows().begin()->first;
            best_trial_id = best.id;
            best_value = best.objective;
        }
    }

    // Called only under RunState's mutex (finish() and timeout records), so the
    // coverage and the Sobol part accounting need no lock of their own and a position is never
    // recorded twice. Every terminal trial feeds them, whether or not its row is retained.
    void add(const TrialRecord& record) {
        if (options_.pbo_blocks != 0 && completed_trial(record))
            observe_return_blocks(record);
        if (sobol_part_)
            sobol_part_->observe(record.trial_id);
        if (coverage_)
            coverage_->record(record.trial_id, record.status == "ok" ||
                                                   record.status == "constraint_violation");
        ++added;
        ++completed;
        ++counts[record.status];
        if (completed_trial(record)) {
            if (options_.study_dir.empty())
                summary_.observe(record.candidate, record.objective, record.total_trades);
        } else if (failed_trial(record) && !best_trial_id && !many_errors_) {
            const auto& reason = !record.error.empty() ? record.error
                : record.failure.code ? *record.failure.code : record.status;
            ++errors_[pfh::detail::capped_error(reason)];
            if (errors_.size() > max_error_reasons) {
                errors_.clear();
                many_errors_ = true;
            }
        }
        if (record.out_of_room) {
            ++out_of_room;
            if (out_of_room_ids.size() < max_out_of_room_ids)
                out_of_room_ids.push_back(record.trial_id);
        }
        engine_warnings.add(record.trial_id, record.warnings);
        objective_coverage = objective_coverage &&
            (record.status == "ok" || record.status == "constraint_violation");
        if (finite_ && (options_.warm_history || (options_.sampler != "grid" &&
            options_.candidate_policy == pfh::CandidatePolicy::SamplerDefault)))
            ordinals_.insert(space_.candidate_ordinal(record.candidate));
        if (record.status != "ok" || !record.feasible || !record.objective ||
            !std::isfinite(*record.objective))
            return;
        if (consider(record.trial_id, *record.objective)) {
            warm_winner.reset();
            summary_.best_closed = record.closed_trades;
            engine_warnings.name_best(record.warnings);
        }
        const auto compare = [&](const TrialRecord& left, const TrialRecord& right) {
            return better(left, right);
        };
        if (best_.size() == options_.best_k) {
            if (!compare(record, best_.front()))
                return;
            std::pop_heap(best_.begin(), best_.end(), compare);
            best_.pop_back();
        }
        best_.push_back(record);
        if (record.return_block_layout && record.return_block_layout->usable)
            best_.back().return_block_layout = return_block_layout_;
        std::push_heap(best_.begin(), best_.end(), compare);
    }

    std::vector<TrialRecord> retained() {
        auto records = best_;
        std::sort(records.begin(), records.end(), [](const auto& left, const auto& right) {
            return left.trial_id < right.trial_id;
        });
        return records;
    }

    const TrialRecord* best_here() const {
        const auto found = std::min_element(best_.begin(), best_.end(),
            [&](const auto& left, const auto& right) { return better(left, right); });
        if (!of_study_ && !warm_winner && best_trial_id &&
            (found == best_.end() || found->trial_id != *best_trial_id))
            throw pfh::TypedHpoError<std::logic_error>(
                "hpo_invariant", {}, "selected trial is absent from the retained winners");
        return found == best_.end() ? nullptr : &*found;
    }

    void remember_earlier_winner(const pfh::detail::Json& row) {
        if (summary_.best_closed == study::kMissingCount)
            summary_.best_closed =
                study::trade_count(row.find("metrics"), "metrics.all.num_trades");
        const auto* here = best_here();
        earlier_winner_ =
            "trial " + std::to_string(*best_trial_id) + " from an earlier part: score " +
            json_number(*best_value) + ", settings " +
            pfh::detail::dump_json(pfh::detail::field(row, "parameters")) +
            (here ? "; best new trial " + std::to_string(here->trial_id) + ": score " +
                        json_number(*here->objective)
                  : "; no new trial qualified");
    }

    std::optional<std::uint64_t> unique() const {
        if (of_study_)
            return study_points_;
        if (!finite_)
            return std::nullopt;
        if (options_.warm_history)
            return ordinals_.size();
        return options_.sampler == "grid" ||
               options_.candidate_policy != pfh::CandidatePolicy::SamplerDefault
            ? completed : ordinals_.size();
    }

    // Terminal-position coverage of the candidate list; nullptr for every other sampler.
    const pfh::detail::CandidateCoverage* coverage() const {
        return coverage_ ? &*coverage_ : nullptr;
    }

    // Terminal-ID accounting of this Sobol part; nullptr for every other sampler.
    const pfh::detail::SobolPartAccumulator* sobol_part() const {
        return sobol_part_ ? &*sobol_part_ : nullptr;
    }

    const pfh::ReturnBlockLayout* return_block_layout() const {
        return return_block_layout_.get();
    }

    pfh::detail::TrialSpool* spool() { return spool_ ? &*spool_ : nullptr; }

    // A stop may arrive while the last batch drains. Only call the search short if
    // there was still work to do. Progress errors have their own diagnostic.
    void tell_stop(std::optional<std::uint64_t> cardinality, std::string_view reason,
                   std::optional<std::uint64_t> failed, std::exception_ptr failure) const {
        // A grid ends with its last setting, also when the budget allows for more trials.
        const bool all_of_grid = options_.sampler == "grid" && cardinality &&
            (!options_.max_trials || options_.max_trials > *cardinality);
        const auto requested =
            all_of_grid ? *cardinality : requested_trials(options_, cardinality);
        const auto tried = unique();
        const bool space_used = cardinality && tried == cardinality;
        const bool finite_limit = options_.sampler == "grid" ||
            options_.candidate_policy != pfh::CandidatePolicy::SamplerDefault;
        if (reason.empty() || failure || (options_.max_trials && completed >= requested) ||
            (finite_limit && space_used)) {
            if (!earlier_winner_.empty())
                say("best " + earlier_winner_);
            return;
        }

        std::string line = "Search stopped: " +
            stop_cause(reason, failed, options_.no_improvement_trials) + ". ";
        // Older trials can include repeats, and a warm start reports only this part's trials.
        const bool whole_grid = all_of_grid && (options_.warm_history || of_study_);
        auto remaining = requested > completed ? requested - completed : 0;
        line += "Completed " + std::to_string(completed);
        if (requested && !whole_grid)
            line += " of " + std::to_string(requested);
        line += (requested && !whole_grid ? requested : completed) == 1 ? " trial" : " trials";
        if (options_.warm_history)
            line += " in this part";
        if (whole_grid && tried && cardinality) {
            remaining = *cardinality - *tried;
            line += "; " + std::to_string(*tried) + " of " + std::to_string(*cardinality) +
                    " grid settings tried";
        } else if (!requested) {
            line += " (no trial limit)";
        }
        line += ". ";
        if (!earlier_winner_.empty())
            line += "Best so far: " + earlier_winner_;
        else if (best_trial_id)
            line += "Best so far: trial " + std::to_string(*best_trial_id) +
                    ", score " + json_number(*best_value);
        else
            line += "No feasible trial so far";
        if (options_.warm_history && !ranks_history(options_))
            line += " in this part";
        say(line + ". " + continue_search(options_, completed, remaining, space_used));
    }

    void tell_outcome(std::optional<std::uint64_t> cardinality, int best_total) const {
        summary_.tell(best_trial_id, best_total);
        if (!completed || options_.warm_history || completed != added)
            return;
        if (of_study_ && (!cardinality || unique() != cardinality))
            return;
        if (!best_trial_id) {
            const auto& reasons = many_errors_ ? counts : errors_;
            const auto common = std::max_element(
                reasons.begin(), reasons.end(),
                [](const auto& left, const auto& right) { return left.second < right.second; });
            const auto missed = counts.find("constraint_violation");
            if (missed != counts.end() &&
                (common == reasons.end() || missed->second >= common->second)) {
                say("no feasible trial: " + std::to_string(missed->second) + " of " +
                    std::to_string(completed) + " trials did not meet the constraints");
            } else if (common != reasons.end()) {
                say("no feasible trial: " + std::to_string(common->second) + " of " +
                    std::to_string(completed) + " trials reported: " + json_escape(common->first));
            }
        }
        if (options_.sampler == "grid" && options_.max_trials == completed &&
            cardinality && completed < *cardinality)
            say("the trial limit covered only " + std::to_string(completed) + " of " +
                std::to_string(*cardinality) + " points on the grid");
    }

    std::uint64_t added = 0;  // the trials of this run
    std::uint64_t completed = 0;
    std::map<std::string, std::uint64_t> counts;
    // The trials that ended because memory or disk space ran out, and the ids of the first ones.
    static constexpr std::size_t max_out_of_room_ids = 100;
    std::uint64_t out_of_room = 0;
    std::vector<std::uint64_t> out_of_room_ids;
    EngineWarnings engine_warnings;
    bool objective_coverage = true;
    std::optional<std::uint64_t> best_trial_id;
    std::optional<double> best_value;
    std::optional<std::uint64_t> warm_winner;

private:
    bool consider(std::uint64_t id, double score) {
        const study::BestRows::Better before{options_.direction == Direction::kMinimize};
        if (best_value && !before({score, id}, {*best_value, *best_trial_id}))
            return false;
        best_trial_id = id;
        best_value = score;
        return true;
    }

    bool better(const TrialRecord& left, const TrialRecord& right) const {
        const study::BestRows::Better before{options_.direction == Direction::kMinimize};
        return before({*left.objective, left.trial_id}, {*right.objective, right.trial_id});
    }

    void observe_return_blocks(const TrialRecord& record) {
        if (!record.return_blocks)
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_report_invalid", {}, "completed trial has no requested return-block moments");
        const auto status = record.return_blocks->status;
        if (status == pfh::ReturnBlocksStatus::UnusableLayout)
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "study"}},
                "--pbo-blocks cannot form a usable layout for the full-window curve");
        if (status == pfh::ReturnBlocksStatus::UnusableCurve)
            return;
        if (!record.return_block_layout || !record.return_block_layout->usable ||
            record.return_block_layout->blocks != options_.pbo_blocks ||
            pfh::return_blocks_status_text(status).empty())
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_report_invalid", {}, "completed trial has no requested return-block layout");
        validate_trial_return_blocks(record, return_block_layout_ ? *return_block_layout_ :
                                                                   *record.return_block_layout);
        // Completion order can differ from trial-ID order, and feasibility does not choose the
        // layout. Retention may discard its source row; the archive keeps the real snapshot.
        if (!return_block_layout_ || record.trial_id < *return_block_layout_trial_id_) {
            return_block_layout_ = record.return_block_layout;
            return_block_layout_trial_id_ = record.trial_id;
        }
    }

    const Options& options_;
    const pfh::SearchSpace& space_;
    bool finite_;
    pfh::detail::OrdinalSet ordinals_;
    std::vector<TrialRecord> best_;
    static constexpr std::size_t max_error_reasons = 64;
    SearchSummary summary_;
    std::string earlier_winner_;
    bool many_errors_ = false;
    std::map<std::string, std::uint64_t> errors_;
    std::optional<pfh::detail::TrialSpool> spool_;
    std::optional<pfh::detail::CandidateCoverage> coverage_;
    std::optional<pfh::detail::SobolPartAccumulator> sobol_part_;
    std::shared_ptr<const pfh::ReturnBlockLayout> return_block_layout_;
    std::optional<std::uint64_t> return_block_layout_trial_id_;
    bool of_study_ = false;
    std::optional<std::uint64_t> study_points_;
};

class RunState final {
public:
#ifdef PINEFORGE_HPO_TEST_EVALUATION_COMPLETION
    using Clock = evaluation_completion_test::Clock;
#else
    using Clock = std::chrono::steady_clock;
#endif
    using TimeoutResult =
        std::function<void(const std::vector<TrialRecord>&, const char*, std::exception_ptr)>;

    RunState(const Options& options, Clock::time_point started, TrialArchive& archive,
             std::function<bool()> cancelled,
             TimeoutResult timeout_result,
             std::function<void(const std::exception&)> timeout_failure,
             bool exclusive_outputs = false, std::vector<std::uint64_t> left_over = {},
             std::uint64_t first_new_id = 0)
        : options_(options), started_(started), archive_(archive),
          cancelled_(std::move(cancelled)), timeout_result_(std::move(timeout_result)),
          timeout_failure_(std::move(timeout_failure)), left_over_(std::move(left_over)),
          first_new_id_(first_new_id), has_trials_file_(!options_.trials_file.empty()) {
        if (options.warm_history)
            next_progress_id_ = options.warm_history->next_id;
        else
            next_progress_id_ = left_over_.empty() ? first_new_id_ : left_over_.front();
        if (!options_.trials_file.empty()) {
            if (exclusive_outputs) {
                study_trials_file_ = std::make_unique<StudyOutputFile>(options_.trials_file);
            } else {
                trials_file_.open(options_.trials_file, std::ios::binary | std::ios::trunc);
                if (!trials_file_)
                    throw pfh::TypedHpoError<std::runtime_error>("hpo_output_io_failed", {},
                                                                 "cannot open --trials-file");
            }
        }
        if (options_.progress_fd >= 0) {
            struct stat descriptor {};
            if (::fstat(options_.progress_fd, &descriptor) != 0)
                throw pfh::TypedHpoError<std::runtime_error>("hpo_output_io_failed", {},
                                                             "cannot inspect --progress-fd");
            if (S_ISFIFO(descriptor.st_mode)) {
                progress_atomic_limit_ = ::fpathconf(options_.progress_fd, _PC_PIPE_BUF);
                if (progress_atomic_limit_ <= 0)
                    progress_atomic_limit_ = PIPE_BUF;
            }
            progress_flags_ = ::fcntl(options_.progress_fd, F_GETFL);
            if (progress_flags_ < 0 ||
                ::fcntl(options_.progress_fd, F_SETFL, progress_flags_ | O_NONBLOCK) != 0)
                throw pfh::TypedHpoError<std::runtime_error>(
                    "hpo_output_io_failed", {}, "cannot make --progress-fd nonblocking");
        }
        if (streaming() || options_.trial_timeout_seconds > 0.0 || options_.max_wall_seconds > 0.0)
            writer_ = std::thread([this] { watch(); });
    }

    ~RunState() {
        shutdown();
        if (progress_flags_ >= 0)
            ::fcntl(options_.progress_fd, F_SETFL, progress_flags_);
    }

    bool stopped() {
        StopReason expected = StopReason::kNone;
        if (cancelled_ && cancelled_()) {
            reason_.compare_exchange_strong(expected, StopReason::kCancelled);
        } else if (options_.max_wall_seconds > 0.0 &&
                   seconds_since(started_) >= options_.max_wall_seconds) {
            reason_.compare_exchange_strong(expected, StopReason::kDeadline);
        }
        return reason_.load() != StopReason::kNone;
    }

    bool begin(const TrialRecord& record) {
        if (options_.trial_timeout_seconds == 0.0 && options_.max_wall_seconds == 0.0)
            return !stopped();
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped())
            return false;
        active_.emplace(record.trial_id, ActiveTrial{record, Clock::now()});
        changed_.notify_all();
        return true;
    }

    // A trial that runs once more alone waits for that first, and the wait is not its time.
    void wait_to_repeat(std::uint64_t trial_id) {
        restart(trial_id, Clock::time_point::max());
    }

    // False once the study has stopped. Then the trial keeps its first end, unless a later part
    // of the study can give it both runs.
    bool repeat(std::uint64_t trial_id) {
        restart(trial_id, Clock::now());
        return !stopped();
    }
    bool made_in_parts() const noexcept { return !options_.study_dir.empty(); }

    // Counts a finisher from the moment it leaves active_ until its record is archived and
    // queued; the watch thread publishes a timeout result only when no finisher is counted.
    // Constructed and destroyed with mutex_ held.
    class FinishScope {
    public:
        explicit FinishScope(RunState& state) : state_(state) { ++state_.finishing_; }
        ~FinishScope() {
            --state_.finishing_;
            state_.changed_.notify_all();
        }

    private:
        RunState& state_;
    };

    // False if a timeout has ended the study before: then the trial doesn't count.
    bool finish(const TrialRecord& record) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (timed_out_)
            return false;
        active_.erase(record.trial_id);
        FinishScope finish_scope(*this);
        if (streaming() && !progress_failed_) {
            const auto limit = 2 * (options_.batch_size ? options_.batch_size : options_.workers);
            changed_.wait(lock, [&] {
                return pending_.size() < limit || progress_failed_ || timed_out_ ||
                       record.trial_id == next_progress_id_;
            });
        }
        // This trial completed before the timeout: a timeout during the capacity wait does not
        // drop it. It is archived and queued below, ahead of the timeout result.
        try {
            archive_.add(record);
        } catch (...) {
            if (options_.pbo_blocks != 0) {
                // A block-layout refusal can leave a gap in the ordered stream. Release any
                // workers waiting for stream capacity before propagating the result refusal.
                progress_failed_ = true;
                pending_.clear();
                reason_.store(StopReason::kCancelled);
                changed_.notify_all();
            }
            throw;
        }
        if (auto* spool = archive_.spool()) {
            try {
                spool->append(record.trial_id, render_trial(record) + "\n");
            } catch (...) {
                // A spool refusal must release stream waiters before the trial future throws.
                progress_failed_ = true;
                pending_.clear();
                reason_.store(StopReason::kCancelled);
                changed_.notify_all();
                throw;
            }
        }
        if (streaming() && !progress_failed_) {
            const auto begin = Clock::now();
            pending_.emplace(record.trial_id, render_trial(record) + "\n");
            serialization_seconds_ += seconds_since(begin);
        }
        changed_.notify_all();
        return true;
    }

    void skip(std::uint64_t trial_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        active_.erase(trial_id);
        if (streaming())
            pending_.emplace(trial_id, "");
        changed_.notify_all();
    }

    // Ends the run early, as a signal does.
    void cancel() {
        std::lock_guard<std::mutex> lock(mutex_);
        reason_.store(StopReason::kCancelled);
        changed_.notify_all();
    }

    // Gives --progress-fd a row that isn't a trial.
    void announce(std::string row) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (options_.progress_fd < 0 || progress_failed_)
            return;
        announcements_.push_back(std::move(row));
        changed_.notify_all();
    }

    // Writes such rows after a timeout, when the thread that writes doesn't come back.
    void write_announcements() {
        for (const auto& row : std::exchange(announcements_, {}))
            if (!progress_failed_)
                write_row(row, false);
    }

    // Whether a trial has used up its time. The rows before it are written first, so the caller is
    // told of it later, perhaps when that trial has ended by itself.
    bool timed_out() {
        std::lock_guard<std::mutex> lock(mutex_);
        return timed_out_;
    }

    // The trials that a timeout has ended. Only for the caller that was told of it.
    const std::vector<TrialRecord>& timed_out_trials() const noexcept {
        return timed_out_trials_;
    }

    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
            changed_.notify_one();
        }
#ifdef PINEFORGE_HPO_TEST_EVALUATION_COMPLETION
        evaluation_completion_test::output_drain();
#endif
        if (writer_.joinable())
            writer_.join();
    }

    std::exception_ptr progress_error() const noexcept { return error_exception_; }

    double serialization_seconds() const noexcept { return serialization_seconds_; }
    double progress_write_seconds() const noexcept { return progress_write_seconds_; }
    std::uint64_t progress_bytes() const noexcept { return progress_bytes_; }

    const char* stop_reason() const {
        switch (reason_.load()) {
        case StopReason::kCancelled: return "cancelled";
        case StopReason::kDeadline: return "deadline";
        case StopReason::kTrialTimeout: return "trial_timeout";
        default: return "";
        }
    }

private:
    struct ActiveTrial {
        TrialRecord record;
        Clock::time_point started;
    };

    static double seconds_since(Clock::time_point started) {
        return std::chrono::duration<double>(Clock::now() - started).count();
    }

    void restart(std::uint64_t trial_id, Clock::time_point started) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto active = active_.find(trial_id);
        if (active != active_.end())
            active->second.started = started;
    }

    bool streaming() const {
        return options_.progress_fd >= 0 || has_trials_file_;
    }

    // The trial whose row follows. A part of a study first runs what earlier ones have left over.
    std::uint64_t id_after(std::uint64_t id) const {
        const auto next = std::upper_bound(left_over_.begin(), left_over_.end(), id);
        return next != left_over_.end() ? *next : std::max(id + 1, first_new_id_);
    }

    void write_progress(const std::string& line, bool of_trial) {
        if (line.empty())
            return;
        // A row of one of several studies names it first, on this stream only.
        std::string named;
        if (!options_.progress_fields.empty())
            named = "{" + options_.progress_fields + line.substr(1);
        const std::string& sent = named.empty() ? line : named;
        std::size_t written = 0;
        std::optional<Clock::time_point> stopped_at;
        while (options_.progress_fd >= 0 && written < sent.size()) {
            const auto remaining = sent.size() - written;
            const auto chunk_size = progress_atomic_limit_ > 0
                ? std::min(remaining, static_cast<std::size_t>(progress_atomic_limit_))
                : remaining;
            const auto count = ::write(options_.progress_fd, sent.data() + written,
                                       chunk_size);
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd descriptor {options_.progress_fd, POLLOUT, 0};
                int ready;
                do {
                    ready = ::poll(&descriptor, 1, 50);
                } while (ready < 0 && errno == EINTR);
                if (ready > 0 && (descriptor.revents & POLLOUT))
                    continue;
                if (ready == 0) {
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        check_timeouts();
                    }
                    if (stopped()) {
                        if (!stopped_at)
                            stopped_at = Clock::now();
                        if (seconds_since(*stopped_at) >= 2.0)
                            throw pfh::TypedHpoError<std::runtime_error>(
                                "hpo_output_io_failed", {},
                                "--progress-fd reader stalled after stop");
                    }
                    continue;
                }
                throw pfh::TypedHpoError<std::runtime_error>(
                    "hpo_output_io_failed", {}, "failed waiting for writable --progress-fd");
            }
            if (count <= 0)
                throw pfh::TypedHpoError<std::runtime_error>(
                    "hpo_output_io_failed", {}, "failed writing terminal trial to --progress-fd");
            written += static_cast<std::size_t>(count);
        }
        if (has_trials_file_ && of_trial) {
            if (study_trials_file_) {
                study_trials_file_->write(line);
            } else {
                trials_file_ << line;
                trials_file_.flush();
                if (!trials_file_)
                    throw pfh::TypedHpoError<std::runtime_error>(
                        "hpo_output_io_failed", {},
                        "failed writing terminal trial to --trials-file");
            }
        }
    }

    // Writes one row outside of the lock. If that fails the run ends, and no later row is tried.
    void write_row(const std::string& line, bool of_trial) {
        try {
            const auto begin = Clock::now();
            write_progress(line, of_trial);
            progress_write_seconds_ += seconds_since(begin);
            progress_bytes_ += line.size();
        } catch (const std::exception& error) {
            std::lock_guard<std::mutex> failed_lock(mutex_);
            error_ = error.what();
            error_exception_ = std::current_exception();
            progress_failed_ = true;
            pending_.clear();
            announcements_.clear();
            changed_.notify_all();
            StopReason expected = StopReason::kNone;
            reason_.compare_exchange_strong(expected, StopReason::kCancelled);
        }
    }

    void record_timeout(std::uint64_t trial_id, const ActiveTrial& trial, const char* diagnostic) {
        auto record = trial.record;
        record.status = "trial_timeout";
        record.error = diagnostic;
        record.failure = {"hpo_trial_timeout", "{}", "hpo"};
        archive_.add(record);
        if (auto* spool = archive_.spool())
            spool->append(trial_id, render_trial(record) + "\n");
        if (streaming() && !progress_failed_)
            pending_.emplace(trial_id, render_trial(record) + "\n");
        if (!options_.study_dir.empty())
            timed_out_trials_.push_back(std::move(record));
    }

    void check_timeouts() {
        if (timed_out_)
            return;
        if (options_.trial_timeout_seconds > 0.0) {
            for (const auto& [trial_id, trial] : active_) {
                if (seconds_since(trial.started) < options_.trial_timeout_seconds)
                    continue;
                timed_out_ = true;
                reason_.store(StopReason::kTrialTimeout);
                record_timeout(trial_id, trial, "trial exceeded --trial-timeout-seconds");
                changed_.notify_all();
                return;
            }
        }
        if (options_.max_wall_seconds > 0.0 && !active_.empty() &&
            seconds_since(started_) >= options_.max_wall_seconds + options_.wall_grace_seconds) {
            timed_out_ = true;
            StopReason expected = reason_.load();
            if (expected == StopReason::kNone || expected == StopReason::kDeadline)
                reason_.compare_exchange_strong(expected, StopReason::kDeadline);
            // A study in a folder runs these trials with its next part, from their beginning.
            for (const auto& [trial_id, trial] : active_)
                if (options_.study_dir.empty())
                    record_timeout(trial_id, trial,
                                   "trial exceeded --max-wall-seconds plus --wall-grace-seconds");
            changed_.notify_all();
        }
    }

    void watch() noexcept {
        try {
            for (;;) {
                std::unique_lock<std::mutex> lock(mutex_);
                changed_.wait_for(lock, std::chrono::milliseconds(5), [&] {
                    return done_ || !announcements_.empty() ||
                           pending_.count(next_progress_id_) != 0;
                });
                check_timeouts();
                if (!announcements_.empty()) {
                    const auto row = std::move(announcements_.front());
                    announcements_.pop_front();
                    lock.unlock();
                    write_row(row, false);
                    continue;
                }
                auto next = pending_.find(next_progress_id_);
                if (next == pending_.end() && (timed_out_ || done_))
                    next = pending_.begin();
                if (next != pending_.end()) {
                    next_progress_id_ = id_after(next->first);
                    auto line = std::move(next->second);
                    pending_.erase(next);
                    changed_.notify_all();
                    lock.unlock();
                    write_row(line, true);
                    continue;
                }
                if (timed_out_) {
                    // A finisher that left active_ before the timeout still queues its record;
                    // write it (or fail through hpo_output_io_failed) before the result.
                    if (finishing_ != 0) {
                        changed_.wait(lock, [&] { return finishing_ == 0; });
                        continue;
                    }
                    auto trials = archive_.retained();
                    lock.unlock();
                    timeout_result_(trials, stop_reason(), error_exception_);
                    // The outer handler exits the process.
                    std::abort();
                    return;
                }
                if (done_)
                    return;
            }
        } catch (const std::exception& error) {
            if (timed_out_) {
                timeout_failure_(error);
                // The outer handler exits the process.
                std::abort();
                return;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            error_ = error.what();
            error_exception_ = std::current_exception();
            progress_failed_ = true;
            reason_.store(StopReason::kCancelled);
            changed_.notify_all();
        }
    }

    const Options& options_;
    Clock::time_point started_;
    TrialArchive& archive_;
    std::function<bool()> cancelled_;
    TimeoutResult timeout_result_;
    std::function<void(const std::exception&)> timeout_failure_;
    std::atomic<StopReason> reason_{StopReason::kNone};
    std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::uint64_t, ActiveTrial> active_;
    std::map<std::uint64_t, std::string> pending_;
    std::deque<std::string> announcements_;
    std::vector<TrialRecord> timed_out_trials_;
    std::size_t finishing_ = 0;
    // The trials of this run: these and all from the first new one on.
    const std::vector<std::uint64_t> left_over_;
    const std::uint64_t first_new_id_;
    std::uint64_t next_progress_id_ = 0;
    std::ofstream trials_file_;
    std::unique_ptr<StudyOutputFile> study_trials_file_;
    const bool has_trials_file_;
    int progress_flags_ = -1;
    long progress_atomic_limit_ = 0;
    std::string error_;
    std::exception_ptr error_exception_;
    bool progress_failed_ = false;
    bool timed_out_ = false;
    bool done_ = false;
    double serialization_seconds_ = 0.0;
    double progress_write_seconds_ = 0.0;
    std::uint64_t progress_bytes_ = 0;
    std::thread writer_;
};

pfh::MetricMap collect_metrics(const pfh::ReportSnapshot& report,
                               const std::vector<const pfh::MetricExpression*>& expressions,
                               std::map<std::string, double>* ordered) {
    pfh::MetricMap metrics;
    for (const auto* expression : expressions) {
        for (const auto& identifier : expression->identifiers()) {
            if (metrics.find(identifier) != metrics.end())
                continue;
            const auto value = report.metric(identifier);
            if (value.has_value()) {
                metrics.emplace(identifier, *value);
                if (ordered)
                    ordered->insert_or_assign(identifier, *value);
            }
        }
    }
    return metrics;
}

void normalize_window(Options& options, const pfh::Dataset& prices) {
    if (!options.window)
        return;
    const auto given = *options.window;
    const auto start = normalize_moment_ms("window_start_ms", given.start_ms, prices, false,
                                           {}, options.window_start_iso);
    const auto end = normalize_moment_ms("window_end_ms", given.end_ms, prices, true,
                                         options.input_timeframe, options.window_end_iso);
    if (start >= end)
        usage_error("--window-start-ms " + moment_as_given(given.start_ms, options.window_start_iso) +
                    " must lie before --window-end-ms " + moment_as_given(given.end_ms, options.window_end_iso) +
                    "; read as " + std::to_string(start) + " and " + std::to_string(end) + " ms");
    options.window = pfh::TimeWindow{start, end};
}

void validate_metric_identifiers(const std::vector<const pfh::MetricExpression*>& expressions) {
    const pfh::ReportSnapshot schema;
    for (const auto* expression : expressions) {
        for (const auto& identifier : expression->identifiers()) {
            if (!schema.metric(identifier).has_value()) {
                throw pfh::TypedHpoError<std::invalid_argument>(
                    "hpo_study_spec_invalid", {{"reason", "objective"}},
                    "unknown report metric in expression: " + identifier);
            }
        }
    }
}

TrialRecord evaluate_candidate(TrialRecord record,
                               const pfh::SearchSpace& space,
                               const Options& options,
                               const pfh::TrialExecutor& executor,
                               const pfh::MetricExpression& objective,
                               const std::vector<pfh::MetricExpression>& constraints,
                               const std::vector<const pfh::MetricExpression*>& expressions,
                               const pfh::EvaluationPolicy& constraint_policy,
                               const pfh::Pruner& pruner,
                               const std::vector<std::size_t>& bar_counts,
                               const std::vector<std::optional<double>>& cuts) {
    try {
        const RunOnThisThread working;
        auto serialized = space.serialize_candidate(record.candidate);
        for (const auto& [key, value] : options.fixed_inputs) {
            if (!serialized.emplace(key, value).second) {
                throw pfh::TypedHpoError<std::invalid_argument>(
                    "hpo_study_spec_invalid", {{"reason", "input"}},
                    "fixed input overlaps search dimension: " + key);
            }
        }
        for (std::size_t rung = 0; rung < bar_counts.size(); ++rung) {
            const bool full_window = bar_counts[rung] == executor.view().size();
            const auto execution = executor.execute_prefix(
                serialized, options.strategy_overrides, bar_counts[rung]);
            record.bars_processed_total += execution.report.input_bars_processed;
            record.script_bars_processed_total += execution.report.script_bars_processed;
            record.magnifier_ticks_total += execution.report.magnifier_sample_ticks_total;
            if (!execution.succeeded()) {
                record.status = "engine_error";
                record.error = execution.error;
                record.failure = {execution.error_code, execution.error_args, "engine"};
                record.out_of_room = ended_for_room(record.failure);
                record.warnings.clear();
                reset_pruning_report(record);
                return record;
            }
            record.warnings = options.own_warnings.beside(execution.warnings);
            record.total_trades = execution.report.total_trades;
            record.closed_trades = execution.report.metrics.all.num_trades;
            record.net_profit = execution.report.net_profit;
            record.input_bars_processed = execution.report.input_bars_processed;
            record.script_bars_processed = execution.report.script_bars_processed;
            record.magnifier_sample_ticks_total = execution.report.magnifier_sample_ticks_total;
            record.input_tf_seconds = execution.report.input_tf_seconds;
            record.script_tf_seconds = execution.report.script_tf_seconds;
            record.script_tf_ratio = execution.report.script_tf_ratio;
            record.needs_aggregation = execution.report.needs_aggregation;
            auto metric_map = collect_metrics(execution.report, expressions, &record.metrics);
            const auto score = objective.evaluate(metric_map, options.evaluation_policy);
            if (!score.valid) {
                record.status = "objective_error";
                record.error = score.diagnostic;
                record.failure = {"hpo_metric_expression_failed", "{}", "hpo"};
                reset_pruning_report(record);
                return record;
            }
            if (!std::isfinite(score.value)) {
                record.status = "objective_error";
                record.error = "objective result is non-finite and cannot be ranked";
                record.failure = {"hpo_metric_expression_failed", "{}", "hpo"};
                reset_pruning_report(record);
                return record;
            }
            record.objective = score.value;
            if (!full_window) {
                record.rung_scores.push_back(score.value);
                if (pruner.prune(score.value, cuts[rung])) {
                    record.status = "pruned";
                    record.pruning_cut = cuts[rung];
                    return record;
                }
                continue;
            }
            record.feasible = true;
            for (std::size_t index = 0; index < constraints.size(); ++index) {
                const auto result = constraints[index].evaluate(metric_map, constraint_policy);
                if (!result.valid) {
                    record.status = "constraint_error";
                    record.error = result.diagnostic;
                    record.failure = {"hpo_metric_expression_failed", "{}", "hpo"};
                    record.feasible = false;
                    break;
                }
                if (!std::isfinite(result.value)) {
                    record.status = "constraint_error";
                    record.error = "constraint result is non-finite";
                    record.failure = {"hpo_metric_expression_failed", "{}", "hpo"};
                    record.feasible = false;
                    break;
                }
                if (result.value == 0.0)
                    record.feasible = false;
                record.constraint_values[index] = result.value;
            }
            if (record.status == "pending")
                record.status = record.feasible ? "ok" : "constraint_violation";
            // Prefix rungs returned or continued above; only a completed full window gets blocks.
            if (options.pbo_blocks != 0 && completed_trial(record)) {
                record.return_blocks = execution.report.return_blocks;
                record.return_block_layout = std::make_shared<const pfh::ReturnBlockLayout>(
                    execution.report.return_block_layout);
            }
#ifdef PINEFORGE_HPO_PROOF_CURVES
            if (options.proof_curve_writer && completed_trial(record))
                options.proof_curve_writer->write(record.trial_id, execution.report.equity_curve);
#endif
        }
    } catch (const std::exception& error) {
        record.status = "trial_error";
        record.error = error.what();
        record.failure = pfh::detail::exception_failure(error);
        record.out_of_room = ended_for_room(error);
    }
    return record;
}

// What a run adds to its trial's record, between the process that it had and the study's own.
template <class Message, class Record>
void exchange_result(Message& message, Record& trial) {
    message(trial.status, trial.error, trial.failure.code, trial.failure.args,
            trial.failure.origin, trial.out_of_room, trial.feasible, trial.objective,
            trial.constraint_values, trial.total_trades, trial.closed_trades, trial.net_profit,
            trial.input_bars_processed, trial.script_bars_processed,
            trial.magnifier_sample_ticks_total, trial.input_tf_seconds, trial.script_tf_seconds,
            trial.script_tf_ratio, trial.needs_aggregation, trial.metrics, trial.rung_scores,
            trial.bars_processed_total, trial.script_bars_processed_total,
            trial.magnifier_ticks_total, trial.pruning_cut, trial.warnings);
    bool has_blocks = trial.return_blocks.has_value();
    message(has_blocks);
    if (!has_blocks)
        return;
    auto blocks = trial.return_blocks.value_or(pfh::ReturnBlockMoments{});
    auto layout = trial.return_block_layout ? *trial.return_block_layout
                                            : pfh::ReturnBlockLayout{};
    message(blocks.status, blocks.count, blocks.sum, blocks.m2, layout.blocks, layout.intervals,
            layout.usable, layout.n_b, layout.boundary_time_ms);
    if constexpr (!std::is_const_v<Record>) {
        trial.return_blocks = std::move(blocks);
        trial.return_block_layout =
            std::make_shared<const pfh::ReturnBlockLayout>(std::move(layout));
    }
}

void name_run_without_room(TrialRecord& record, const char* error) {
    record.status = "engine_error";
    record.error = error;
    record.failure = {"out_of_memory", "{}", "engine"};
    record.out_of_room = true;
}

// The process of a run has ended in place of an answer.
void name_ended_process(TrialRecord& record, int status) {
    auto ended = ended_process(status);
    record.status = "engine_error";
    record.error = std::move(ended.error);
    record.failure = std::move(ended.failure);
    record.out_of_room = ended.out_of_room;
    record.killed = ended.killed;
}

// Study-level completion log of the rolling schedule. `order` lists the finished trial ids, each
// once, in the exact order the coordinator fed them back; `completed_before` is indexed by trial
// id and holds the number of `order` entries the proposal for that trial had seen. It is written
// only for the rolling schedule and is complete whatever `trials_out` says. The watchdog thread
// can read it while the rolling loop appends (a truncated timeout result carries it), so every
// access holds the mutex.
struct CompletionLog {
    void note_proposal(std::uint64_t trial_id) {
        std::lock_guard<std::mutex> lock(mutex);
        const auto index = static_cast<std::size_t>(trial_id);
        if (index >= completed_before.size())
            completed_before.resize(index + 1, 0);
        completed_before[index] = order.size();
    }
    void note_completion(std::uint64_t trial_id) {
        std::lock_guard<std::mutex> lock(mutex);
        order.push_back(trial_id);
    }
    std::pair<std::vector<std::uint64_t>, std::vector<std::uint64_t>> snapshot() const {
        std::lock_guard<std::mutex> lock(mutex);
        return {order, completed_before};
    }

    mutable std::mutex mutex;
    std::vector<std::uint64_t> order;
    std::vector<std::uint64_t> completed_before;
};

// Finish order of the rolling schedule. Each rolling task takes the next number from one shared
// counter as its last step, once its result is final, and records it under its trial id. The
// coordinator reads (and removes) the number only after the trial's future is ready, so the task
// has always written it by then. A pass feeds the trials it collected back in the order of these
// numbers, which is the order the tasks finished in, whatever order they were proposed in.
class FinishNumbers final {
public:
    void stamp(std::uint64_t trial_id) {
        const auto number = next_.fetch_add(1);
        std::lock_guard<std::mutex> lock(mutex_);
        numbers_.emplace(trial_id, number);
    }

    std::uint64_t take(std::uint64_t trial_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = numbers_.find(trial_id);
        if (found == numbers_.end())
            throw pfh::TypedHpoError<std::logic_error>(
                "hpo_invariant", {}, "a rolling trial finished without a finish number");
        const auto number = found->second;
        numbers_.erase(found);
        return number;
    }

private:
    std::atomic<std::uint64_t> next_{0};
    std::mutex mutex_;
    std::map<std::uint64_t, std::uint64_t> numbers_;
};

pfh::detail::ResultDocument render_results(
    const Options& options,
    const pfh::SearchSpace& space,
    const std::optional<std::uint64_t>& finite_cardinality,
    const std::vector<TrialRecord>& trials,
    TrialArchive& archive,
    std::uint64_t duplicate_proposals_skipped,
    const std::string& requested_stop_reason = {},
    const pfh::detail::EarlyStopSnapshot& early_stop = {},
    const CompletionLog* rolling_log = nullptr) {
    const auto* block_layout = options.pbo_blocks != 0 ? archive.return_block_layout() : nullptr;
    if (block_layout) {
        for (const auto& trial : trials)
            validate_trial_return_blocks(trial, *block_layout);
    }
    const bool finite_space = std::all_of(space.dimensions().begin(), space.dimensions().end(),
        [](const pfh::Dimension& dimension) {
            return std::visit([](const auto& item) {
                using DimensionType = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<DimensionType, pfh::RealDimension>)
                    return item.low() == item.high() || item.step().has_value();
                else
                    return true;
            }, dimension);
        });
    const auto sampler_implementation = [&]() -> const char* {
        if (options.sampler == "candidates")
            return pfh::detail::candidate_list_implementation.data();
        if (options.sampler == "sobol")
            return pfh::detail::kSobolImplementation.data();
        if (options.sampler == "tpe") {
            return options.candidate_policy == pfh::CandidatePolicy::SamplerDefault
                       ? "pineforge_product_tpe_v3_bounded"
                       : "pineforge_product_tpe_v3_bounded_finite";
        }
        if (options.sampler == "dlib_global")
            return "dlib_global_function_search_20.0.1";
        if (options.sampler == "random")
            return "pineforge_mt19937_64_random_v2";
        return "pineforge_grid_v2_finite";
    }();

    const auto unique_candidates = archive.unique();
    const auto trials_requested = requested_trials(options, finite_cardinality);
    const std::uint64_t trials_completed = archive.completed;
    const bool search_space_exhausted =
        finite_cardinality.has_value() && unique_candidates == finite_cardinality;
    const bool full_parameter_coverage = search_space_exhausted;
    const bool terminal_objective_coverage = archive.objective_coverage;
    const bool exhaustive_equivalent = full_parameter_coverage && terminal_objective_coverage;
    const std::string stop_reason = !requested_stop_reason.empty()
        ? requested_stop_reason
        : search_space_exhausted && options.sampler != "candidates" && options.sampler != "sobol"
            ? "search_space_exhausted"
            : (trials_requested && trials_completed >= trials_requested
                ? "trial_budget_reached" : "sampler_stopped");
    const auto engine_warnings = archive.engine_warnings.json([](std::uint64_t number) {
        return pfh::detail::Json::number(std::to_string(number));
    });
    auto read_first = pfh::detail::array_json();
    add_read_first(engine_warnings, read_first);
    std::ostringstream out;
    out << "{\n"
        << "  \"schema_version\": 1,\n";
    if (!read_first.items.empty())
        out << "  \"read_first\": " << pfh::detail::dump_json(read_first) << ",\n";
    out << "  \"space_hash_version\": " << pfh::detail::space_hash_version << ",\n"
        << "  \"space_hash\": \"" << options.space_hash << "\",\n"
        << "  \"space\": " << *options.space_json << ",\n"
        << "  \"pineforge_hpo_version\": \"" << PINEFORGE_HPO_VERSION << "\",\n"
        << "  \"sampler_implementation\": \"" << sampler_implementation << "\",\n";
    std::string runtime;
    const auto applied_runtime = [&runtime](const std::string& name, const std::string& json) {
        runtime += (runtime.empty() ? "\"" : ", \"") + name + "\": " + json;
    };
    if (options.context_selector) {
        const auto& catalogue = options.context_selector->catalogue();
        out << "  \"dataset_id\": null,\n  \"dataset_ids\": [";
        std::size_t index = 0;
        for (const auto& context : catalogue.contexts()) {
            if (index++)
                out << ", ";
            out << '"' << json_escape(context.identity.id) << '"';
        }
        out << "],\n  \"data_context_sha256\": \"" << catalogue.data_context_sha256() << "\",\n";
        applied_runtime("data_context", catalogue.canonical_descriptor());
    }
    if (options.symbol_feeds_record)
        applied_runtime("symbol_feeds", pfh::detail::dump_json(*options.symbol_feeds_record));
    if (options.trade_start_ms)
        applied_runtime("trade_start_ms", std::to_string(*options.trade_start_ms));
    if (options.window)
        applied_runtime("window",
                        "{\"start_ms\": " + std::to_string(options.window->start_ms) +
                            ", \"end_ms\": " + std::to_string(options.window->end_ms) + "}");
    if (!runtime.empty())
        out << "  \"applied_runtime\": {" << runtime << "},\n";
    if (options.symbol_feeds_record)
        out << "  \"runtime_sha256\": \""
            << pfh::detail::symbol_feeds_identity(&*options.symbol_feeds_record) << "\",\n";
    out
        << "  \"ok\": " << (archive.best_trial_id ? "true" : "false") << ",\n"
        << "  \"artifact_key\": \"" << json_escape(options.artifact_key) << "\",\n";
    if (options.strategies.kind == pfh::detail::Json::Kind::Array)
        out << "  \"strategies\": " << pfh::detail::dump_json(options.strategies) << ",\n";
    if (options.scoring_identity.kind == pfh::detail::Json::Kind::Object)
        out << "  \"scoring_identity\": " << pfh::detail::dump_json(options.scoring_identity)
            << ",\n";
    out
        << "  \"sampler\": \"" << json_escape(options.sampler) << "\",\n"
        << "  \"candidate_policy\": \"" << pfh::candidate_policy_name(options.candidate_policy)
        << "\",\n"
        << "  \"candidate_policy_implementation\": \""
        << (options.candidate_policy == pfh::CandidatePolicy::SamplerDefault
                ? "sampler_default"
                : "pineforge_finite_space_v1")
        << "\",\n"
        << "  \"seed\": " << options.seed << ",\n"
        << "  \"tpe_history_switch\": "
        << (options.sampler == "tpe" && options.tpe_config.history_switch
                ? std::to_string(*options.tpe_config.history_switch) : "null")
        << ",\n"
        << "  \"sampler_config\": ";
    if (options.sampler == "tpe") {
        out << "{\"startup_trials\": " << options.tpe_config.startup_trials
            << ", \"history_switch\": "
            << (options.tpe_config.history_switch
                    ? std::to_string(*options.tpe_config.history_switch) : "null")
            << ", \"scale_ei_candidates\": " << options.tpe_config.scale_ei_candidates
            << ", \"bad_reservoir_size\": " << options.tpe_config.bad_reservoir_size
            << ", \"ei_candidates\": " << options.tpe_config.ei_candidates
            << ", \"max_threads\": " << options.tpe_config.max_threads
            << ", \"gamma_fraction\": " << json_number(options.tpe_config.gamma_fraction)
            << ", \"gamma_cap\": " << options.tpe_config.gamma_cap
            << ", \"prior_weight\": " << json_number(options.tpe_config.prior_weight)
            << ", \"constant_liar\": " << (options.tpe_config.constant_liar ? "true" : "false")
            << "},\n";
    } else {
        out << "{},\n";
    }
    out << "  \"direction\": \""
        << (options.direction == Direction::kMaximize ? "maximize" : "minimize") << "\",\n";
    if (options.schedule == "rolling") {
        // A rolling result is not byte-replayable, so it names its own replay contract and
        // reports batch_size and batch_lag as null (the schedule has neither). The completion
        // log goes next to the contract fields and is written whatever trials_out says.
        out << "  \"batch_size\": null,\n  \"batch_lag\": null,\n"
            << "  \"replay_contract\": \"rolling_completion_v1\",\n"
            << "  \"continuation_contract\": \"rolling_completion_v1\",\n";
        auto [order, completed_before] = rolling_log
            ? rolling_log->snapshot()
            : std::pair<std::vector<std::uint64_t>, std::vector<std::uint64_t>>{};
        out << "  \"completion_order\": [";
        for (std::size_t index = 0; index < order.size(); ++index) {
            if (index)
                out << ", ";
            out << order[index];
        }
        out << "],\n  \"completed_before\": [";
        for (std::size_t index = 0; index < completed_before.size(); ++index) {
            if (index)
                out << ", ";
            out << completed_before[index];
        }
        out << "],\n";
    } else {
        out << "  \"batch_size\": " << (options.batch_size ? options.batch_size : options.workers)
            << ",\n  \"batch_lag\": " << options.batch_lag
            << ",\n  \"replay_contract\": \""
            << "ordered_batches_v1"
            << "\",\n  \"continuation_contract\": \""
            << (options.sampler == "tpe" ? "sampler_checkpoint_v2" : "ordered_batches_v1")
            << "\",\n";
    }
    out << "  \"pruner\": \"" << options.pruner_name << "\",\n"
        << "  \"pruner_eta\": " << options.pruner_eta << ",\n"
        << "  \"pruner_rungs\": [";
    for (std::size_t rung = 0; rung < options.pruner_rungs.size(); ++rung) {
        if (rung)
            out << ", ";
        out << json_number(options.pruner_rungs[rung]);
    }
    out << "],\n"
        << "  \"search_space_finite\": " << (finite_space ? "true" : "false") << ",\n"
        << "  \"search_space_cardinality_overflow\": "
        << (finite_space && !finite_cardinality ? "true" : "false") << ",\n"
        << "  \"search_space_cardinality\": ";
    if (finite_cardinality)
        out << *finite_cardinality;
    else
        out << "null";
    out << ",\n  \"trials_requested\": " << trials_requested << ",\n"
        << "  \"trials_completed\": " << trials_completed << ",\n";
    if (archive.out_of_room) {
        out << "  \"trials_out_of_room\": " << archive.out_of_room << ",\n"
            << "  \"out_of_room_trial_ids\": ";
        auto ids = archive.out_of_room_ids;
        std::sort(ids.begin(), ids.end());
        const char* separator = "[";
        for (const auto id : ids) {
            out << separator << id;
            separator = ", ";
        }
        out << "],\n";
    }
    if (!engine_warnings.items.empty())
        out << "  \"engine_warnings\": " << pfh::detail::dump_json(engine_warnings) << ",\n";
    out << "  \"unique_candidates_attempted\": ";
    if (unique_candidates)
        out << *unique_candidates;
    else
        out << "null";
    out << ",\n  \"duplicate_proposals_skipped\": " << duplicate_proposals_skipped
        << ",\n  \"remaining_candidates\": ";
    if (finite_cardinality && unique_candidates)
        out << (*finite_cardinality - *unique_candidates);
    else
        out << "null";
    out << ",\n  \"search_space_exhausted\": " << (search_space_exhausted ? "true" : "false")
        << ",\n"
        << "  \"stop_reason\": \"" << stop_reason << "\",\n"
        << "  \"full_parameter_coverage\": " << (full_parameter_coverage ? "true" : "false")
        << ",\n"
        << "  \"exhaustive_equivalent\": " << (exhaustive_equivalent ? "true" : "false") << ",\n"
        << "  \"best_trial_id\": ";
    if (archive.best_trial_id)
        out << *archive.best_trial_id;
    else
        out << "null";
    out << ",\n  \"best_value\": ";
    if (archive.best_value) {
        out << json_number(*archive.best_value);
    } else {
        out << "null";
    }
    out << ",\n  \"trials\": [\n";

    pfh::detail::ResultDocument document;
    if (auto* spool = archive.spool()) {
        spool->seal(archive.added);
        document.trials = spool;
        document.before_trials = out.str();
        out.str(std::string{});
    } else {
        for (std::size_t i = 0; options.trials_out != "none" && i < trials.size(); ++i) {
            out << "    " << render_trial(trials[i]);
            if (i + 1 != trials.size())
                out << ',';
            out << '\n';
        }
    }
    out << "  ]";
    if (options.trials_out != "all") {
        out << ",\n  \"summary\": {\"counts_by_status\": {";
        std::size_t count_index = 0;
        for (const auto& [status, count] : archive.counts) {
            if (count_index++)
                out << ',';
            out << '"' << json_escape(status) << "\":" << count;
        }
        out << "},\"best_k\":[";
        for (std::size_t index = 0; index < trials.size(); ++index) {
            if (index)
                out << ',';
            out << render_trial(trials[index]);
        }
        out << "],\"space_coverage\":{\"search_space_finite\":"
            << (finite_space ? "true" : "false")
            << ",\"search_space_cardinality_overflow\":"
            << (finite_space && !finite_cardinality ? "true" : "false")
            << ",\"search_space_cardinality\":"
            << (finite_cardinality ? std::to_string(*finite_cardinality) : "null")
            << ",\"unique_candidates_attempted\":"
            << (unique_candidates ? std::to_string(*unique_candidates) : "null")
            << ",\"full_parameter_coverage\":" << (full_parameter_coverage ? "true" : "false")
            << ",\"exhaustive_equivalent\":" << (exhaustive_equivalent ? "true" : "false")
            << "}}";
    }
    if (!options.tpe_sampler_state.empty())
        out << ",\n  \"tpe_sampler_state\": \"" << json_escape(options.tpe_sampler_state) << "\"";
    const auto parent_identity_json = options.parent_numeric_build_identity.empty() ? "null" :
        "\"" + json_escape(options.parent_numeric_build_identity) + "\"";
    if (!options.numeric_build_identity.empty())
        out << ",\n  \"numeric_build_identity\": \"" << json_escape(options.numeric_build_identity)
            << "\",\n  \"parent_numeric_build_identity\": " << parent_identity_json;
    if (options.warm_history) {
        const auto& warm = *options.warm_history;
        out << ",\n  \"warm_start\": {\"source_sha256\":\"" << warm.source_digest()
            << "\",\"trials\":" << warm.size()
            << ",\"completed\":" << warm.completed << ",\"feasible\":" << warm.feasible
            << ",\"space_hash\":\"" << options.space_hash << "\"";
        if (!options.numeric_build_identity.empty())
            out << ",\"numeric_build_identity\":\"" << json_escape(options.numeric_build_identity)
                << "\",\"parent_numeric_build_identity\":" << parent_identity_json;
        out << '}';
        if (options.sampler == "tpe")
            out << ",\n  \"warm_start_model\":\""
                << (options.tpe_warm_restored ? "restored_sampler_state" : "rebuilt_history")
                << "\"";
        if (options.sampler == "tpe" && !options.tpe_warm_restored &&
            !options.parent_numeric_build_identity.empty() &&
            options.parent_numeric_build_identity != options.numeric_build_identity) {
            out << ",\n  \"warm_start_reason\":\"TPE numerical algorithm or build identity "
                   "changed; "
                << "rebuilt from objective history without importing the old sampler state "
                << "(v0.8.0 checkpoints are not bitwise continuations)\"";
        }
        if (options.trials_out == "all") {
            out << ",\n  \"warm_start_trials\": [";
            document.before_parents = out.str();
            out.str(std::string{});
            document.parents = warm.size();
            document.parent_row = [trials = warm.trials, row_space = options.row_space,
                                   space_hash = options.space_hash](std::uint64_t index) {
                auto record = trials->record(index);
                if (row_space != RowSpace::kFull) {
                    record.members.erase("space");
                    if (row_space == RowSpace::kHash) {
                        record.members["space_hash_version"] = pfh::detail::Json::number(
                            std::to_string(pfh::detail::space_hash_version));
                        record.members["space_hash"] = pfh::detail::Json::string(space_hash);
                    } else {
                        record.members.erase("space_hash_version");
                        record.members.erase("space_hash");
                    }
                }
                return pfh::detail::dump_json(record);
            };
            out << ']';
        }
    }
    out << ",\n  \"trials_out\":\"" << options.trials_out << "\",\n"
        << "  \"best_k\":" << options.best_k;
    if (early_stop.enabled()) {
        const auto id = [](const std::optional<std::uint64_t>& trial_id) {
            return trial_id ? std::to_string(*trial_id) : std::string("null");
        };
        out << ",\n  \"early_stop\": {\"patience_trials\": " << early_stop.patience_trials
            << ", \"trigger_trial_id\": " << id(early_stop.trigger_trial_id)
            << ", \"drained_through_trial_id\": " << id(early_stop.drained_through_trial_id)
            << ", \"reference_scope\": \"" << (options.study_dir.empty() ? "part" : "study")
            << '"';
        if (early_stop.fail_fast)
            out << ", \"failed_trial_id\": " << id(early_stop.failed_trial_id);
        out << '}';
    }
    if (options.return_stats_bar || options.return_stats_monthly) {
        // An empty identity is never a valid return_stats result. Admission refuses an unbound
        // build before any trial, so this guard is unreachable in a correct run; it keeps the
        // invariant local to the place that writes the object.
        if (!pfh::return_stats_identity_bound() ||
            pfh::return_stats_numeric_build_identity().empty())
            throw pfh::TypedHpoError<std::logic_error>(
                "hpo_invariant", {}, "return statistics need a bound build identity");
        // One object per result, with the statistics' own build identity on every sampler path.
        // It is not the TPE checkpoint identity above and never derived from it.
        out << ",\n  \"return_stats\": {\"contract\": \""
            << json_escape(std::string(pfh::kReturnStatsContract)) << "\", \"series\": [";
        if (options.return_stats_bar)
            out << "\"bar\"";
        if (options.return_stats_monthly)
            out << (options.return_stats_bar ? ", " : "") << "\"monthly\"";
        out << "], \"chart_timezone\": \"" << json_escape(options.chart_timezone)
            << "\", \"risk_free_annual\": " << json_number(pfh::kReturnStatsRiskFreeAnnual)
            << ", \"numeric_build_identity\": \""
            << json_escape(std::string(pfh::return_stats_numeric_build_identity())) << "\"}";
    }
    if (block_layout) {
        if (!pfh::return_stats_identity_bound() ||
            pfh::return_stats_numeric_build_identity().empty())
            throw pfh::TypedHpoError<std::logic_error>(
                "hpo_invariant", {}, "return blocks need a bound build identity");
        out << ",\n  \"return_blocks\": {\"contract\": \""
            << json_escape(std::string(pfh::kReturnBlocksContract)) << "\", \"series\": \"bar\""
            << ", \"S\": " << block_layout->blocks << ", \"K\": " << block_layout->intervals
            << ", \"n_b\": ";
        render_integer_array(out, block_layout->n_b);
        out << ", \"boundary_time_ms\": ";
        render_integer_array(out, block_layout->boundary_time_ms);
        out << ", \"numeric_build_identity\": \""
            << json_escape(std::string(pfh::return_stats_numeric_build_identity())) << "\"}";
    }
    if (options.sobol_descriptor && archive.sobol_part()) {
        out << ",\n  \"sobol\": "
            << pfh::detail::render_sobol_block(
                   *options.sobol_descriptor,
                   archive.sobol_part()->summary(options.sobol_first_index,
                                                 options.sobol_parent_exact));
        if (!options.sobol_builds.items.empty()) {
            const auto builds = pfh::detail::dump_json(options.sobol_builds);
            out << ",\n  \"sobol_builds\": " << builds
                << ",\n  \"sobol_builds_sha256\": \"" << pfh::detail::sha256(builds) << "\"";
        }
    }
    if (options.candidate_list && archive.coverage())
        out << ",\n  \"candidate_list\": "
            << pfh::detail::candidate_list_json(*options.candidate_list, *archive.coverage());
    out << "\n}\n";
    document.end = out.str();
    return document;
}

void write_result_file(const Options& options, const pfh::detail::ResultDocument& json) {
    if (!options.output.empty()) {
        std::ofstream output(options.output, std::ios::binary | std::ios::trunc);
        if (!output)
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_output_io_failed", {}, "cannot open output file: " + options.output.string());
        json.write(output);
        output.flush();
        output.close();
        if (!output)
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_output_io_failed", {},
                "failed writing output file: " + options.output.string());
    }
}

void publish_result(const pfh::detail::ResultDocument& json) {
    // A later read/write failure may leave a partial document. Never append a second JSON
    // document to bytes already published; the caller still reports the failure on stderr.
    result_publication_started.store(true);
    json.write(std::cout);
    std::cout.flush();
    if (!std::cout)
        throw pfh::TypedHpoError<std::runtime_error>("hpo_output_io_failed", {},
                                                     "failed writing result JSON to stdout");
}

void write_results(const Options& options, const pfh::detail::ResultDocument& json) {
    write_result_file(options, json);
    publish_result(json);
}

pfh::detail::ResultDocument append_process_failure(pfh::detail::ResultDocument json,
                                                  std::exception_ptr failure,
                                                  std::int32_t exit_code) {
    if (failure) {
        try {
            std::rethrow_exception(failure);
        } catch (const std::exception& error) {
            json.end.insert(json.end.rfind('}'), ",\"failure\":" +
                pfh::detail::failure_json(error, exit_code));
        }
    }
    return json;
}

void print_process_failure(std::exception_ptr failure) {
    if (failure) {
        try {
            std::rethrow_exception(failure);
        } catch (const std::exception& error) {
            say(error.what());
        }
    }
}

void validate_search_input_kinds(const Options& options) {
    const bool required = std::any_of(options.dimensions.begin(), options.dimensions.end(),
        [](const auto& dimension) {
            const auto* categorical = std::get_if<pfh::CategoricalDimension>(&dimension);
            return categorical && std::any_of(categorical->choices().begin(),
                categorical->choices().end(), [](const auto& choice) {
                    return std::holds_alternative<std::string>(choice);
                });
        });
    const auto manifest_path = options.strategy.parent_path() / "manifest.json";
    std::optional<pfh::detail::Json> manifest;
    try {
        manifest = pfh::detail::parse_json(pfh::detail::read_document(manifest_path),
                                         256 * 1024 * 1024);
        if (manifest->kind != pfh::detail::Json::Kind::Object)
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_study_spec_invalid", {{"reason", "study"}}, "expected an object");
        const auto* inputs = manifest->find("inputs");
        if (!inputs || inputs->kind != pfh::detail::Json::Kind::Array)
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_study_spec_invalid", {{"reason", "input"}}, "missing input metadata");
    } catch (const std::exception& error) {
        if (!required)
            return;
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "input_symbol"}},
            manifest_path.string() +
                ": cannot rule out input.symbol "
                "(D7): " +
                error.what() + "; engine/codegen >= 1.1.0 metadata is required");
    }
    const auto* kind_schema = manifest->find("input_kind_schema");
    const bool symbol_kinds = (kind_schema && kind_schema->kind == pfh::detail::Json::Kind::Number &&
                               kind_schema->value == "1");
    std::string codegen_version = "unknown";
    try {
        codegen_version = pfh::detail::field(pfh::detail::field(pfh::detail::field(
            *manifest, "request_identity"), "codegen"), "version").text();
    } catch (const std::exception&) {
    }
    const std::regex version_pattern(
        R"(^\s*[vV]?([0-9]+)(?:\.([0-9]+))?(?:\.([0-9]+))?([-+a-zA-Z.].*)?\s*$)");
    std::smatch version_match;
    const bool known_version = std::regex_match(codegen_version, version_match, version_pattern);
    const auto version_component = [&](unsigned index) {
        return known_version && version_match[index].matched ?
            std::stoull(version_match[index].str()) : 0ULL;
    };
    const auto codegen_major = version_component(1);
    const auto codegen_minor = version_component(2);
    const auto codegen_patch = version_component(3);
    const std::string version_suffix = known_version ? version_match[4].str() : "";
    const bool initial_prerelease = known_version && codegen_major == 1 &&
        codegen_minor == 1 && codegen_patch == 0 &&
        (version_suffix.find('-') == 0 || version_suffix.find('a') == 0 ||
         version_suffix.find('b') == 0 || version_suffix.find("rc") == 0 ||
         version_suffix.find("dev") == 0 || version_suffix.find(".dev") == 0);
    if (symbol_kinds && known_version &&
        (codegen_major < 1 || (codegen_major == 1 && codegen_minor < 1) || initial_prerelease)) {
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "input"}},
            "input_kind_schema: 1 contradicts recorded codegen version " + codegen_version +
                "; codegen >= 1.1.0 is required");
    }
    const auto provenance_path = options.strategy.parent_path() / "provenance.json";
    if (std::filesystem::is_regular_file(provenance_path)) {
        const auto provenance = pfh::detail::parse_json(
            pfh::detail::read_document(provenance_path), 256 * 1024 * 1024);
        for (const std::string field : {"input_kind_schema", "plugin_sha256", "artifact_key"}) {
            const auto* recorded = manifest->find(field);
            const auto* verified = provenance.find(field);
            if ((recorded == nullptr) != (verified == nullptr) ||
                (recorded && (recorded->kind != verified->kind ||
                              recorded->value != verified->value))) {
                throw pfh::TypedHpoError<std::invalid_argument>(
                    "hpo_study_spec_invalid", {{"reason", "artifact_metadata"}},
                    "artifact manifest disagrees with provenance: " + field);
            }
        }
        const auto* identity = provenance.find("request_identity");
        const auto* codegen = identity ? identity->find("codegen") : nullptr;
        const auto* version = codegen ? codegen->find("version") : nullptr;
        if (version && version->text() != codegen_version)
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "artifact_metadata"}},
                "artifact codegen version disagrees with provenance");
    }
    for (const auto& dimension : options.dimensions) {
        const auto* categorical = std::get_if<pfh::CategoricalDimension>(&dimension);
        const bool needs_kind = categorical && std::any_of(categorical->choices().begin(),
            categorical->choices().end(), [](const auto& choice) {
                return std::holds_alternative<std::string>(choice);
            });
        const pfh::detail::Json* selected = nullptr;
        for (const auto& input : manifest->find("inputs")->items) {
            if (input.kind != pfh::detail::Json::Kind::Object)
                continue;
            const auto* title = input.find("title");
            if (title && title->value == pfh::dimension_name(dimension)) {
                if (selected)
                    throw pfh::TypedHpoError<std::invalid_argument>(
                        "hpo_study_spec_invalid", {{"reason", "input"}},
                        manifest_path.string() + ": duplicate input " + title->value +
                            " used by search dimension");
                selected = &input;
            }
        }
        const auto* type = selected ? selected->find("type") : nullptr;
        const auto* kind = selected ? selected->find("kind") : nullptr;
        if (type && type->value == "string" && !symbol_kinds)
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "input_symbol"}},
                manifest_path.string() + ": cannot rule out input.symbol '" +
                    std::string(pfh::dimension_name(dimension)) +
                    "' (D7); manifest not stamped kind-capable by pineforge-hpo's builder; "
                    "rebuild the artifact with pineforge-hpo >= 0.8.0 and codegen >= 1.1.0; "
                    "codegen version " +
                    codegen_version);
        if ((kind && kind->value == "symbol") || (type && type->value == "symbol"))
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "input_symbol"}},
                "HPO over input.symbol '" + std::string(pfh::dimension_name(dimension)) +
                    "' is refused (D7); "
                    "only fixed other-symbol reads are supported");
        const bool ordinary_string = kind && kind->kind == pfh::detail::Json::Kind::String &&
            (kind->value == "string" || kind->value == "color" || kind->value == "timeframe" ||
             kind->value == "session" || kind->value == "text_area");
        const bool unknown_kind = kind && kind->kind != pfh::detail::Json::Kind::Null &&
                                  !ordinary_string;
        if (needs_kind && (!type || type->kind != pfh::detail::Json::Kind::String))
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "input"}},
                manifest_path.string() + ": missing input type for " +
                    std::string(pfh::dimension_name(dimension)));
        if (needs_kind && type->value != "int" && type->value != "float" &&
            type->value != "bool" && type->value != "string" &&
            type->value != "source" && type->value != "enum" && type->value != "color")
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "input"}},
                "search_space." + std::string(pfh::dimension_name(dimension)) +
                    ".choices[0] is incompatible with Pine input type '" + type->value + "'");
        if (type && type->value == "string" && unknown_kind)
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "input_symbol"}},
                manifest_path.string() + ": cannot rule out input.symbol '" +
                    std::string(pfh::dimension_name(dimension)) +
                    "' (D7); unrecognized input kind" + "; codegen version " + codegen_version);
    }
}

// The Sobol numeric build identity of a floating-point space (contract N11, prefix
// portable-sobol-v1), required before any plugin, dataset or trial work. The order of the
// refusals is the identity function's own and is deliberately not repeated here: it checks the
// portable environment first (hpo_portable_math_unavailable), then refuses an unbound build with
// hpo_toolchain_unavailable (reason native_runner) naming the exact unbound reason, and only then
// returns the string. Discrete-only Sobol spaces and every other sampler never reach this
// function. An empty string can never be published as a numeric identity.
std::string require_sobol_numeric_identity() {
    std::string identity = pfh::sobol_numeric_build_identity();
    if (identity.empty() || identity.rfind("portable-sobol-v1;", 0) != 0)
        throw pfh::TypedHpoError<std::logic_error>(
            "hpo_invariant", {}, "the Sobol numeric build identity is malformed");
    return identity;
}

// Two outputs can name the same file before it exists, even via a dangling link.
std::filesystem::path destination_name(std::filesystem::path path) {
    std::error_code error;
    for (unsigned link = 0; link < 40 && std::filesystem::is_symlink(path, error); ++link) {
        const auto target = std::filesystem::read_symlink(path, error);
        if (error)
            break;
        path = path.parent_path() / target;
    }
    const auto absolute = std::filesystem::absolute(path);
    const auto resolved = std::filesystem::weakly_canonical(absolute, error);
    return error ? absolute.lexically_normal() : resolved;
}

bool same_dataset_file(const std::filesystem::path& input,
                       const std::filesystem::path& output) {
    struct stat input_status {};
    struct stat output_status {};
    const bool input_exists = ::stat(input.c_str(), &input_status) == 0;
    const bool output_exists = ::stat(output.c_str(), &output_status) == 0;
    if (input_exists && output_exists) {
        return input_status.st_dev == output_status.st_dev &&
               input_status.st_ino == output_status.st_ino;
    }
    return destination_name(input) == destination_name(output);
}

class OutputFiles {
public:
    void add(const std::string& option, const std::filesystem::path& path) {
        if (path.empty())
            return;
        const auto key = identity(path);
        if (!key)
            return;
        const auto [entry, added] = files_.emplace(*key, option + " " + path.string());
        if (!added)
            usage_error(option + " " + path.string() + " and " + entry->second +
                        " name the same file; give different names");
    }

    void reserve_folder(const std::filesystem::path& path) { study_ = path; }

    void protect(const std::filesystem::path& input, const char* role) const {
        if (input.empty() || files_.empty())
            return;
        const auto key = identity(input);
        if (!key)
            return;
        if (!study_.empty() && pfh::study::is_own_file(study_, input))
            usage_error("--study-dir " + study_.string() + " would replace this study's " +
                        role + " " + input.string() + "; give another name");
        const auto found = files_.find(*key);
        if (found != files_.end())
            usage_error(found->second + " is this study's " + role + " (" + input.string() +
                        "); give another name");
    }

    pfh::detail::RequestFeedLimits feed_limits() const {
        pfh::detail::RequestFeedLimits limits;
        limits.check_input = [this](const auto& path) { protect(path, "input file"); };
        return limits;
    }

private:
    static std::optional<std::string> identity(const std::filesystem::path& path) {
        struct stat status {};
        if (::stat(path.c_str(), &status) != 0) {
            const auto resolved = destination_name(path);
            if (::stat(resolved.c_str(), &status) != 0)
                return resolved.string();
        }
        if (!S_ISREG(status.st_mode) && !S_ISDIR(status.st_mode))
            return std::nullopt;
        return std::to_string(status.st_dev) + ":" + std::to_string(status.st_ino);
    }

    std::filesystem::path study_;
    std::map<std::string, std::string> files_;
};

OutputFiles run_outputs(const Options& options) {
    OutputFiles files;
    files.add("--output", options.output);
    files.add("--trials-file", options.trials_file);
    files.add("--scheduler-stats", options.scheduler_stats);
    if (!options.study_dir.empty()) {
        const std::pair<const char*, const std::filesystem::path*> outputs[] = {
            {"--output", &options.output}, {"--trials-file", &options.trials_file},
            {"--scheduler-stats", &options.scheduler_stats},
        };
        for (const auto& [option, path] : outputs) {
            if (path->empty())
                continue;
            // The folder and the checkpoint may both be new. Compare their
            // intended names as well as checking links to existing files.
            const auto target = destination_name(*path);
            if (same_dataset_file(options.study_dir, target) ||
                (pfh::study::reserved_name(target.filename().string()) &&
                 same_dataset_file(options.study_dir / target.filename(), target)) ||
                pfh::study::is_own_file(options.study_dir, *path))
                throw pfh::TypedHpoError<std::invalid_argument>(
                    "hpo_cli_usage", {}, std::string(option) +
                    " must not name a file of the study itself: " + path->string());
        }
        files.add("--study-dir", options.study_dir / "study.json");
        files.add("--study-dir", options.study_dir / "study.json.tmp");
        files.reserve_folder(options.study_dir);
    }
    if (!options.walk_directory.empty()) {
        files.add("--output-dir", options.walk_directory / "walk-forward.json");
        files.add("--output-dir", options.walk_directory / ".walk-forward.json.new");
        for (const auto& mode : options.walk_modes) {
            const auto directory = options.walk_directory / mode;
            files.add("--output-dir", directory / "curve.jsonl");
            files.add("--output-dir", directory / "trades.jsonl");
            std::error_code error;
            std::filesystem::directory_iterator window(directory, error);
            for (; !error && window != std::filesystem::directory_iterator(); window.increment(error)) {
                const auto name = window->path().filename().string();
                if (name.size() < 11 || name.compare(0, 7, "window-") != 0 ||
                    name.find_first_not_of("0123456789", 7) != std::string::npos)
                    continue;
                for (const auto* item : {"study.json", "trials.jsonl", "test.json", ".test.json.new"})
                    files.add("--output-dir", window->path() / item);
            }
        }
        files.protect(options.walk_planner, "window planner");
    }
#ifdef PINEFORGE_HPO_PROOF_CURVES
    files.add("--proof-curves", options.proof_curves);
#endif
    files.protect(options.ohlcv, "price file");
    files.protect(options.ohlcv_bin, "binary price file");
    if (!options.ohlcv_bin.empty())
        files.protect(options.ohlcv_bin.string() + ".json", "price file sidecar");
    files.protect(options.strategy, "compiled strategy");
    if (!options.strategy.empty()) {
        files.protect(options.strategy.parent_path() / "manifest.json", "strategy manifest");
        files.protect(options.strategy.parent_path() / "provenance.json", "strategy provenance");
    }
    files.protect(options.aux_security_path, "finer price file");
    files.protect(options.syminfo, "market file");
    files.protect(options.session_calendar, "session calendar");
    files.protect(options.candidates, "candidate list");
    files.protect(options.symbol_feeds_path, "market index");
    files.protect(options.symbol_feeds_spec, "study file");
    // Only an all-trials result can retain the rows it replaces. Folder
    // continuations publish their new part, not the parent's full history.
    if (!options.warm_start.empty()) {
        std::error_code error;
        const bool parent_result = !options.output.empty() && options.study_dir.empty() &&
            options.trials_out == "all" && std::filesystem::is_regular_file(options.warm_start, error) &&
            same_dataset_file(options.output, options.warm_start);
        if (!parent_result || pfh::detail::binary_warm_file(options.warm_start))
            files.protect(options.warm_start, "--warm-start history");
    }
    return files;
}

// Whether the run writes one of its own files over this one.
bool overwrites(const Options& options, const std::filesystem::path& path) {
    const auto same = [&](const std::filesystem::path& output) {
        return !output.empty() && same_dataset_file(path, output);
    };
    return same(options.trials_file) || same(options.output) || same(options.scheduler_stats);
}

// The figures of a trial are those of its window. So a search can't learn from older trials with
// another one, and a grid can't leave their points out.
std::string window_difference(const pfh::detail::WarmHistory& history,
                              const std::optional<pfh::TimeWindow>& window) {
    const auto from_to = [](std::int64_t start_ms, std::int64_t end_ms) {
        return "the window from " + std::to_string(start_ms) + " to " + std::to_string(end_ms);
    };
    const std::string none = "no window";
    const auto theirs =
        history.window ? from_to(history.window->first, history.window->second) : none;
    const auto ours = window ? from_to(window->start_ms, window->end_ms) : none;
    if (!history.tells_window || theirs == ours)
        return {};
    return "the older trials had " + theirs + " and this run has " + ours;
}

void require_same_scoring(const Options& options) {
    if (!options.warm_history)
        return;
    const auto& history = *options.warm_history;
    const auto window = window_difference(history, options.window);
    std::set<std::string> differences;
    if (!window.empty())
        differences.insert("window");
    if (history.scoring_identity) {
        const auto& previous = *history.scoring_identity;
        const auto& current = options.scoring_identity;
        if (previous.kind != pfh::detail::Json::Kind::Object || current.members.empty())
            throw pfh::detail::WarmStartError("invalid scoring_identity in the older result");
        for (const auto& [name, value] : current.members) {
            const auto* older = previous.find(name);
            if (!older || pfh::detail::dump_json(*older) != pfh::detail::dump_json(value))
                differences.insert(name);
        }
        for (const auto& member : previous.members)
            if (!current.find(member.first))
                differences.insert("scoring_identity");
    }
    if (options.warm_feeds_differ && !differences.count("finer_bars"))
        differences.insert("symbol_feeds");
    if (differences.empty())
        return;
    std::string message = "the older trials differ in ";
    for (const auto& name : differences) {
        if (name != *differences.begin())
            message += ", ";
        message += name == "chart_bars" ? "the price file" : name;
    }
    if (!window.empty())
        message += "; " + window;
    if (options.warm_feeds_differ)
        message += "; symbol feeds differ from parent";
    message += "; begin a new study";
    if (options.sampler != "sobol") {
        message += ", or give --warm-start the older rows alone (a trials file) only if "
                   "you know the scores belong together";
        if (options.warm_feeds_differ)
            message += " and the recorded feeds match";
    }
    throw pfh::detail::WarmStartError(message);
}

void record_scoring(Options& options, const pfh::detail::Json& settings) {
    options.scoring_identity = pfh::study::scoring_identity(settings, options.script_identity);
    require_same_scoring(options);
}

void refuse_mapped_output_aliases(
    const Options& options, const std::vector<std::filesystem::path>& inputs) {
    const std::pair<const char*, const std::filesystem::path*> outputs[] = {
        {"--trials-file", &options.trials_file},
        {"--output", &options.output},
        {"--scheduler-stats", &options.scheduler_stats},
    };
    for (const auto& output : outputs) {
        if (output.second->empty())
            continue;
        for (const auto& input : inputs) {
            if (same_dataset_file(input, *output.second))
                usage_error(std::string(output.first) +
                            " must not name --ohlcv-bin or its sidecar: " +
                            output.second->string());
        }
    }
}

void refuse_mapped_output_aliases(const Options& options) {
    if (!options.ohlcv_bin.empty())
        refuse_mapped_output_aliases(
            options, {options.ohlcv_bin, options.ohlcv_bin.string() + ".json"});
}

std::filesystem::path study_output_identity(const std::filesystem::path& path) {
    if (path.native().find('\0') != std::string::npos)
        usage_error("study output paths must not contain NUL");
    std::error_code error;
    const auto absolute = std::filesystem::absolute(path, error);
    if (error)
        throw pfh::TypedHpoError<std::runtime_error>(
            "hpo_output_io_failed", {}, "cannot resolve study output: " + path.string());
    const auto identity = std::filesystem::weakly_canonical(absolute, error);
    if (error)
        throw pfh::TypedHpoError<std::runtime_error>(
            "hpo_output_io_failed", {}, "cannot resolve study output: " + path.string());
    return identity;
}

// Preflight every explicit destination before creating either output. Requiring fresh files
// protects all existing inputs (including indirect feed/plugin metadata) and earlier studies
// without retaining a registry. Exclusive creation also protects the interval after this check.
void validate_study_outputs(const StudyOutputs& outputs, const Options& admitted) {
    const std::filesystem::path destinations[] = {
        outputs.trials_file,
#ifdef PINEFORGE_HPO_PROOF_CURVES
        outputs.proof_curves,
#endif
    };
    const std::filesystem::path reserved[] = {
        admitted.trials_file, admitted.output, admitted.scheduler_stats, admitted.strategy,
        admitted.ohlcv, admitted.ohlcv_bin, admitted.warm_start, admitted.candidates,
        admitted.syminfo, admitted.session_calendar, admitted.symbol_feeds_path,
        admitted.symbol_feeds_spec, admitted.aux_security_path,
#ifdef PINEFORGE_HPO_PROOF_CURVES
        admitted.proof_curves,
#endif
    };
    std::vector<std::filesystem::path> identities;
    for (const auto& destination : destinations) {
        if (destination.empty())
            continue;
        const auto identity = study_output_identity(destination);
        if (std::find(identities.begin(), identities.end(), identity) != identities.end())
            usage_error("study trial/proof outputs must be distinct: " + destination.string());
        for (const auto& path : reserved) {
            if (!path.empty() &&
                (same_dataset_file(path, destination) || study_output_identity(path) == identity))
                usage_error("study output must not name an admitted path: " + destination.string());
        }
        struct stat status {};
        if (::lstat(destination.c_str(), &status) == 0)
            usage_error("study output must not overwrite an existing path: " + destination.string());
        if (errno != ENOENT)
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_output_io_failed", {}, "cannot inspect study output: " + destination.string());
        const auto parent = destination.parent_path().empty()
            ? std::filesystem::path(".") : destination.parent_path();
        if (::stat(parent.c_str(), &status) != 0 || !S_ISDIR(status.st_mode))
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_output_io_failed", {}, "invalid study output directory: " + parent.string());
        identities.push_back(identity);
    }
}

ContextSelector::ContextSelector(
    std::shared_ptr<const pfh::detail::AdmittedDataCatalogue> catalogue,
    pfh::SearchSpace space, std::string input_title,
    const ConfigurationForContext& configuration)
    : catalogue_(std::move(catalogue)), space_(std::move(space)),
      input_title_(std::move(input_title)) {
    if (!catalogue_ || !configuration)
        pfh::detail::binding_error("input_symbol", "context selector requires admitted data");
    if (input_title_ != catalogue_->chart_input_title())
        pfh::detail::binding_error("input_symbol", input_title_ + ": requires the chart binding");
    const auto* dimension = space_.find(input_title_);
    const auto* categorical = dimension ? std::get_if<pfh::CategoricalDimension>(dimension)
                                        : nullptr;
    if (!categorical)
        pfh::detail::binding_error("input_symbol", input_title_ + ": requires categorical input");
    choices_ = categorical->choices();
    const auto& admitted_choices = catalogue_->choices(input_title_);
    if (choices_.size() != admitted_choices.size())
        pfh::detail::binding_error("input_symbol", input_title_ + ": choice domain differs");
    for (std::size_t ordinal = 0; ordinal < choices_.size(); ++ordinal) {
        const auto* value = std::get_if<std::string>(&choices_[ordinal]);
        if (!value || *value != admitted_choices[ordinal])
            pfh::detail::binding_error("input_symbol", input_title_ + ": choice order differs");
        ordinal_contexts_.push_back(catalogue_->resolve(
            input_title_, pfh::detail::SymbolChoiceOrdinal{static_cast<std::uint64_t>(ordinal)}));
    }
    configurations_.reserve(catalogue_->contexts().size());
    for (const auto& context : catalogue_->contexts()) {
        auto settings = configuration(context);
        const auto& chart = context.identity;
        const auto& facts = chart.syminfo;
        const auto& info = settings.symbol_info;
        const auto& table = facts.variable_tick_size;
        const auto* requested = info ? info->variable_tick_size.get() : nullptr;
        const bool different_table = requested && (!table || requested->ticks != table->ticks ||
                                                   requested->thresholds != table->thresholds);
        if (settings.input_timeframe != chart.input_tf ||
            settings.script_timeframe != chart.script_tf ||
            settings.chart_timezone != chart.chart_timezone || !info ||
            info->mintick != facts.mintick || info->pointvalue != facts.pointvalue ||
            info->mincontract != facts.mincontract || info->timezone != facts.timezone ||
            info->session != facts.session || different_table)
            pfh::detail::binding_error(
                "backtest", "execution settings differ from admitted dataset " + chart.id);
        settings.symbol_info->variable_tick_size = table;
        configurations_.push_back(std::move(settings));
    }
}

pfh::detail::DataContextId ContextSelector::resolve(const pfh::Candidate& candidate) const {
    if (!space_.is_valid(candidate))
        pfh::detail::binding_error(
            "input_symbol", "context selection requires a complete candidate");
    const auto& value = candidate.values.at(input_title_);
    const auto found = std::find(choices_.begin(), choices_.end(), value);
    if (found == choices_.end())
        pfh::detail::binding_error("input_symbol", input_title_ + ": unknown choice");
    return ordinal_contexts_[static_cast<std::size_t>(found - choices_.begin())];
}

const pfh::BacktestConfiguration& ContextSelector::configuration(
    pfh::detail::DataContextId id) const {
    (void)catalogue_->context(id);
    return configurations_.at(static_cast<std::size_t>(id.value));
}

std::unique_ptr<pfh::study::StudyWriter> open_study_folder(Options& options);

// What the optimizer itself has to say on the prices and the market of a study. It says it before the
// first trial, and every result has it.
static void warn_of_inputs(PreparedStudy& prepared, bool ticker_of_id) {
    auto& options = prepared.options;
    auto& own = options.own_warnings;
    bool converted = false;
    const auto hear = [&](const std::string& notice, const std::string& warning) {
        converted = converted || !notice.empty();
        if (!warning.empty())
            own.times += (own.times.empty() ? "" : ",") + OwnWarnings::item(kPriceTimeUnknown, warning);
    };
    const auto& chart = *prepared.dataset;
    hear(chart.time_notice(), chart.time_warning());
    if (const auto& finer = options.aux_security_feed.bars)
        hear(finer->time_notice(), finer->time_warning());
    if (options.symbol_feeds)
        for (const auto& symbol : *options.symbol_feeds)
            for (const auto& feed : symbol.feeds)
                hear(feed.time_notice, feed.time_warning);
    options.unlike_older_trials = unlike_older_trials(converted, ticker_of_id);
    const auto& market = prepared.configuration.symbol_info;
    const bool told = market && (!market->session.empty() || !market->session_calendar.empty());
    if (!told && chart.time_warning().empty() &&
        closes_every_week(chart.data(), chart.size(),
                          pfh::detail::timeframe_seconds(options.input_timeframe)))
        own.market = OwnWarnings::item(
            kMarketHoursNotTold,
            "Nobody told this market's trading hours and days off, so days, weeks and sessions are "
            "counted as if it never closed. With them told another setting can win. Give \"session\", "
            "\"timezone\" and \"session_holidays\" in the --syminfo file.");
    prepared.warnings->say_new(own.beside({}));
}

static PreparedStudy prepare_study_inputs(
    Options options, std::unique_ptr<pfh::study::StudyWriter>* folder) {
    const auto files = run_outputs(options);
    validate_search_input_kinds(options);
    pfh::Pruner pruner(options.pruner, options.pruner_rungs, options.pruner_eta,
                       options.direction == Direction::kMinimize);
    if (options.batch_lag && options.sampler == "tpe" && !options.tpe_config.constant_liar)
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "sampler"}},
            "lag-one TPE requires constant liar enabled");
    const bool rolling = options.schedule == "rolling";
    if (rolling && (options.batch_size_given || options.batch_lag_given))
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "sampler"}},
            options.batch_size_given
                ? "--schedule rolling takes neither --batch-size nor --batch-lag; remove "
                  "--batch-size"
                : "--schedule rolling takes neither --batch-size nor --batch-lag; remove "
                  "--batch-lag");
    if (rolling && options.sampler == "tpe" && !options.tpe_config.constant_liar)
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "sampler"}},
            "rolling TPE requires constant liar enabled");
    pfh::SearchSpace space(options.dimensions);
    std::optional<std::uint64_t> finite_cardinality;
    try {
        finite_cardinality = space.finite_cardinality();
    } catch (const std::overflow_error&) {
        if (options.sampler == "grid" ||
            options.candidate_policy != pfh::CandidatePolicy::SamplerDefault)
            throw;
    }
    if (options.sampler == "grid" && !finite_cardinality.has_value()) {
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "sampler"}},
            "grid sampling requires a step on every varying real dimension");
    }
    if (options.sampler == "candidates") {
        // Whole-file admission before any symbol feed, plugin, dataset or trial work.
        auto list = pfh::detail::load_candidate_list(options.candidates, space,
                                                     options.fixed_inputs, options.output);
        // A part of a study in a folder can be shorter than what is left of the list.
        if (options.study_dir.empty()) {
            // An explicit budget must be N and N is positive, so an explicit 0 is refused; zero
            // keeps its "not given" meaning for every other sampler.
            if (options.max_trials_given && options.max_trials == 0)
                throw pfh::TypedHpoError<std::invalid_argument>(
                    "hpo_study_spec_invalid", {{"reason", "sampler"}},
                    "the trial budget (0) must be omitted or equal the candidate list length (" +
                        std::to_string(list.size()) + ")");
            pfh::detail::require_candidate_list_budget(options.max_trials, list.size());
            options.max_trials = list.size();
        }
        options.candidate_list =
            std::make_shared<const pfh::detail::CandidateList>(std::move(list));
    }
    const unsigned symbol_sources = static_cast<unsigned>(!options.symbol_feeds_path.empty()) +
        static_cast<unsigned>(!options.symbol_feeds_spec.empty());
    if (symbol_sources > 1)
        pfh::detail::symbol_feed_error("use a file or an inline index, not both");
    if (symbol_sources) {
        auto feeds = std::make_shared<const pfh::SymbolFeeds>(
            !options.symbol_feeds_spec.empty() ?
                pfh::detail::load_symbol_feeds_spec(options.symbol_feeds_spec, files.feed_limits()) :
                pfh::detail::load_symbol_feeds(options.symbol_feeds_path, files.feed_limits()));
        if (!feeds->empty())
            options.symbol_feeds = std::move(feeds);
    }
    using pfh::detail::OutputKind;
    const bool continuing = !options.warm_start.empty() && !options.output.empty() &&
                            same_dataset_file(options.output, options.warm_start);
    pfh::detail::check_output_kind(options.output, OutputKind::result, options.overwrite || continuing);
    pfh::detail::check_output_kind(options.trials_file, OutputKind::trials, options.overwrite);
    pfh::detail::check_output_kind(options.scheduler_stats, OutputKind::statistics, options.overwrite);
    if (!options.aux_security_path.empty())
        options.aux_security_feed.bars =
            std::make_shared<const pfh::Dataset>(pfh::detail::with_time_notice(pfh::Dataset::load_csv(
                options.aux_security_path, options.aux_security_feed.input_tf)));
    // The index may name another input indirectly. Open the folder only once
    // these checks have finished, but before admitting the folder's history.
    if (folder)
        *folder = open_study_folder(options);
    // A new study may have created the result directory. Check it before
    // scoring, without opening or truncating the result until publication.
    if (folder && !options.output.empty()) {
        std::error_code error;
        if (!std::filesystem::exists(options.output, error) &&
            !std::filesystem::is_directory(destination_name(options.output).parent_path(), error))
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_output_io_failed", {}, "cannot open output file: " + options.output.string());
    }
    if (options.symbol_feeds || options.aux_security_feed.bars) {
        const pfh::SymbolFeeds none;
        options.symbol_feeds_record = pfh::detail::symbol_feeds_record(
            options.symbol_feeds ? *options.symbol_feeds : none, options.aux_security_feed);
    }
    auto recorded = pfh::detail::recorded_space(space, options.objective,
        options.direction == Direction::kMaximize ? "maximize" : "minimize", options.constraints);
    if (options.symbol_feeds_record)
        recorded.members["symbol_feeds"] = *options.symbol_feeds_record;
    options.space_json = std::make_shared<const std::string>(pfh::detail::dump_json(recorded));
    // Count the exact UTF-8/escaped JSON inserted into the result and full trial rows,
    // including symbol feeds. Refuse during admission, before any trial or output is opened.
    const auto recorded_bytes = static_cast<std::uint64_t>(options.space_json->size());
    if (options.max_recorded_space_bytes && *options.max_recorded_space_bytes == 0) {
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        options.max_recorded_space_bytes =
            recorded_bytes > maximum / 2 ? maximum : recorded_bytes * 2;
    }
    if (options.max_recorded_space_bytes && recorded_bytes > *options.max_recorded_space_bytes)
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_recorded_space_too_large",
            {{"actual_bytes", recorded_bytes}, {"max_bytes", *options.max_recorded_space_bytes}},
            "recorded space is " + std::to_string(recorded_bytes) + " bytes, exceeding " +
                "--max-recorded-space-bytes " +
                std::to_string(*options.max_recorded_space_bytes) +
                "; raise the bound or select unlimited");
    options.space_hash = pfh::detail::space_hash(recorded);
    if (options.sampler == "sobol") {
        // Everything that can be refused without a plugin, a dataset or a trial is refused here:
        // the column ceiling, unrepresentable counts and log-integer limits (the sampler's
        // constructor), then, for a floating-point space, the bound numeric identity, and last the
        // descriptor whose identity hash covers the space, the columns and that numeric identity.
        const auto scramble = *pfh::detail::sobol_scramble_from_name(options.sobol_scramble);
        const pfh::SobolSampler probe(space, options.seed, scramble, 0, options.max_trials);
        std::optional<std::string> numeric;
        if (probe.uses_floating_point())
            numeric = require_sobol_numeric_identity();
        options.sobol_descriptor = std::make_shared<const pfh::detail::SobolDescriptor>(
            pfh::detail::make_sobol_descriptor(probe, options.space_hash, std::move(numeric)));
    }
    const auto zone_words = words_that_set_time_zone(options.strategy);
    if (!options.warm_start.empty()) {
        if (options.sampler == "dlib_global")
            throw pfh::detail::WarmStartError("dlib_global continuation is not supported");
        std::shared_ptr<pfh::detail::WarmHistory> warm;
        if (options.sampler == "sobol") {
            // A complete Sobol result is the only parent: native admission recomputes the
            // descriptor, the indices and every row against the generator, and never falls back
            // to another history shape. Sobol samples with replacement, so no finite-space
            // exhaustion test applies, and admission already checked the trial-ID budget.
            auto admission = pfh::detail::admit_sobol_parent(
                options.warm_start, space, recorded, *options.sobol_descriptor, options.max_trials,
                options.output, &options.warm_feeds_differ);
            options.sobol_first_index = admission.next_id;
            options.sobol_parent_exact = admission.parent_exact;
            options.sobol_builds = std::move(admission.builds);
            options.sobol_build_changed = admission.build_changed;
            warm = std::make_shared<pfh::detail::WarmHistory>(std::move(admission.history));
        } else {
            warm = std::make_shared<pfh::detail::WarmHistory>(pfh::detail::load_warm_history(
                options.warm_start, space, recorded, nullptr, options.output,
                overwrites(options, options.warm_start), &options.warm_feeds_differ));
        }
        if (warm->binary && options.pruner != pfh::PrunerKind::None)
            throw pfh::detail::WarmStartError("binary history has no pruning rungs");
        tell_of_older_zones(zone_words, pfh::study::builds_of(*warm));
        if (options.sampler != "sobol") {
            if (finite_cardinality && warm->tried_count() == *finite_cardinality)
                throw pfh::detail::SpaceExhausted();
            if (warm->next_id == std::numeric_limits<std::uint64_t>::max() ||
                options.max_trials > std::numeric_limits<std::uint64_t>::max() - warm->next_id)
                throw pfh::detail::WarmStartError("new trial budget would overflow trial IDs");
        }
        for (const auto& scores : warm->rung_scores)
            pruner.observe(scores);
        options.warm_history = std::move(warm);
    }
    if (options.candidate_policy != pfh::CandidatePolicy::SamplerDefault) {
        if (!finite_cardinality.has_value()) {
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "study"}},
                "finite candidate policy requires a step on every varying real dimension");
        }
    }
    // A part of a study in a folder can be shorter than what is left of the space.
    if (options.candidate_policy != pfh::CandidatePolicy::SamplerDefault &&
        options.study_dir.empty()) {
        const auto remaining = *finite_cardinality -
            (options.warm_history ? options.warm_history->tried_count() : 0);
        if (options.warm_history && (options.max_trials > remaining ||
            (options.candidate_policy == pfh::CandidatePolicy::Exhaustive &&
                options.max_trials != remaining)))
            throw pfh::detail::WarmStartError("finite budget does not fit remaining space");
        if (options.max_trials > *finite_cardinality) {
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "study"}},
                "finite candidate budget must not exceed search-space cardinality");
        }
        if (options.candidate_policy == pfh::CandidatePolicy::Exhaustive &&
            options.max_trials != remaining) {
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "study"}},
                options.warm_history
                    ? "exhaustive candidate budget must equal remaining search-space cardinality"
                    : "exhaustive candidate budget must equal search-space cardinality");
        }
    }
    pfh::MetricExpression objective(options.objective);
    std::vector<pfh::MetricExpression> constraints;
    constraints.reserve(options.constraints.size());
    for (const auto& source : options.constraints)
        constraints.emplace_back(source);
    std::vector<const pfh::MetricExpression*> expressions{&objective};
    for (auto& constraint : constraints)
        expressions.push_back(&constraint);
    std::vector<pfh::MetricExpression> recorded_metrics;
    recorded_metrics.reserve(options.recorded_metrics.size());
    for (const auto& name : options.recorded_metrics) {
        if (!pfh::ReportSnapshot{}.metric(name))
            throw pfh::TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "objective"}},
                "unknown report metric to record: " + name);
        recorded_metrics.emplace_back(name);
    }
    for (auto& metric : recorded_metrics)
        expressions.push_back(&metric);
    validate_metric_identifiers(expressions);
    // The return-statistics series follow from the identifiers alone: nothing requested means
    // the executor does no reduction and the result carries no return_stats object.
    for (const auto* expression : expressions) {
        for (const auto& identifier : expression->identifiers()) {
            if (identifier.rfind("returns.bar.", 0) == 0)
                options.return_stats_bar = true;
            else if (identifier.rfind("returns.monthly.", 0) == 0)
                options.return_stats_monthly = true;
        }
    }
    // Fail closed before the plugin, the dataset, the progress files or any trial: statistics
    // from a build with an unbound identity would carry no claim-bearing identity. A run that
    // requests none never reaches this line's body.
    if (options.return_stats_bar || options.return_stats_monthly || options.pbo_blocks != 0)
        pfh::require_return_stats_identity();

#ifdef PINEFORGE_HPO_PROOF_CURVES
    if (!options.proof_curves.empty() && !options.warm_history)
        options.proof_curve_writer = std::make_shared<ProofCurveWriter>(options.proof_curves);
#endif

    // dlopen runs plugin static initializers. Filter the main thread before any plugin code;
    // run_study() creates the wall-cap watchdog, writer, trial and TPE threads later.
    if (options.seccomp)
        install_runner_seccomp();
    auto plugin = std::make_shared<pfh::StrategyPlugin>(options.strategy);
    auto dataset = std::make_shared<pfh::Dataset>(pfh::detail::with_time_notice(
        options.ohlcv_bin.empty()
            ? pfh::Dataset::load_csv(options.ohlcv, options.input_timeframe)
            : pfh::Dataset::load_bin(options.ohlcv_bin, options.verify_bin)));
    if (options.trade_start_ms)
        options.trade_start_ms =
            normalize_moment_ms("trade_start_ms", *options.trade_start_ms, *dataset, false,
                                {}, options.trade_start_iso);
    normalize_window(options, *dataset);
    pfh::BacktestConfiguration configuration;
    configuration.input_timeframe = options.input_timeframe;
    configuration.script_timeframe = options.script_timeframe;
    configuration.chart_timezone = options.chart_timezone;
    configuration.bar_magnifier = options.bar_magnifier;
    configuration.magnifier_samples = options.magnifier_samples;
    configuration.magnifier_distribution = options.magnifier_distribution;
    configuration.capture_equity_curve = false;
#ifdef PINEFORGE_HPO_PROOF_CURVES
    if (!options.proof_curves.empty())
        configuration.capture_equity_curve = true;
#endif
    configuration.return_stats_bar = options.return_stats_bar;
    configuration.return_stats_monthly = options.return_stats_monthly;
    configuration.pbo_blocks = options.pbo_blocks;
    configuration.symbol_feeds = options.symbol_feeds;
    configuration.trade_start_ms = options.trade_start_ms;
    configuration.window = options.window;
    configuration.aux_security_feed = options.aux_security_feed.bars;
    configuration.aux_security_input_timeframe = options.aux_security_feed.input_tf;
    bool ticker_of_id = false;
    if (!options.syminfo.empty())
        configuration.symbol_info =
            read_symbol_info(options.syminfo, !options.session_calendar.empty(), &ticker_of_id);
    if (!options.session_calendar.empty()) {
        if (!configuration.symbol_info)
            configuration.symbol_info.emplace();
        configuration.symbol_info->session_calendar =
            read_session_calendar(options.session_calendar);
    }
    const auto context_selector = options.context_selector;
    PreparedStudy prepared{std::move(options), std::move(space), finite_cardinality,
                           std::move(pruner), std::move(objective), std::move(constraints),
                           std::move(recorded_metrics), std::move(plugin), std::move(dataset),
                           std::move(configuration), context_selector};
    prepared.zone_words = zone_words;
    warn_of_inputs(prepared, ticker_of_id);
    return prepared;
}

PreparedStudy prepare(Options options) {
    return prepare_study_inputs(std::move(options), nullptr);
}

// How many bars each run of a trial gets. The parts of a pruner are parts of the study's window,
// and all earlier bars come with each of them.
std::vector<std::size_t> bars_of_each_run(const pfh::TrialExecutor& executor,
                                          const pfh::Pruner& pruner) {
    auto counts = pruner.bar_counts(executor.view().size() - executor.earlier_bars());
    for (auto& count : counts)
        count += executor.earlier_bars();
    return counts;
}

struct TrialContextPlan {
    TrialContextPlan(RunRoom::Executors executors, const pfh::Pruner& pruner)
        : runs(std::move(executors)), bar_counts(bars_of_each_run(runs.beside_others, pruner)) {}

    const RunRoom::Executors runs;
    const std::vector<std::size_t> bar_counts;
};

// A trial that has ended, and whether the study counts it: not one that was skipped because the
// study had stopped, not one that came after a timeout, and not one that the next part runs anew.
struct TrialEnd {
    TrialRecord trial;
    bool counts = false;
};

// Runs one trial, or skips it once the study has stopped, and tells the study's state of it. One
// that lacked memory on a thread, or was beside one that did, runs once more in a process of its
// own, where there is one. One that still lacks memory or disk space runs once more when no other
// trial does, with the room of all of them. A single worker had that room at once, but the system
// may have killed its run for the sake of another program. A limit on the files of each single run
// stays the same then, so that failure stands. If a study in a folder stops before such a run, the
// trial isn't finished, like any other that it skips. `evaluate` makes the finished record in the
// place that it gets, and knows whether the trial runs alone there.
template <class Evaluate>
TrialEnd run_trial(const TrialRecord& record, unsigned workers, RunState& state,
                   RunPlaces& places, const Evaluate& evaluate) {
    // The trial begins with its turn: the wait for another one that runs alone is not its time.
    std::optional<pfh::detail::TrialTurns::Turn> turn;
    turn.emplace(places.turns(), false);
    if (!state.begin(record)) {
        state.skip(record.trial_id);
        return {record, false};
    }
    const auto run = [&](bool alone) {
        auto trial = evaluate(turn->place(), alone);
        if (turn->place() == RunPlaces::Place::kThread && places.refused()) {
            trial = record;
            name_run_without_room(trial, "memory ran out while this run was at work");
        }
        return trial;
    };
    auto trial = run(false);
    bool left_open = false;
    const auto once_more = [&](bool alone) {
        turn.reset();
        state.wait_to_repeat(record.trial_id);
        turn.emplace(places.turns(), alone);
        release_free_heap();
        if (state.repeat(record.trial_id))
            trial = run(alone);
        else
            left_open = state.made_in_parts();
    };
    if (trial.out_of_room && !ended_for_files(trial.failure) &&
        turn->place() == RunPlaces::Place::kThread && places.found_no_room())
        once_more(false);
    if (trial.out_of_room && trial.failure.code != "run_resource_quota_exceeded" &&
        (workers > 1 || trial.killed) && !left_open)
        once_more(true);
    // Without a turn: finish() can wait for a trial that still waits for its own.
    turn.reset();
    if (left_open) {
        state.skip(record.trial_id);
        return {record, false};
    }
    const bool counts = state.finish(trial);
    return {std::move(trial), counts};
}

// The runs of one study: each has a thread of this program or a process of its own, see RunPlaces.
class StudyRuns final {
public:
    using Cuts = std::vector<std::optional<double>>;

    // The processes split off here, with all that stands then, and this program must have no other
    // thread yet. What is given here has to outlive the runs. They ask `pruner` only for what never
    // changes: the cuts come with each trial.
    StudyRuns(const PreparedStudy& prepared, const Options& options,
              const std::vector<pfh::TrialExecutor>& executors, const pfh::Pruner& pruner,
              unsigned workers)
        : prepared_(prepared), options_(options), pruner_(pruner), workers_(workers),
          room_(options, workers, executors), constraint_policy_(options.evaluation_policy),
          expressions_{&prepared.objective} {
        contexts_.reserve(executors.size());
        for (std::size_t index = 0; index < executors.size(); ++index)
            contexts_.push_back(
                std::make_unique<const TrialContextPlan>(room_.executors(index), pruner));
        room_.note_limit(contexts_.front()->runs.beside_others);
        constraint_policy_.division_by_zero = pfh::DivisionByZeroPolicy::Reject;
        constraint_policy_.non_finite_metric = pfh::NonFinitePolicy::Reject;
        constraint_policy_.non_finite_result = pfh::NonFinitePolicy::Reject;
        for (const auto* list : {&prepared.constraints, &prepared.recorded_metrics})
            for (const auto& expression : *list)
                expressions_.push_back(&expression);
        if (options.processes && room_.known())
            processes_ = pfh::detail::WorkerProcesses::start(
                [this](std::string_view request) { return serve(request); }, options.only_here);
        places_.emplace(room_, workers, processes_ != nullptr, prepared.zone_words.empty());
        if (!processes_)
            note_one_at_a_time();
        share_heap_if_short(workers);
        keep_heap_if_ample(room_, workers);
    }

    TrialEnd run(const TrialRecord& record, const Cuts& cuts, RunState& state) {
        const auto in_its_place = [&](RunPlaces::Place place, bool alone) {
            return place == RunPlaces::Place::kProcess ? evaluate_in_process(record, cuts, alone)
                                                       : evaluate(record, cuts, place, alone);
        };
        auto end = run_trial(record, workers_, state, *places_, in_its_place);
        if (end.counts)
            prepared_.warnings->say_new(end.trial.warnings);
        return end;
    }

    // No run follows: the result gets their memory. No other thread may call end_all() any more.
    void finish() {
        processes_.reset();
        places_->finish();
    }

    // For a program that ends in the middle of its runs, see WorkerProcesses.
    void end_all() noexcept {
        if (processes_)
            processes_->end_all();
    }

private:
    TrialRecord evaluate(const TrialRecord& record, const Cuts& cuts, RunPlaces::Place place,
                         bool alone) const {
        const auto id = record.data_context ? record.data_context->id.value : 0;
        const auto& context = *contexts_.at(static_cast<std::size_t>(id));
        const auto& executor = alone ? context.runs.alone
                               : place == RunPlaces::Place::kProcess
                                   ? context.runs.in_process
                                   : context.runs.beside_others;
        // The turns let only one of these runs onto a thread. But when the system gives no process
        // any more, several runs that have their turn already go on with threads at once.
        std::unique_lock<std::mutex> only;
        if (place == RunPlaces::Place::kThread && !prepared_.zone_words.empty())
            only = std::unique_lock(run_on_thread_);
        return evaluate_candidate(record, prepared_.space, options_, executor, prepared_.objective,
                                  prepared_.constraints, expressions_, constraint_policy_, pruner_,
                                  context.bar_counts, cuts);
    }

    // In a run's process: the answer to the request of evaluate_in_process().
    std::string serve(std::string_view request) const {
        pfh::Candidate candidate;
        Cuts cuts;
        bool alone = false;
        pfh::detail::MessageReader reader(request);
        reader(candidate.id, candidate.values, cuts, alone);
        const auto trial = evaluate(make_trial_record(candidate, options_), cuts,
                                    RunPlaces::Place::kProcess, alone);
        pfh::detail::MessageWriter answer;
        exchange_result(answer, trial);
        return answer.take();
    }

    TrialRecord evaluate_in_process(const TrialRecord& record, const Cuts& cuts, bool alone) {
        pfh::detail::MessageWriter request;
        request(record.candidate.id, record.candidate.values, cuts, alone);
        if (alone)
            processes_->dismiss();
        const auto begin = std::chrono::steady_clock::now();
        const auto answer = processes_->ask(request.take(), places_->begin_in_process(alone));
        if (answer.no_worker) {
            places_->no_process();
            note_one_at_a_time();
            return evaluate(record, cuts, RunPlaces::Place::kThread, alone);
        }
        auto trial = record;
        if (answer.text) {
            pfh::detail::MessageReader reader(*answer.text);
            exchange_result(reader, trial);
            if (places_->ended_in_process(answer.peak, std::chrono::steady_clock::now() - begin))
                processes_->let_go();
        } else {
            name_ended_process(trial, answer.status);
            places_->lost_process(trial.out_of_room);
        }
        return trial;
    }

    // Once is enough for a command that runs several studies.
    void note_one_at_a_time() const {
        static std::atomic<bool> noted{false};
        if (!prepared_.zone_words.empty() && workers_ > 1 && !noted.exchange(true))
            say(note_on_one_at_a_time(prepared_.zone_words, workers_));
    }

    const PreparedStudy& prepared_;
    const Options& options_;
    const pfh::Pruner& pruner_;
    const unsigned workers_;
    const RunRoom room_;
    mutable std::mutex run_on_thread_;  // see evaluate()
    pfh::EvaluationPolicy constraint_policy_;
    std::vector<const pfh::MetricExpression*> expressions_;
    std::vector<std::unique_ptr<const TrialContextPlan>> contexts_;
    std::unique_ptr<pfh::detail::WorkerProcesses> processes_;
    std::optional<RunPlaces> places_;
};

bool restore_context_tpe_history(
    pfh::TpeSampler& sampler, const pfh::detail::WarmHistory& history,
    const pfh::detail::ContinuationDataContext& context, const std::string& checkpoint) {
    pfh::detail::validate_warm_history_context(history, &context);
    return sampler.warm_start(history.trials, checkpoint);
}

// Internal prepared studies can bypass prepare(), so admission belongs before even the
// executor validation handles here. No public parser supplies a context selector.
void admit_context_continuation(Options& options, const pfh::SearchSpace& space,
                                 pfh::Pruner& pruner) {
    if (!options.context_selector) {
        if (options.warm_history && options.warm_history->data_context)
            pfh::detail::validate_warm_history_context(*options.warm_history, nullptr);
        return;
    }
    if (!options.warm_history && options.warm_start.empty())
        return;
    if (options.sampler != "grid" && options.sampler != "random" && options.sampler != "tpe")
        throw pfh::detail::WarmStartError("sampler continuation is not supported for bound data");
    const auto& catalogue = options.context_selector->catalogue();
    const pfh::detail::ContinuationDataContext context(catalogue.canonical_descriptor());
    if (!options.warm_history) {
        auto recorded = pfh::detail::recorded_space(
            space, options.objective,
            options.direction == Direction::kMaximize ? "maximize" : "minimize",
            options.constraints);
        if (options.symbol_feeds_record)
            recorded.members["symbol_feeds"] = *options.symbol_feeds_record;
        auto history = std::make_shared<const pfh::detail::WarmHistory>(
            pfh::detail::load_warm_history(options.warm_start, space, recorded, &context,
                                           options.output,
                                           overwrites(options, options.warm_start)));
        for (const auto& scores : history->rung_scores)
            pruner.observe(scores);
        options.warm_history = std::move(history);
    }
    const auto& history = *options.warm_history;
    pfh::detail::validate_warm_history_context(history, &context);
    std::optional<std::uint64_t> finite;
    try {
        finite = space.finite_cardinality();
    } catch (const std::overflow_error&) {
        if (options.sampler == "grid" ||
            options.candidate_policy != pfh::CandidatePolicy::SamplerDefault)
            throw;
    }
    if (finite && history.tried_count() == *finite)
        throw pfh::detail::SpaceExhausted();
    if (history.next_id == std::numeric_limits<std::uint64_t>::max() ||
        options.max_trials > std::numeric_limits<std::uint64_t>::max() - history.next_id)
        throw pfh::detail::WarmStartError("new trial budget would overflow trial IDs");
    if (history.binary && options.pruner != pfh::PrunerKind::None)
        throw pfh::detail::WarmStartError("binary history has no pruning rungs");
    if (options.candidate_policy != pfh::CandidatePolicy::SamplerDefault) {
        if (!finite)
            throw pfh::detail::WarmStartError("finite candidate policy requires a finite space");
        const auto remaining = *finite - history.tried_count();
        if (options.max_trials > remaining ||
            (options.candidate_policy == pfh::CandidatePolicy::Exhaustive &&
             options.max_trials != remaining))
            throw pfh::detail::WarmStartError("finite budget does not fit remaining space");
    }
}

void warn_sobol_build(const Options& options) {
    if (options.sobol_build_changed)
        say("Sobol is continuing with a different numeric build. New points may differ from "
            "what the earlier build would have proposed.");
}

StudyResult run_study_contexts(
    const PreparedStudy& prepared, std::optional<pfh::DatasetView> single_view,
    std::shared_ptr<const ContextSelector> selector,
    const StudyCallbacks& callbacks, StudyClock::time_point started,
    const std::optional<StudyOutputs>& outputs, bool tell_outcome = false) {
    auto options = prepared.options;
    options.context_selector = std::move(selector);
    if (outputs) {
        options.trials_file = outputs->trials_file;
#ifdef PINEFORGE_HPO_PROOF_CURVES
        options.proof_curve_writer.reset();
        options.proof_curves = outputs->proof_curves;
#endif
    }
    const auto& space = prepared.space;
    const auto& finite_cardinality = prepared.finite_cardinality;
    auto pruner = prepared.pruner;
    admit_context_continuation(options, space, pruner);
    if (single_view && (options.trials_out == "all" || options.warm_history)) {
        if (options.script_identity.kind == pfh::detail::Json::Kind::Null) {
            options.script_identity = pfh::detail::object_json();
            pfh::study::strategy_json(prepared, false, &options.script_identity);
        }
        record_scoring(options, pfh::study::scoring_settings(prepared, *single_view));
    } else {
        require_same_scoring(options);
    }
    const bool rolling = options.schedule == "rolling";
    if ((options.trial_timeout_seconds > 0.0 || options.max_wall_seconds > 0.0) &&
        (!callbacks.timeout_publish || !callbacks.timeout_exit || !callbacks.timeout_failure))
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_invariant", {},
            "wall or trial timeout requires outer publication and exit handlers");
    if (outputs) {
        refuse_mapped_output_aliases(options);
        validate_study_outputs(*outputs, prepared.options);
    }
    const auto study_configuration = [&](pfh::BacktestConfiguration configuration) {
#ifdef PINEFORGE_HPO_PROOF_CURVES
        if (outputs)
            configuration.capture_equity_curve = !options.proof_curves.empty();
#endif
        return configuration;
    };
    const auto worker_count = workers_of(prepared);
    // All executors and their validation handles are prepared on the coordinator thread.
    // Workers only borrow const plans; no shared configuration changes between trials.
    std::vector<pfh::TrialExecutor> executors;
    const auto add_context = [&](pfh::DatasetView view, pfh::BacktestConfiguration configuration) {
        executors.emplace_back(prepared.plugin, std::move(view),
                               study_configuration(std::move(configuration)));
    };
    if (options.context_selector) {
        const auto& catalogue = options.context_selector->catalogue();
        refuse_mapped_output_aliases(options, catalogue.binary_inputs());
        catalogue.verify_unchanged();
        executors.reserve(catalogue.contexts().size());
        for (const auto& context : catalogue.contexts())
            add_context(context.view, options.context_selector->configuration(context.id));
    } else {
        add_context(*single_view, prepared.configuration);
    }
#ifdef PINEFORGE_HPO_PROOF_CURVES
    if (outputs && !options.proof_curves.empty())
        options.proof_curve_writer = std::make_shared<ProofCurveWriter>(options.proof_curves, true);
    else if (options.warm_history && !options.proof_curves.empty())
        options.proof_curve_writer = std::make_shared<ProofCurveWriter>(options.proof_curves);
#endif
    StudyRuns runs(prepared, options, executors, pruner, worker_count);
    const auto verify_bound_inputs = [&] {
        if (options.context_selector)
            options.context_selector->catalogue().verify_unchanged();
    };

    warn_sobol_build(options);
    TrialArchive archive(options, space, finite_cardinality.has_value());
    pfh::detail::EarlyStop early_stop(options.no_improvement_trials, options.fail_fast,
                                      options.direction == Direction::kMinimize);
    const auto ends_study = [&](const TrialRecord& trial) {
        return early_stop.observe(trial.trial_id, failed_trial(trial),
                                  trial.status == "ok" && trial.feasible, trial.objective);
    };
    std::atomic<std::uint64_t> duplicate_proposals_skipped{0};
    // Completion log of the rolling schedule. The watchdog thread only reads it, under the log's
    // own mutex, while the rolling loop appends.
    CompletionLog rolling_log;
    // The finish number of every rolling trial that has finished and is not yet fed back. It is
    // declared before the worker pool because the tasks use it and must not outlive it.
    FinishNumbers rolling_finish;
    // Highest trial id the rolling loop fed back as a terminal trial (a trial that never started
    // because of a deadline or signal is not terminal). The result reports it as
    // drained_through_trial_id: the stop drains every running trial, so no lower id is outstanding.
    std::optional<std::uint64_t> rolling_drained_through_id;
    const auto rolling_log_ptr = [&]() -> const CompletionLog* {
        return rolling ? &rolling_log : nullptr;
    };
    RunState state(options, started, archive, callbacks.cancelled,
                   [&](const std::vector<TrialRecord>& completed, const char* stop_reason,
                       std::exception_ptr failure) {
        if (callbacks.before_publish)
            callbacks.before_publish();
        verify_bound_inputs();
        const auto document = append_process_failure(
            render_results(options, space, finite_cardinality, completed, archive,
                           duplicate_proposals_skipped.load(),
                           stop_reason, early_stop.snapshot(),
                           rolling_log_ptr()), failure, 3);
        verify_bound_inputs();
        if (tell_outcome && archive.warm_winner) {
            const auto& parent = *options.warm_history;
            archive.remember_earlier_winner(parent.trials->record(*archive.warm_winner));
        }
        callbacks.timeout_publish(document);
        if (auto* spool = archive.spool())
            spool->close();
        runs.end_all();
        if (tell_outcome)
            archive.tell_stop(finite_cardinality, stop_reason, std::nullopt, failure);
        callbacks.timeout_exit(failure);
    }, [&](const std::exception& error) {
        runs.end_all();
        callbacks.timeout_failure(error);
    }, outputs.has_value());
    const auto direction = options.direction == Direction::kMaximize
                               ? pfh::ObjectiveDirection::Maximize
                               : pfh::ObjectiveDirection::Minimize;
    const auto batch_size = options.batch_size ? options.batch_size : options.workers;
    const auto available_ids = std::numeric_limits<std::uint64_t>::max() -
        (options.warm_history ? options.warm_history->next_id : 0);
    pfh::BatchExecutor<TrialRecord> workers(worker_count);
    double proposal_seconds = 0.0;
    double barrier_seconds = 0.0;
    const auto evaluate_batches = [&](auto propose, auto feedback) {
        std::deque<std::vector<std::future<TrialRecord>>> pending;
        std::uint64_t proposed = 0;
        bool exhausted = false;
        const auto submit_batch = [&] {
            if (state.stopped()) {
                exhausted = true;
                return;
            }
            std::vector<std::future<TrialRecord>> batch;
            const auto cuts = pruner.cuts();
            for (std::uint64_t index = 0; index < batch_size &&
                 (!options.max_trials || proposed < options.max_trials); ++index) {
                if (state.stopped() || proposed == available_ids) {
                    exhausted = true;
                    break;
                }
                const auto proposal_start = RunState::Clock::now();
                auto candidate = propose();
                proposal_seconds += std::chrono::duration<double>(
                    RunState::Clock::now() - proposal_start).count();
                if (!candidate) {
                    exhausted = true;
                    break;
                }
                ++proposed;
                auto record = make_trial_record(*candidate, options);
                batch.push_back(workers.submit([&, record = std::move(record), cuts] {
                    return runs.run(record, cuts, state).trial;
                }));
            }
            if (!batch.empty())
                pending.push_back(std::move(batch));
            else
                exhausted = true;
        };
        while (!exhausted && pending.size() < options.batch_lag + 1)
            submit_batch();
        while (!pending.empty()) {
            auto batch = std::move(pending.front());
            pending.pop_front();
            std::vector<TrialRecord> completed;
            completed.reserve(batch.size());
            for (auto& result : batch) {
                const auto wait_start = RunState::Clock::now();
                while (result.wait_for(std::chrono::milliseconds(50)) !=
                       std::future_status::ready)
                    state.stopped();
                completed.push_back(result.get());
                barrier_seconds += std::chrono::duration<double>(
                    RunState::Clock::now() - wait_start).count();
            }
            for (auto& trial : completed) {
                feedback(trial);
                if (trial.status == "pending")
                    continue;
                if (ends_study(trial)) {
                    // Keep worker claims and all queued feedback through the latched
                    // frontier. An early stop must never set RunState's cancellation flag.
                    exhausted = true;
                }
                pruner.observe(trial.rung_scores);
            }
            if (!exhausted)
                submit_batch();
        }
#ifdef PINEFORGE_HPO_TEST_EVALUATION_COMPLETION
        evaluation_completion_test::evaluation_complete();
#endif
    };
    // The rolling schedule keeps every worker busy. It proposes up to one trial per worker with
    // nothing finished, then repeats one pass until nothing is in flight: collect every trial that
    // is ready in this pass, feed all of them back (the sampler, the completion log, the early
    // stop and the pruner see each trial once, in the order the trials finished: every task
    // takes a number from a shared counter as its last step and the pass sorts by it), and only
    // then fill each free slot with one new proposal. No proposal is made between two feeds of one
    // pass, so all proposals of a pass see the same prefix of the completion log. There is no
    // per-batch barrier and no queue of proposed trials that have not started: the number of
    // trials in flight never exceeds the worker count, so a stop only has running trials to drain.
    // Each proposal snapshots the pruner cuts of exactly the trials it saw, and patience counts
    // in the order the trials were fed back.
    const auto evaluate_rolling = [&](auto propose, auto feedback) {
        std::vector<std::future<TrialRecord>> inflight;
        std::uint64_t proposed = 0;
        bool exhausted = false;  // budget, space or sampler exhausted, or a stop: drain running
        bool latched = false;    // early stop: no further proposal, running trials finish

        // Proposes one trial into a free worker slot; false when no further proposal may be made.
        const auto propose_one = [&]() -> bool {
            if (latched || exhausted)
                return false;
            if (state.stopped()) {
                exhausted = true;
                return false;
            }
            if (options.max_trials && proposed >= options.max_trials) {
                exhausted = true;
                return false;
            }
            if (proposed == available_ids) {
                exhausted = true;
                return false;
            }
            const auto proposal_start = RunState::Clock::now();
            auto candidate = propose();
            proposal_seconds +=
                std::chrono::duration<double>(RunState::Clock::now() - proposal_start).count();
            if (!candidate) {
                exhausted = true;
                return false;
            }
            // Only this thread feeds trials back, so the pruner cuts and the length of the
            // completion log taken here describe exactly the trials this proposal saw.
            const auto cuts = pruner.cuts();
            rolling_log.note_proposal(candidate->id);
            ++proposed;
            auto record = make_trial_record(*candidate, options);
            // Every task takes its finish number as its last step, whichever way it returns.
            inflight.push_back(workers.submit([&, record = std::move(record), cuts] {
                auto trial = runs.run(record, cuts, state).trial;
                rolling_finish.stamp(trial.trial_id);
                return trial;
            }));
            return true;
        };

        for (std::size_t slot = 0; slot < worker_count; ++slot)
            if (!propose_one())
                break;
        while (!inflight.empty()) {
            // Collect every trial that is ready in this pass, each with the number its task took
            // when it finished. The number is read only after the future is ready.
            std::vector<std::pair<std::uint64_t, TrialRecord>> ready;
            std::size_t index = 0;
            while (index < inflight.size()) {
                if (inflight[index].wait_for(std::chrono::milliseconds(0)) !=
                    std::future_status::ready) {
                    ++index;
                    continue;
                }
                auto finished = inflight[index].get();
                const auto finish_number = rolling_finish.take(finished.trial_id);
                ready.emplace_back(finish_number, std::move(finished));
                inflight.erase(inflight.begin() + static_cast<std::ptrdiff_t>(index));
            }
            if (ready.empty()) {
                // Nothing is ready: observe external stops, then wait briefly on the oldest trial.
                state.stopped();
                inflight.front().wait_for(std::chrono::milliseconds(2));
                continue;
            }
            // Feed all of them back, in the order they finished, before any proposal is made.
            std::stable_sort(ready.begin(), ready.end(), [](const auto& left, const auto& right) {
                return left.first < right.first;
            });
            for (auto& entry : ready) {
                TrialRecord& trial = entry.second;
                feedback(trial);
                if (trial.status == "pending")
                    continue;
                rolling_log.note_completion(trial.trial_id);
                if (!rolling_drained_through_id || trial.trial_id > *rolling_drained_through_id)
                    rolling_drained_through_id = trial.trial_id;
                if (ends_study(trial)) {
                    // An early stop latches: no further proposal. Trials that are still running
                    // finish and are fed back, at most one fewer than the worker count.
                    latched = true;
                }
                pruner.observe(trial.rung_scores);
            }
            // Then fill each free slot with one new proposal; propose_one refuses once the
            // study is latched or exhausted.
            for (std::size_t slot = 0; slot < ready.size(); ++slot)
                if (!propose_one())
                    break;
        }
#ifdef PINEFORGE_HPO_TEST_EVALUATION_COMPLETION
        evaluation_completion_test::evaluation_complete();
#endif
    };
    const auto evaluate_loop = [&](auto propose, auto feedback) {
        if (rolling)
            evaluate_rolling(propose, feedback);
        else
            evaluate_batches(propose, feedback);
    };
    const auto evaluate_adaptive = [&](auto& sampler) {
        evaluate_loop([&] {
            auto candidate = sampler.ask();
            if constexpr (std::is_same_v<std::decay_t<decltype(sampler)>, pfh::TpeSampler>)
                duplicate_proposals_skipped.store(sampler.duplicate_proposals_skipped());
            return candidate;
        }, [&](const TrialRecord& trial) {
            if (trial.feasible && trial.objective && std::isfinite(*trial.objective))
                sampler.tell(trial.trial_id, *trial.objective);
            else
                sampler.abandon(trial.trial_id);
        });
    };

    if (options.sampler == "dlib_global") {
        pfh::DlibGlobalSampler sampler(space, options.seed, direction, options.max_trials);
        evaluate_adaptive(sampler);
        if (options.no_improvement_trials)
            state.stopped();
    } else if (options.sampler == "tpe") {
        const auto policy = options.warm_history &&
            options.candidate_policy == pfh::CandidatePolicy::Exhaustive
            ? pfh::CandidatePolicy::WithoutReplacement : options.candidate_policy;
        pfh::TpeSampler sampler(space, options.seed, direction, options.max_trials,
                                options.tpe_config, policy);
        options.numeric_build_identity =
            pfh::detail::sampler_checkpoint_numeric_identity(sampler.sampler_state());
        if (options.warm_history) {
            // A rolling study never restores a checkpoint, so it rebuilds the trainable history
            // from the parent's rows in id order (an empty checkpoint, exactly as a lag-one
            // continuation does).
            const auto state = (rolling || options.batch_lag != 0)
                ? std::string{} : options.warm_history->sampler_state;
            try {
                options.parent_numeric_build_identity =
                    pfh::detail::sampler_checkpoint_numeric_identity(state);
                if (options.context_selector) {
                    const pfh::detail::ContinuationDataContext context(
                        options.context_selector->catalogue().canonical_descriptor());
                    options.tpe_warm_restored = restore_context_tpe_history(
                        sampler, *options.warm_history, context, state);
                } else {
                    options.tpe_warm_restored =
                        sampler.warm_start(options.warm_history->trials, state);
                }
            } catch (const std::exception& error) {
                throw pfh::detail::WarmStartError(error.what());
            }
        }
        evaluate_adaptive(sampler);
        // Observe external stops at evaluation completion, before checkpointing/cleanup.
        if (options.no_improvement_trials)
            state.stopped();
        // A rolling result carries no tpe_sampler_state, so a later continuation finds no
        // checkpoint and rebuilds. A batches study keeps its exact-continuation contract.
        if (!rolling && sampler.outstanding() == 0)
            options.tpe_sampler_state = sampler.sampler_state();
        duplicate_proposals_skipped.store(sampler.duplicate_proposals_skipped());
    } else if (options.sampler == "candidates") {
        pfh::detail::CandidateListCursor cursor(*options.candidate_list, space);
        evaluate_loop([&]() -> std::optional<pfh::Candidate> { return cursor.next(); },
                      [](const TrialRecord&) {});
    } else if (options.sampler == "sobol") {
        // Dedicated with-replacement branch. The trial ID is the raw index, starting at the
        // admitted parent's next ID. There is no reseeding with continuation_seed, no parent
        // exclusion, no skipped index and no feedback; a finite space never stops it early, so the
        // budget, the wall limit and the other stops end it as for every sampler.
        pfh::SobolSampler sampler(space, options.seed,
                                  *pfh::detail::sobol_scramble_from_name(options.sobol_scramble),
                                  options.sobol_first_index, options.max_trials);
        evaluate_loop([&]() -> std::optional<pfh::Candidate> { return sampler.next(); },
                      [](const TrialRecord&) {});
        // Observe external stops at evaluation completion, as the other patience-aware samplers do.
        if (options.no_improvement_trials)
            state.stopped();
    } else {
        std::unique_ptr<pfh::Sampler> sampler;
        if (options.sampler == "grid")
            sampler = std::make_unique<pfh::GridSampler>(space);
        else
            sampler = std::make_unique<pfh::RandomSampler>(space,
                pfh::continuation_seed(options.seed, options.warm_history ?
                    options.warm_history->size() : 0),
                options.warm_history ? 0 : options.max_trials);
        std::uint64_t next_id = options.warm_history ? options.warm_history->next_id : 0;
        std::uint64_t fallback_ordinal = 0;
        evaluate_loop([&]() -> std::optional<pfh::Candidate> {
            for (std::uint64_t attempt = 0;; ++attempt) {
                auto candidate = sampler->next();
                if (!candidate)
                    return std::nullopt;
                if (options.warm_history && options.warm_history->contains(*candidate)) {
                    if (options.sampler == "random" && finite_cardinality && attempt >= 63) {
                        do {
                            if (fallback_ordinal >= *finite_cardinality)
                                return std::nullopt;
                            candidate = space.candidate_at(fallback_ordinal++, next_id);
                        } while (options.warm_history->contains(*candidate));
                    } else {
                        continue;
                    }
                }
                candidate->id = next_id++;
                return candidate;
            }
        }, [](const TrialRecord&) {});
        if (options.no_improvement_trials)
            state.stopped();
    }
    workers.close();
    const double capacity = workers.elapsed_seconds() * worker_count;
    // Where a time limit has ended the study, its thread ends the runs and then the program.
    state.shutdown();
    runs.finish();
    if (archive.completed == 0 && !state.stopped())
        throw pfh::TypedHpoError<std::runtime_error>("hpo_invariant", {},
                                                     "sampler produced no candidates");

    const auto trials = archive.retained();

    const auto render_start = RunState::Clock::now();
    const auto progress_failure = state.progress_error();
    auto stop = early_stop.snapshot();
    // observe() records the id of the last trial fed back, which in completion order need not be
    // the highest id. Under the rolling schedule the stop drains every running trial, so report
    // the highest terminal trial id instead. After an early stop that is the highest proposed
    // id; a trial that was proposed but never started because of a deadline or signal is never
    // named.
    if (rolling && stop.enabled() && rolling_drained_through_id)
        stop.drained_through_trial_id = rolling_drained_through_id;
    std::string stop_reason = state.stop_reason();
    if (stop.failed_trial_id)
        stop_reason = "trial_failed";
    else if (stop_reason.empty() && stop.trigger_trial_id)
        stop_reason = "no_improvement";
    StudyResult result;
    if (archive.warm_winner) {
        const auto& parent = *options.warm_history;
        const auto row = parent.trials->record(*archive.warm_winner);
        const auto candidate = parent.trials->observation(space, *archive.warm_winner).candidate;
        const auto& listed = parent.constraints.empty() ? options.constraints : parent.constraints;
        bool invalid_report = false;
        set_winner(result, study::older_trial(study::study_layout(prepared), options.constraints,
                                             listed, row, make_trial_record(candidate, options),
                                             invalid_report));
        if (tell_outcome)
            archive.remember_earlier_winner(row);
    } else if (const auto* best = archive.best_here()) {
        set_winner(result, *best);
    }
    result.best_value = archive.best_value;
    result.trials_completed = archive.completed;
    result.trials_out_of_room = archive.out_of_room;
    result.engine_warnings = archive.engine_warnings;
    result.stop_reason = stop_reason;
    result.failed_trial_id = stop.failed_trial_id;
    result.progress_failure = progress_failure;
    result.exit_code = progress_failure ? 1
                       : stop.failed_trial_id || archive.out_of_room ? 3
                       : archive.best_trial_id ? 0
                                               : 2;
    if (callbacks.before_publish)
        callbacks.before_publish();
    verify_bound_inputs();
    const auto json = append_process_failure(
        render_results(options, space, finite_cardinality, trials, archive,
                       duplicate_proposals_skipped.load(), stop_reason, stop,
                       rolling_log_ptr()),
        progress_failure, 1);
    const StudyStatistics statistics{
        capacity, workers.busy_seconds(), proposal_seconds, barrier_seconds,
        state.serialization_seconds(), state.progress_write_seconds(), state.progress_bytes(),
        render_start};
    verify_bound_inputs();
    if (callbacks.publish)
        callbacks.publish(json, statistics);
    if (auto* spool = archive.spool())
        spool->close();
    if (tell_outcome)
        archive.tell_stop(finite_cardinality, stop_reason, stop.failed_trial_id, progress_failure);
    if (tell_outcome && stop_reason.empty() && !progress_failure && !archive.out_of_room &&
        !callbacks.cancelled())
        archive.tell_outcome(finite_cardinality, result.best_total_trades);
    return result;
}

StudyResult run_study(const PreparedStudy& prepared, pfh::DatasetView view,
                      const StudyCallbacks& callbacks, StudyClock::time_point started,
                      std::optional<StudyOutputs> outputs) {
    return run_study_contexts(prepared, std::move(view), nullptr, callbacks, started, outputs);
}

StudyResult run_study(const PreparedStudy& prepared, const StudyCallbacks& callbacks,
                      StudyClock::time_point started, std::optional<StudyOutputs> outputs) {
    if (!prepared.context_selector)
        throw pfh::TypedHpoError<std::invalid_argument>(
            "hpo_invariant", {}, "bound study requires an internally prepared context selector");
    return run_study_contexts(
        prepared, std::nullopt, prepared.context_selector, callbacks, started, outputs);
}

void publish(const Options& options, const pfh::detail::ResultDocument& json,
             const StudyStatistics& statistics) {
    const auto write_start = RunState::Clock::now();
    write_result_file(options, json);
    const auto write_end = RunState::Clock::now();
    if (!options.scheduler_stats.empty()) {
        std::ofstream stats(options.scheduler_stats);
        if (!stats)
            throw pfh::TypedHpoError<std::runtime_error>("hpo_output_io_failed", {},
                                                         "cannot open scheduler stats file");
        stats << "{\"worker_seconds\":" << json_number(statistics.worker_seconds)
              << ",\"busy_seconds\":" << json_number(statistics.busy_seconds)
              << ",\"idle_seconds\":"
              << json_number(std::max(0.0, statistics.worker_seconds - statistics.busy_seconds))
              << ",\"proposal_seconds\":" << json_number(statistics.proposal_seconds)
              << ",\"barrier_seconds\":" << json_number(statistics.barrier_seconds)
              << ",\"progress_serialization_seconds\":"
              << json_number(statistics.progress_serialization_seconds)
              << ",\"progress_write_seconds\":" << json_number(statistics.progress_write_seconds)
              << ",\"progress_bytes\":" << statistics.progress_bytes
              << ",\"final_json_bytes\":" << json.size()
              << ",\"final_json_render_seconds\":"
              << json_number(std::chrono::duration<double>(
                     write_start - statistics.render_started).count())
              << ",\"final_json_write_seconds\":"
              << json_number(std::chrono::duration<double>(write_end - write_start).count())
              << "}\n";
        if (!stats)
            throw pfh::TypedHpoError<std::runtime_error>("hpo_output_io_failed", {},
                                                         "failed writing scheduler stats file");
    }
    publish_result(json);
}

// Open only after checking the inputs and before loading the study's history.
std::unique_ptr<pfh::study::StudyWriter> open_study_folder(Options& options) {
    if (options.study_dir.empty())
        return nullptr;
    pfh::study::make_folder(options.study_dir);
    auto folder =
        std::make_unique<pfh::study::StudyWriter>(options.study_dir, options.keep_replaced);
    const auto& study = folder->study();
    if (!study || !study->state)
        return folder;
    for (const auto* entry : pfh::study::needed_files(*study))
        if (entry->kind != pfh::study::FileKind::kRows &&
            !pfh::study::stands(folder->folder() / entry->name))
            pfh::study::file_missing(entry->name);
    if (!options.warm_start.empty()) {
        pfh::study::require_taken_over(folder->folder(), *study, options.warm_start);
        options.warm_start.clear();
    }
    // The size of a batch belongs to the study, the number of workers doesn't.
    const auto& batch_size = pfh::detail::field(study->identity, "batch_size");
    if (options.schedule == "batches" && !options.batch_size_given &&
        batch_size.kind == pfh::detail::Json::Kind::String)
        options.batch_size = pfh::study::decimal_number(batch_size);
    return folder;
}

pfh::study::Outcome trial_outcome(const TrialRecord& trial) {
    // The row of an older study doesn't say what a trial lacked, but its failure can.
    return {failed_trial(trial), trial.feasible, trial.status == "ok" && trial.feasible,
            trial.objective, trial.rung_scores,
            trial.out_of_room || ended_for_room(trial.failure), trial.warnings};
}

// What --progress-fd has to say of the commits at the start of a part, when nobody can write yet.
// If the part fails before somebody takes these rows, they are written all the same, since the
// commits stand: the reader has to know which files came and went.
class EarlyRows final {
public:
    explicit EarlyRows(int descriptor) : descriptor_(descriptor) {}
    ~EarlyRows() {
        for (const auto& row : rows_)
            if (descriptor_ < 0 || !write(row))
                return;
    }
    EarlyRows(const EarlyRows&) = delete;
    EarlyRows& operator=(const EarlyRows&) = delete;

    void add(std::string row) { rows_.push_back(std::move(row)); }
    std::vector<std::string> take() { return std::exchange(rows_, {}); }

private:
    // False if the reader has gone, or if it makes no room for two seconds.
    bool write(std::string_view row) const noexcept {
        while (!row.empty()) {
            struct pollfd descriptor {descriptor_, POLLOUT, 0};
            const int ready = ::poll(&descriptor, 1, 2000);
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready <= 0 || (descriptor.revents & POLLOUT) == 0)
                return false;
            const auto count = ::write(descriptor_, row.data(),
                                       std::min<std::size_t>(row.size(), PIPE_BUF));
            if (count > 0)
                row.remove_prefix(static_cast<std::size_t>(count));
            else if (count == 0 || (errno != EINTR && errno != EAGAIN))
                return false;
        }
        return true;
    }

    int descriptor_;
    std::vector<std::string> rows_;
};

// Makes one part of a study that keeps its own folder.
StudyResult run_in_folder(PreparedStudy& prepared, pfh::study::StudyWriter& folder,
                          const StudyCallbacks& callbacks, StudyClock::time_point started) {
    namespace study = pfh::study;
    using Desk = study::Desk<TrialRecord>;
    constexpr auto kNoLimit = std::numeric_limits<std::uint64_t>::max();
    const auto seconds_since = [](StudyClock::time_point begin) {
        return std::chrono::duration<double>(StudyClock::now() - begin).count();
    };
    // A study that has taken an older one over in this run says so there.
    if (folder.study() && folder.study()->state)
        tell_of_older_zones(prepared.zone_words, folder.study()->strategies);
    auto options = prepared.options;
    auto pruner = prepared.pruner;
    auto settings = study::scoring_settings(prepared, pfh::DatasetView(prepared.dataset));
    if (options.trials_out == "all" || options.warm_history)
        record_scoring(options, settings);
#ifdef PINEFORGE_HPO_PROOF_CURVES
    if (options.warm_history && !options.proof_curves.empty())
        options.proof_curve_writer = std::make_shared<ProofCurveWriter>(options.proof_curves);
#endif
    const auto& space = prepared.space;
    const bool rolling = options.schedule == "rolling";
    const auto worker_count = workers_of(prepared);
    const std::vector<pfh::TrialExecutor> executors{pfh::TrialExecutor(
        prepared.plugin, pfh::DatasetView(prepared.dataset), prepared.configuration)};
    // The lock on the folder ends with this program, however long a run's process is still there.
    options.only_here.push_back(folder.lock());
    StudyRuns runs(prepared, options, executors, pruner, worker_count);

    // --progress-fd gets a row for every commit.
    RunState* rows = nullptr;
    EarlyRows early_rows(options.progress_fd);
    const study::Tell tell = [&](const study::Study& now, const study::FileChanges& changes) {
        auto row = study::commit_row(now, changes);
        if (rows)
            rows->announce(std::move(row));
        else
            early_rows.add(std::move(row));
    };

    const auto before = folder.study();
    const auto strategy = study::begin_part(prepared, folder, tell, std::move(settings));
    const auto layout = folder.study()->layout;
    study::Points points(prepared, *folder.study());
    options.numeric_build_identity = points.numeric_build();
    study::Part part;
    part.trials = options.max_trials ? options.max_trials : kNoLimit;
    part.patience = options.no_improvement_trials;
    part.fail_fast = options.fail_fast;
    part.best_rows = options.best_k;
    part.show = [&](const study::RowBlock& block, std::size_t row) {
        auto trial = study::trial_at<TrialRecord>(layout, block, row);
        trial.row_space = RowSpace::kNone;
        return pfh::detail::parse_json(render_trial(trial));
    };
    study::Session session(
        folder, points.numbers(),
        {options.batch_size ? options.batch_size : options.workers, options.batch_lag, rolling,
         options.direction == Direction::kMinimize},
        part, points.proposer(), pruner, points.tried());
    study::note_strategy(session, strategy);
    study::note_sobol_builds(session, options);
    warn_sobol_build(options);

    auto committed = StudyClock::now();
    const auto commit = [&](bool last, bool may_join) {
        callbacks.before_publish();
        study::commit_part(session, folder, points.tried().get(), last,
                           may_join && !options.no_join, tell);
        committed = StudyClock::now();
    };
    if (options.warm_history) {
        study::take_over(
            session, prepared,
            [&](const pfh::Candidate& candidate) { return make_trial_record(candidate, options); },
            trial_outcome);
        points.learn(options);
        commit(false, true);
        // All of it stands in the folder now.
        options.warm_history.reset();
        prepared.options.warm_history.reset();
    }

    const std::vector<std::uint64_t> left_over(session.left_over().begin(),
                                               session.left_over().end());
    const auto first_new = session.next_id();
    const auto trials_before = session.trials();
    const bool had_end = session.no_point_left();
    options.first_trial_id = session.first_id();
    options.sobol_first_index = session.first_id();
    options.sobol_parent_exact = trials_before == session.first_id() && !session.inexact_from();
    std::uint64_t scored = 0;
    for (const auto& [status, many] : session.by_status())
        scored += status == "ok" || status == "constraint_violation" ? many : 0;
    TrialArchive archive(options, space, false);
    archive.go_on(left_over, first_new, scored, study::noted_block_layout(session.notes()));

    Desk desk;
    RunState state(options, started, archive, callbacks.cancelled,
                   [&](const std::vector<TrialRecord>&, const char* reason, std::exception_ptr) {
                       desk.time_out(reason);
                   },
                   [&](const std::exception& error) {
                       runs.end_all();
                       callbacks.timeout_failure(error);
                   },
                   false, left_over, first_new);
    rows = &state;
    for (auto& row : early_rows.take())
        state.announce(std::move(row));
    CompletionLog log;
    pfh::BatchExecutor<void> workers(worker_count);
    std::uint64_t running = 0;
    std::optional<std::uint64_t> last_id;
    double proposal_seconds = 0.0;
    double barrier_seconds = 0.0;

    // With batches the session itself says how many trials may wait for a worker.
    const auto hand_out = [&] {
        while ((!rolling || running < worker_count) && !state.stopped()) {
            const auto begin = StudyClock::now();
            auto work = session.next();
            proposal_seconds += seconds_since(begin);
            if (!work)
                return;
            if (rolling && work->candidate.id >= first_new)
                log.note_proposal(work->candidate.id - first_new);
            workers.submit([&, record = make_trial_record(work->candidate, options),
                            cuts = std::move(work->cuts)] {
                Desk::Item item;
                try {
                    auto end = runs.run(record, *cuts, state);
                    if (end.counts)
                        item.trial = std::move(end.trial);
                } catch (...) {
                    item.failure = std::current_exception();
                    // Like put(): others can wait for this trial's place among the rows.
                    [&]() noexcept { state.skip(record.trial_id); }();
                }
                desk.put(std::move(item));
            });
            ++running;
        }
    };
    const auto learn = [&](const TrialRecord& trial) {
        if (study::has_return_blocks(trial) && !session.notes().find(study::kBlocksNote))
            session.notes().members[study::kBlocksNote] =
                study::block_layout_json(*trial.return_block_layout);
        last_id = std::max(last_id.value_or(0), trial.trial_id);
        session.finish(trial, trial_outcome(trial));
    };
    // Waits for a moment if no trial has finished since the last call.
    const auto take = [&] {
        const auto begin = StudyClock::now();
        const auto items = desk.take();
        barrier_seconds += seconds_since(begin);
        running -= items.size();
        for (const auto& item : items) {
            if (item.failure)
                std::rethrow_exception(item.failure);
            if (!item.trial)
                continue;
            if (rolling)
                log.note_completion(item.trial->trial_id);
            learn(*item.trial);
        }
    };

    try {
        for (;;) {
            hand_out();
            if (desk.timeout() || (running == 0 && !state.timed_out()))
                break;
            take();
            if (session.changed() && (seconds_since(committed) >= options.study_commit_seconds ||
                                      session.waiting_bytes() >= study::kMostWaitingBytes))
                commit(false, !state.stopped());
        }
        const auto timeout = desk.timeout();
        double capacity = 0.0;
        if (timeout) {
            // The trials that had finished before are on their way.
            while (session.trials_here() + state.timed_out_trials().size() < archive.added)
                take();
            for (const auto& trial : state.timed_out_trials())
                learn(trial);
        } else {
            workers.close();
            capacity = workers.elapsed_seconds() * worker_count;
            runs.finish();
        }
        auto stop = session.stops();
        const bool study_stopped = stop.trigger_trial_id || stop.failed_trial_id;
        if (session.changed() || study_stopped || session.no_point_left() != had_end)
            commit(true, !timeout && !state.stopped());
        if (session.trials_here() == 0 && !study_stopped && !timeout && !state.stopped()) {
            if (session.no_point_left())
                throw pfh::detail::SpaceExhausted();
            if (session.no_id_left())
                throw pfh::TypedHpoError<std::runtime_error>(
                    "hpo_study_ids_exhausted", {},
                    "the study in " + folder.folder().string() +
                        " has used up all trial ids; only a new folder can go on");
        }
        if (timeout)
            state.write_announcements();
        else
            state.shutdown();
        const auto failure = state.progress_error();

        // The best trials of the whole study, those of earlier parts too.
        const auto blocks = study::noted_block_layout(session.notes());
        const study::RowTable table(layout.columns());
        study::RowBlock block(table);
        std::vector<TrialRecord> best;
        for (const auto& entry : session.best().rows()) {
            if (best.size() == options.best_k)
                break;
            block.clear();
            entry.second.append_to(block);
            auto trial = study::trial_at<TrialRecord>(layout, block, 0);
            trial.row_space = options.row_space;
            trial.space_json = options.space_json;
            if (blocks && trial.return_blocks) {
                trial.return_block_layout = blocks;
                // An older study can have had other blocks.
                if (trial.return_blocks->status == pfh::ReturnBlocksStatus::Ok &&
                    trial.return_blocks->count != blocks->n_b)
                    trial.return_block_layout.reset();
            }
            best.push_back(std::move(trial));
        }
        StudyResult result;
        if (!best.empty())
            set_winner(result, best.front());
        std::sort(best.begin(), best.end(), [](const auto& left, const auto& right) {
            return left.trial_id < right.trial_id;
        });

        // How many trials were asked for, from the beginning of the study on.
        if (options.max_trials)
            options.max_trials =
                trials_before + std::min(options.max_trials, kNoLimit - trials_before);
        if (options.candidate_list)
            options.max_trials = std::min<std::uint64_t>(
                options.max_trials ? options.max_trials : kNoLimit, options.candidate_list->size());
        if (rolling && stop.enabled() && last_id)
            stop.drained_through_trial_id = last_id;
        std::string stop_reason = timeout ? *timeout : state.stop_reason();
        if (!timeout && stop.failed_trial_id)
            stop_reason = "trial_failed";
        else if (stop_reason.empty() && stop.trigger_trial_id)
            stop_reason = "no_improvement";
        const auto different = points.different(session, *folder.study());
        const bool lacked_room = archive.out_of_room != 0;  // in this part
        const auto part_winner = archive.best_trial_id;
        archive.speak_for_study(session, different);

        options.strategies = folder.study()->strategies;
        const auto render_start = RunState::Clock::now();
        auto document = render_results(options, space, prepared.finite_cardinality, best, archive,
                                       points.duplicates_skipped(), stop_reason, stop,
                                       rolling ? &log : nullptr);
        if (archive.best_trial_id && archive.best_trial_id != part_winner) {
            const auto& row = folder.study()->best.items.at(0);
            archive.remember_earlier_winner(row);
            if (options.trials_out == "all")
                document.end.insert(document.end.rfind("\n}"),
                                    ",\n  \"best_trial\": " + pfh::detail::dump_json(row));
        }
        const auto missing = study::missing_rows(folder.folder(), *folder.study());
        if (!missing.empty())
            say(std::to_string(missing.size()) + " of " +
                std::to_string(folder.study()->rows.size()) +
                " row files are not in the study folder, the first one is " + missing.front() +
                "; their trials count, but study export needs them");
        const auto member = study::part_json(
            session, *folder.study(), first_new, last_id,
            study::file_changes(before ? &*before : nullptr, *folder.study()), missing, rolling,
            different ? nullptr : points.why_unknown());
        document.end.insert(document.end.rfind("\n}"),
                            ",\n  \"study_folder\": " + pfh::detail::dump_json(member));
        document = append_process_failure(std::move(document), failure, timeout ? 3 : 1);
        if (timeout) {
            callbacks.timeout_publish(document);
            if (auto* spool = archive.spool())
                spool->close();
            runs.end_all();
            archive.tell_stop(prepared.finite_cardinality, stop_reason, stop.failed_trial_id,
                              failure);
            callbacks.timeout_exit(failure);
        }
        callbacks.publish(document, {capacity, workers.busy_seconds(), proposal_seconds,
                                     barrier_seconds, state.serialization_seconds(),
                                     state.progress_write_seconds(), state.progress_bytes(),
                                     render_start});
        if (auto* spool = archive.spool())
            spool->close();
        result.best_value = archive.best_value;
        result.trials_completed = archive.completed;
        result.trials_out_of_room = archive.out_of_room;
        result.engine_warnings = archive.engine_warnings;
        result.progress_failure = failure;
        result.exit_code = failure                                ? 1
                           : stop.failed_trial_id || lacked_room  ? 3
                           : archive.best_trial_id                ? 0
                                                                  : 2;
        archive.tell_stop(prepared.finite_cardinality, stop_reason, stop.failed_trial_id, failure);
        if (stop_reason.empty() && !failure && !lacked_room && !callbacks.cancelled())
            archive.tell_outcome(prepared.finite_cardinality, result.best_total_trades);
        return result;
    } catch (const std::exception& error) {
        // The folder holds the study of the last commit. The workers still use what stands above.
        state.cancel();
        while (!desk.timeout() && (running != 0 || state.timed_out()))
            running -= desk.take().size();
        if (desk.timeout()) {
            runs.end_all();
            callbacks.timeout_failure(error);
        }
        throw;
    }
}

// The result names the builds of the strategy that have made the trials. If older trials come from
// another engine or converter, or don't say from which, the user hears it before the first new one.
void name_strategies(PreparedStudy& prepared) {
    auto& options = prepared.options;
    const auto* older = options.warm_history.get();
    const bool check = options.trials_out == "all" || older;
    if (check)
        options.script_identity = pfh::detail::object_json();
    auto build = pfh::study::strategy_json(prepared, false,
                                           check ? &options.script_identity : nullptr);
    options.strategies = older ? pfh::study::builds_of(*older) : pfh::detail::array_json();
    if (older) {
        const auto note = pfh::study::note_on_older_trials(options.strategies, build,
                                                         !older->scoring_identity);
        if (!note.empty())
            say(note);
        if (!older->scoring_identity && !options.unlike_older_trials.empty())
            say(options.unlike_older_trials);
    }
    pfh::study::add_build(options.strategies, std::move(build), older ? older->next_id : 0);
}

int run(Options options) {
#ifdef PINEFORGE_HPO_TEST_EVALUATION_COMPLETION
    // The study split must not give RunState a real start and an injected current time.
    const auto started = RunState::Clock::now();
#else
    const auto started = StudyClock::now();
#endif
    std::unique_ptr<pfh::study::StudyWriter> folder;
    auto prepared = prepare_study_inputs(std::move(options), &folder);
    name_strategies(prepared);
    StudyCallbacks callbacks;
    callbacks.cancelled = [] { return signal_cancelled.load(std::memory_order_relaxed); };
    callbacks.before_publish = [&] { prepared.verify_unchanged(); };
    callbacks.publish = [&](const pfh::detail::ResultDocument& json,
                            const StudyStatistics& statistics) {
        publish(prepared.options, json, statistics);
    };
    callbacks.timeout_publish = [&](const pfh::detail::ResultDocument& json) {
        write_results(prepared.options, json);
    };
    callbacks.timeout_exit = [](std::exception_ptr failure) {
        print_process_failure(failure);
        ::_exit(3);
    };
    callbacks.timeout_failure = [](const std::exception& error) {
        say(error.what());
        if (!result_publication_started.load())
            std::cout << pfh::detail::failure_document(error, 3);
        std::cout.flush();
        ::_exit(3);
    };
    const auto result = folder
        ? run_in_folder(prepared, *folder, callbacks, started)
        : run_study_contexts(prepared, pfh::DatasetView(prepared.dataset), nullptr, callbacks,
                             started, std::nullopt, true);
    if (result.progress_failure)
        print_process_failure(result.progress_failure);
    if (result.trials_out_of_room)
        say(std::to_string(result.trials_out_of_room) + " of " +
            std::to_string(result.trials_completed) +
            " trials ended because memory or disk space ran out; they are not ranked");
    const auto earlier = !folder && ranks_history(prepared.options)
        ? prepared.options.warm_history->size() : 0;
    for (const auto& words : result.engine_warnings.sentences(result.trials_completed + earlier))
        say(words);
    return result.exit_code;
}

}  // namespace pineforge::hpo::cli

int main(int argc, char** argv) {
    using namespace pineforge::hpo::cli;
    try {
        if (argc > 1 && std::string(argv[1]) == "study")
            return pfh::study::run_command(
                argc, argv, [](const auto& layout, const auto& block, std::size_t row) {
                    return render_trial(pfh::study::trial_at<TrialRecord>(layout, block, row));
                });
        if (argc > 1 && std::string(argv[1]) == "warm-encode") {
            std::filesystem::path spec;
            std::filesystem::path symbol_feeds;
            std::filesystem::path input;
            std::filesystem::path output;
            bool overwrite = false;
            std::uint64_t block_trials = 0;
            for (int index = 2; index < argc; ++index) {
                const std::string option = argv[index];
                if (option == "--spec")
                    spec = require_value(argc, argv, index, option);
                else if (option == "--symbol-feeds")
                    symbol_feeds = require_value(argc, argv, index, option);
                else if (option == "--input")
                    input = require_value(argc, argv, index, option);
                else if (option == "--output")
                    output = require_value(argc, argv, index, option);
                else if (option == "--overwrite")
                    overwrite = true;
                else if (option == "--block-trials") {
                    const auto value = require_value(argc, argv, index, option);
                    if (value.empty() || value.find_first_not_of("0123456789") !=
                                             std::string::npos)
                        usage_error("--block-trials must be positive");
                    block_trials = std::stoull(value);
                    if (!block_trials)
                        usage_error("--block-trials must be positive");
                }
                else
                    usage_error("unknown warm-encode option: " + option);
            }
            if (spec.empty() || input.empty() || output.empty())
                usage_error("warm-encode requires --spec, --input and --output");
            OutputFiles files;
            files.add("--output", output);
            files.protect(spec, "study file");
            files.protect(input, "history input");
            files.protect(symbol_feeds, "market index");
            const auto recorded =
                pfh::detail::space_with_symbol_feeds(spec, symbol_feeds, files.feed_limits());
            pfh::detail::check_output_kind(output, pfh::detail::OutputKind::history, overwrite);
            const auto space = pfh::detail::search_space_from_recorded(recorded);
            const auto history =
                pfh::detail::load_warm_history(input, space, recorded, nullptr, output);
            pfh::detail::encode_warm_history(output, space, recorded, history, block_trials);
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "space-info") {
            std::filesystem::path spec;
            std::filesystem::path symbol_feeds;
            std::filesystem::path warm;
            bool warm_details = false;
            bool warm_digest = false;
            bool defer_symbol_feeds = false;
            for (int index = 2; index < argc; ++index) {
                const std::string option = argv[index];
                if (option == "--spec")
                    spec = require_value(argc, argv, index, option);
                else if (option == "--symbol-feeds")
                    symbol_feeds = require_value(argc, argv, index, option);
                else if (option == "--warm-start")
                    warm = require_value(argc, argv, index, option);
                else if (option == "--warm-details")
                    warm_details = true;
                else if (option == "--warm-digest")
                    warm_digest = true;
                else if (option == "--defer-symbol-feeds")
                    defer_symbol_feeds = true;
                else
                    usage_error("unknown space-info option: " + option);
            }
            if (spec.empty())
                usage_error("space-info requires --spec");
            defer_symbol_feeds = defer_symbol_feeds && symbol_feeds.empty();
            auto recorded = defer_symbol_feeds
                ? pfh::detail::space_from_spec(pfh::detail::read_study_spec(spec))
                : pfh::detail::space_with_symbol_feeds(spec, symbol_feeds);
            if (defer_symbol_feeds)
                recorded.members["_defer_symbol_feeds"] = pfh::detail::Json::boolean(true);
            const auto space = pfh::detail::search_space_from_recorded(recorded);
            std::optional<std::uint64_t> cardinality;
            try {
                cardinality = space.finite_cardinality();
            } catch (const std::overflow_error&) {
            }
            const auto history = pfh::detail::load_warm_history(warm, space, recorded);
            const auto tried = history.tried_count();
            std::cout << "{\"cardinality\":"
                      << (cardinality ? std::to_string(*cardinality) : "null")
                      << ",\"tried\":" << tried << ",\"remaining\":"
                      << (cardinality ? std::to_string(*cardinality - tried) : "null")
                      << ",\"space_hash\":\"" << pfh::detail::space_hash(recorded) << "\"";
            if (warm_details)
                std::cout << ",\"warm_trials\":" << history.size() << ",\"next_id\":"
                          << history.next_id << ",\"completed\":" << history.completed
                          << ",\"feasible\":" << history.feasible;
            if (warm_digest)
                std::cout << ",\"source_sha256\":\"" << history.source_digest() << "\"";
            std::cout << "}\n";
            return 0;
        }
#ifdef __linux__
        // The Python command says who it is. A search whose command was killed ends with it. Where
        // another program stands between the two, the search goes on alone then.
        const auto* const command = std::getenv("PINEFORGE_HPO_PARENT");
        const auto below = [&] { return command && std::to_string(::getppid()) == command; };
        if (below()) {
            ::prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (!below())  // it was killed just now
                return 1;
        }
#endif
        struct sigaction action {};
        action.sa_handler = pfh_request_stop;
        action.sa_flags = SA_RESTART;
        sigemptyset(&action.sa_mask);
        for (const int number : {SIGTERM, SIGINT}) {
            // What was ignored at the start stays so, as Ctrl-C is for a script's background jobs.
            struct sigaction inherited {};
            if (::sigaction(number, nullptr, &inherited) != 0 ||
                (inherited.sa_handler != SIG_IGN && ::sigaction(number, &action, nullptr) != 0))
                throw pfh::TypedHpoError<std::runtime_error>(
                    "hpo_invariant", {}, "cannot install cooperative stop handlers");
        }
        action.sa_handler = SIG_IGN;
        if (::sigaction(SIGPIPE, &action, nullptr) != 0)
            throw pfh::TypedHpoError<std::runtime_error>(
                "hpo_invariant", {}, "cannot install progress I/O error handler");
        if (argc > 1 && std::string(argv[1]) == "walk-forward")
            return walk_forward(argc, argv);
        auto options = parse_options(argc, argv);
#if defined(PINEFORGE_HPO_PROOF_CURVES)
        options.processes = options.proof_curves.empty();  // one writer has all their file
#elif !defined(PINEFORGE_HPO_TEST_EVALUATION_COMPLETION)
        options.processes = true;
#endif
        return run(std::move(options));
    } catch (const pfh::detail::WarmStartError& error) {
        say(error.what());
        std::cout << pfh::detail::failure_document(error, 4);
        return 4;
    } catch (const pfh::study::OtherStudy& error) {
        say(error.what());
        std::cout << pfh::detail::failure_document(error, 4);
        return 4;
    } catch (const pfh::detail::SpaceExhausted& error) {
        say(error.what());
        std::cout << pfh::detail::failure_document(error, 5);
        return 5;
    } catch (const std::exception& error) {
        say(error.what());
        if (!result_publication_started.load())
            std::cout << pfh::detail::failure_document(error, 1);
        return 1;
    }
}
