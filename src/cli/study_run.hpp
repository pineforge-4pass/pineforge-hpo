#pragma once

// A run that keeps its study in a folder: what has to stay the same so that the study goes on,
// which points its sampler leaves out, the rows of an older study, the commits, and what the
// result says about the folder. docs/study-folder.md describes all of it.

#include <pineforge/hpo/error.hpp>
#include <pineforge/hpo/objective.hpp>
#include <pineforge/hpo/return_stats.hpp>
#include <pineforge/hpo/sampler.hpp>
#include <pineforge/hpo/strategy_plugin.hpp>

#include "../core/sampler_checkpoint.hpp"
#include "candidate_list.hpp"
#include "continuation.hpp"
#include "say.hpp"
#include "sha256.hpp"
#include "sobol_continuation.hpp"
#include "strategy_builds.hpp"
#include "study.hpp"
#include "study_command.hpp"
#include "study_folder.hpp"
#include "study_rows.hpp"
#include "study_session.hpp"
#include "study_trials.hpp"
#include "study_tried.hpp"
#include "symbol_feeds.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pineforge::hpo::study {

// ---- what has to stay the same ----

// The folder holds a study that was made from something else. The program ends with exit code 4.
class OtherStudy final : public TypedHpoError<std::runtime_error> {
public:
    OtherStudy(const std::string& member, const std::string& message)
        : TypedHpoError<std::runtime_error>("hpo_study_identity_mismatch",
                                            {{"member", member}}, message) {}
};

// A double with all its digits. What JSON has no number for stands as a word.
inline detail::Json exact_json(double value) {
    if (std::isfinite(value))
        return detail::scalar_json(ParameterValue(value));
    return detail::Json::string(std::isnan(value) ? "nan" : value > 0 ? "inf" : "-inf");
}

inline detail::Json integer_json(std::int64_t value) {
    return detail::Json::number(std::to_string(value));
}

// A long value stands as its sum, so that study.json stays small.
inline detail::Json short_json(detail::Json value) {
    constexpr std::size_t kMost = 8192;
    const auto text = detail::dump_json(value);
    if (text.size() <= kMost)
        return value;
    auto out = detail::object_json();
    out.members["bytes"] = decimal_json(text.size());
    out.members["sha256"] = detail::Json::string(detail::sha256(text));
    return out;
}

// What the run tells the engine about the symbol, without its session calendar. Only what was
// given stands here.
inline detail::Json symbol_facts_json(const SymbolInfo& info) {
    using detail::Json;
    auto out = detail::object_json();
    const auto real = [&](const char* name, const std::optional<double>& value) {
        if (value)
            out.members[name] = exact_json(*value);
    };
    const auto list = [&](const char* name, const auto& entries, auto make) {
        if (entries.empty())
            return;
        auto items = detail::array_json();
        for (const auto& entry : entries)
            items.items.push_back(make(entry));
        out.members[name] = std::move(items);
    };
    const auto pair = [](Json first, Json second) {
        auto both = detail::array_json();
        both.items.push_back(std::move(first));
        both.items.push_back(std::move(second));
        return both;
    };
    real("mintick", info.mintick);
    real("pointvalue", info.pointvalue);
    real("mincontract", info.mincontract);
    real("qty_step", info.qty_step);
    if (!info.timezone.empty())
        out.members["timezone"] = Json::string(info.timezone);
    if (!info.session.empty())
        out.members["session"] = Json::string(info.session);
    if (info.series_origin_ms)
        out.members["series_origin_ms"] = integer_json(*info.series_origin_ms);
    if (info.variable_tick_size) {
        const auto number = [](double value) { return exact_json(value); };
        list("price_edges", info.variable_tick_size->thresholds, number);
        list("price_ticks", info.variable_tick_size->ticks, number);
    }
    list("strings", info.strings, [&](const auto& entry) {
        return pair(Json::string(entry.first), Json::string(entry.second));
    });
    list("metadata", info.metadata, [&](const auto& entry) {
        return pair(Json::string(entry.first), exact_json(entry.second));
    });
    list("other_fields", info.other_fields, [&](const SymbolFact& field) {
        const auto* text = std::get_if<std::string>(&field.value);
        return pair(Json::string(field.field),
                    text ? Json::string(*text) : exact_json(std::get<double>(field.value)));
    });
    list("session_corrections", info.session_corrections, [&](const auto& entry) {
        return pair(integer_json(entry.first), Json::string(entry.second));
    });
    list("session_holidays", info.session_holidays,
         [](std::int32_t day) { return integer_json(day); });
    list("currency_rates", info.currency_rates, [&](const CurrencyRateSeries& series) {
        auto times = detail::array_json();
        for (const auto time : series.times)
            times.items.push_back(integer_json(time));
        auto rates = detail::array_json();
        for (const auto rate : series.rates)
            rates.items.push_back(exact_json(rate));
        return pair(pair(Json::string(series.from), Json::string(series.to)),
                    pair(std::move(times), std::move(rates)));
    });
    return out;
}

inline const char* distribution_word(pf_magnifier_distribution_t distribution) {
    switch (distribution) {
    case PF_MAGNIFIER_UNIFORM: return "uniform";
    case PF_MAGNIFIER_COSINE: return "cosine";
    case PF_MAGNIFIER_TRIANGLE: return "triangle";
    case PF_MAGNIFIER_ENDPOINTS: return "endpoints";
    case PF_MAGNIFIER_FRONT_LOADED: return "front_loaded";
    case PF_MAGNIFIER_BACK_LOADED: return "back_loaded";
    default: return "unknown";
    }
}

// All that decides which trials come and what they give, except for the strategy. What isn't here
// can be another one in every part: workers, time limits, outputs, how many best rows, patience.
// A member that is new in a later version may stand here only where it isn't at its default.
// Otherwise every older study would count as one with other settings.
inline detail::Json study_identity(const cli::PreparedStudy& prepared, detail::Json out) {
    using detail::Json;
    const auto& options = prepared.options;
    const bool rolling = options.schedule == "rolling";
    const auto add = [&](const char* name, Json value) {
        out.members[name] = short_json(std::move(value));
    };

    // Which random number belongs to which parameter depends on the order of declaration.
    auto space = detail::object_json();
    std::vector<std::string> names;
    for (const auto& dimension : prepared.space.dimensions())
        names.emplace_back(dimension_name(dimension));
    space.members["names"] = names_json(names);
    space.members["parameters"] =
        detail::field(detail::recorded_space(prepared.space, "", "", {}), "parameters");
    add("search_space", std::move(space));
    add("objective", Json::string(options.objective));
    add("direction",
        Json::string(options.direction == cli::Direction::kMaximize ? "maximize" : "minimize"));
    add("constraints", names_json(options.constraints));
    // Their order says nothing: a trial lists them by name.
    const std::set<std::string> metrics(options.recorded_metrics.begin(),
                                        options.recorded_metrics.end());
    add("recorded_metrics", names_json({metrics.begin(), metrics.end()}));

    add("sampler", Json::string(options.sampler));
    add("seed", decimal_json(options.seed));
    add("candidate_policy", Json::string(candidate_policy_name(options.candidate_policy)));
    auto settings = detail::object_json();
    if (options.sampler == "tpe") {
        const auto& tpe = options.tpe_config;
        settings.members["startup_trials"] = decimal_json(tpe.startup_trials);
        settings.members["ei_candidates"] = decimal_json(tpe.ei_candidates);
        settings.members["gamma_fraction"] = exact_json(tpe.gamma_fraction);
        settings.members["gamma_cap"] = decimal_json(tpe.gamma_cap);
        settings.members["prior_weight"] = exact_json(tpe.prior_weight);
        settings.members["constant_liar"] = Json::boolean(tpe.constant_liar);
        settings.members["history_switch"] =
            tpe.history_switch ? decimal_json(*tpe.history_switch) : Json{};
        settings.members["scale_ei_candidates"] = decimal_json(tpe.scale_ei_candidates);
        settings.members["bad_reservoir_size"] = decimal_json(tpe.bad_reservoir_size);
    } else if (options.sampler == "sobol") {
        settings.members["scramble"] = Json::string(options.sobol_scramble);
    }
    add("sampler_settings", std::move(settings));
    Json list;
    if (options.candidate_list) {
        list = detail::object_json();
        list.members["sha256"] = Json::string(options.candidate_list->list_sha256());
        list.members["size"] = decimal_json(options.candidate_list->size());
    }
    add("candidate_list", std::move(list));

    add("schedule", Json::string(options.schedule));
    add("batch_size",
        rolling ? Json{}
                : decimal_json(options.batch_size ? options.batch_size : options.workers));
    add("batch_lag", rolling ? Json{} : decimal_json(options.batch_lag));
    auto pruner = detail::object_json();
    pruner.members["kind"] = Json::string(options.pruner_name);
    if (options.pruner != PrunerKind::None) {
        auto rungs = detail::array_json();
        for (const auto rung : options.pruner_rungs)
            rungs.items.push_back(exact_json(rung));
        pruner.members["rungs"] = std::move(rungs);
        pruner.members["eta"] = decimal_json(options.pruner_eta);
    }
    add("pruner", std::move(pruner));
    add("pbo_blocks", decimal_json(options.pbo_blocks));
    Json older;
    if (options.warm_history) {
        older = detail::object_json();
        older.members["sha256"] = Json::string(options.warm_history->source_digest());
        older.members["trials"] = decimal_json(options.warm_history->size());
    }
    add("warm_start", std::move(older));
    return out;
}

inline detail::Json scoring_settings(const cli::PreparedStudy& prepared, const DatasetView& bars) {
    using detail::Json;
    const auto& options = prepared.options;
    const auto& configuration = prepared.configuration;
    auto out = detail::object_json();
    const auto add = [&](const char* name, Json value) {
        out.members[name] = short_json(std::move(value));
    };
    const auto values = [](const ParameterValues& map) {
        auto list = detail::object_json();
        for (const auto& [name, value] : map)
            list.members[name] = Json::string(value);
        return list;
    };
    auto policy = detail::object_json();
    policy.members["division_by_zero"] = Json::string(
        options.evaluation_policy.division_by_zero == DivisionByZeroPolicy::Reject ? "reject"
                                                                                   : "ieee");
    policy.members["non_finite"] = Json::string(
        options.evaluation_policy.non_finite_result == NonFinitePolicy::Reject ? "reject"
                                                                               : "allow");
    add("evaluation_policy", std::move(policy));

    auto chart = detail::object_json();
    chart.members["bars"] = decimal_json(bars.size());
    chart.members["sha256"] =
        Json::string(detail::bar_values_sha256(bars, "pineforge:ohlcv:barc-le:v1"));
    if (!bars.empty()) {
        chart.members["first_ms"] = integer_json(bars.data()[0].timestamp);
        chart.members["last_ms"] = integer_json(bars.data()[bars.size() - 1].timestamp);
    }
    add("chart_bars", std::move(chart));
    add("input_timeframe", Json::string(configuration.input_timeframe));
    add("script_timeframe", Json::string(configuration.script_timeframe));
    add("chart_timezone", Json::string(configuration.chart_timezone));
    const auto& info = configuration.symbol_info;
    add("symbol_facts", info ? symbol_facts_json(*info) : detail::object_json());
    auto days = detail::array_json();
    if (info)
        for (const auto& [open, close] : info->session_calendar) {
            auto day = detail::array_json();
            day.items.push_back(integer_json(open));
            day.items.push_back(integer_json(close));
            days.items.push_back(std::move(day));
        }
    add("session_calendar", std::move(days));
    add("trade_start",
        configuration.trade_start_ms ? integer_json(*configuration.trade_start_ms) : Json{});
    if (configuration.window) {
        auto window = detail::object_json();
        window.members["start_ms"] = integer_json(configuration.window->start_ms);
        window.members["end_ms"] = integer_json(configuration.window->end_ms);
        add("window", std::move(window));
    }
    Json finer;
    Json others;
    if (options.symbol_feeds_record) {
        auto record = *options.symbol_feeds_record;
        if (const auto* own = record.find("aux_security_feed"))
            finer = *own;
        record.members.erase("aux_security_feed");
        if (options.symbol_feeds)
            others = std::move(record);
    }
    add("finer_bars", std::move(finer));
    add("symbol_feeds", std::move(others));
    add("fixed_inputs", values(options.fixed_inputs));
    add("strategy_overrides", values(options.strategy_overrides));
    auto magnifier = detail::object_json();
    magnifier.members["on"] = configuration.bar_magnifier
        ? Json::boolean(*configuration.bar_magnifier) : Json::string("as the script says");
    magnifier.members["samples"] = integer_json(configuration.magnifier_samples);
    magnifier.members["distribution"] =
        Json::string(distribution_word(configuration.magnifier_distribution));
    add("bar_magnifier", std::move(magnifier));
    return out;
}

inline detail::Json scoring_identity(const detail::Json& settings, const detail::Json& script) {
    auto out = detail::object_json();
    for (const auto& [name, value] : settings.members)
        out.members[name] = detail::Json::string(detail::sha256(detail::dump_json(value)));
    out.members.try_emplace("window", detail::Json::string(detail::sha256("null")));
    out.members["script"] = script;
    return out;
}

// A value for a person: short, and cut only between two characters.
inline std::string shown_value(const detail::Json* value) {
    constexpr std::size_t kMost = 200;
    if (!value)
        return "nothing";
    auto text = detail::dump_json(*value);
    if (text.size() <= kMost)
        return text;
    std::size_t end = kMost;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80)
        --end;
    return text.substr(0, end) + "...";
}

// A line for every member that differs. `place` is the way to it.
inline void note_differences(const std::string& place, const detail::Json* study,
                             const detail::Json* run, std::vector<std::string>& lines) {
    constexpr auto kObject = detail::Json::Kind::Object;
    if (study && run && study->kind == kObject && run->kind == kObject) {
        std::set<std::string> names;
        for (const auto* side : {study, run})
            for (const auto& member : side->members)
                names.insert(member.first);
        for (const auto& name : names)
            note_differences(place + '.' + name, study->find(name), run->find(name), lines);
        return;
    }
    if (study && run && detail::dump_json(*study) == detail::dump_json(*run))
        return;
    lines.push_back(place + ": the study has " + shown_value(study) + ", this run has " +
                    shown_value(run));
}

// Refuses a run whose trials wouldn't be those of the study, and names all that differs.
inline void require_same_study(const std::filesystem::path& folder, const Study& study,
                               const detail::Json& identity, const detail::Json& strategy,
                               bool accept_new_strategy) {
    std::string member;
    std::vector<std::string> lines;
    std::set<std::string> names;
    for (const auto* side : {&study.identity, &identity})
        for (const auto& entry : side->members)
            names.insert(entry.first);
    for (const auto& name : names) {
        note_differences(name, study.identity.find(name), identity.find(name), lines);
        if (member.empty() && !lines.empty())
            member = name;
    }
    const auto& counted = study.strategies.items.back();
    if (!accept_new_strategy && !same_strategy(counted, strategy)) {
        lines.push_back("strategy: the study has " + shown_value(&counted) + ", this run has " +
                        shown_value(&strategy) +
                        " (--accept-new-strategy goes on with the new one)");
        if (member.empty())
            member = "strategy";
    }
    if (lines.empty())
        return;
    constexpr std::size_t kMost = 20;
    std::string message = "this run can't go on with the study in " + folder.string() +
        ", which was made with other settings:";
    for (std::size_t line = 0; line < std::min(lines.size(), kMost); ++line)
        message += "\n  " + lines[line];
    if (lines.size() > kMost)
        message += "\n  and " + std::to_string(lines.size() - kMost) + " more";
    throw OtherStudy(member, message);
}

// A study takes an older one over once, with its first part. A later part may name that file
// again, but no other one.
inline void require_taken_over(const std::filesystem::path& folder, const Study& study,
                               const std::filesystem::path& older) {
    const auto& taken = detail::field(study.identity, "warm_start");
    const bool none = taken.kind == detail::Json::Kind::Null;
    const auto sum = file_sum(older);
    if (!none && detail::field(taken, "sha256").text() == sum)
        return;
    throw OtherStudy("warm_start",
                     "warm_start: the study in " + folder.string() + " has taken over " +
                         (none ? std::string("no older one") : shown_value(&taken)) +
                         ", this run has " + older.string() + " with the sum " + sum +
                         "; only a new folder can take that over");
}

// ---- the first commit ----

inline TrialLayout study_layout(const cli::PreparedStudy& prepared) {
    const auto& options = prepared.options;
    TrialLayout layout;
    layout.parameters = layout_parameters(prepared.space);
    layout.constraints = static_cast<std::uint32_t>(prepared.constraints.size());
    // A trial that ends early lists only the metrics that were asked for by name.
    std::map<std::string, bool> metrics;
    for (const auto& name : options.recorded_metrics)
        metrics[name] = true;
    const auto add = [&](const MetricExpression& expression) {
        for (const auto& name : expression.identifiers())
            metrics.emplace(name, false);
    };
    add(prepared.objective);
    for (const auto& constraint : prepared.constraints)
        add(constraint);
    for (const auto& [name, always] : metrics)
        layout.metrics.push_back({name, always});
    if (options.pruner != PrunerKind::None)
        layout.rungs = static_cast<std::uint32_t>(options.pruner_rungs.size());
    layout.return_blocks = options.pbo_blocks;
    layout.tpe = options.sampler == "tpe";
    if (layout.tpe)
        layout.tpe_history_switch = options.tpe_config.history_switch;
    layout.row_space = options.row_space;
    layout.space_hash = options.space_hash;
    if (options.row_space != cli::RowSpace::kNone)
        layout.space = options.space_json;
    return layout;
}

// Begins a study, or makes sure that this run can go on with the one in the folder and makes the
// joins that are due. Gives the strategy of this part.
inline detail::Json begin_part(const cli::PreparedStudy& prepared, StudyWriter& writer,
                               const Tell& tell, detail::Json settings) {
    auto identity = study_identity(prepared, std::move(settings));
    auto strategy = strategy_json(prepared);
    if (writer.study() && writer.study()->state) {
        // Whether the older study is the same was asked before anything was loaded.
        identity.members["warm_start"] = detail::field(writer.study()->identity, "warm_start");
        require_same_study(writer.folder(), *writer.study(), identity, strategy,
                           prepared.options.accept_new_strategy);
        if (!prepared.options.no_join)
            join_due(writer, true, tell);
        return strategy;
    }
    // A part that was killed before its first state has left nothing but its settings.
    if (writer.study() && !prepared.options.warm_history &&
        detail::field(writer.study()->identity, "warm_start").kind != detail::Json::Kind::Null)
        throw OtherStudy("warm_start",
                         "the study in " + writer.folder().string() +
                             " was stopped before it had taken its older study over; give that "
                             "file once more with --warm-start");
    Study study;
    study.id = new_study_id();
    if (prepared.options.warm_history) {
        study.first_id = prepared.options.warm_history->next_id;
        study.strategies = builds_of(*prepared.options.warm_history);
    }
    study.identity = std::move(identity);
    study.layout = study_layout(prepared);
    const RowTable fits(study.layout.columns());
    add_build(study.strategies, strategy, study.first_id);
    const auto changes = writer.commit(std::move(study));
    tell(*writer.study(), changes);
    return strategy;
}

// Keeps in the study from which trial on another strategy or version of the optimizer counts.
inline void note_strategy(Session& session, detail::Json strategy) {
    auto& counted = session.study().strategies.items;
    if (same_entry(counted.back(), strategy))
        return;
    strategy.members["from_id"] = decimal_json(session.first_id());
    if (detail::field(counted.back(), "from_id").text() ==
        detail::field(strategy, "from_id").text())
        counted.pop_back();
    counted.push_back(std::move(strategy));
}

inline void note_sobol_builds(Session& session, cli::Options& options) {
    if (!options.sobol_descriptor)
        return;
    auto& builds = options.sobol_builds;
    auto& notes = session.notes();
    if (const auto& previous = session.prior_sobol_build()) {
        const auto current = options.sobol_descriptor->numeric_build_identity.value_or("");
        if (const auto* saved = notes.find("sobol_builds")) {
            if (!detail::sobol_detail::valid_builds(*saved, *previous, session.next_id()))
                file_damaged(session.study().state->name, "invalid Sobol build history");
            builds = *saved;
        }
        if (*previous != current) {
            if (!detail::sobol_detail::compatible_build(*previous, current))
                throw OtherStudy("sampler_settings", detail::sobol_refusal::kForeignBuild);
            options.sobol_build_changed = true;
            if (builds.items.empty() && session.inexact_from() &&
                *session.inexact_from() < session.next_id())
                builds.items.push_back(detail::sobol_detail::build_entry(session.next_id(), current));
            else
                detail::sobol_detail::change_build(builds, session.next_id(), *previous, current);
        }
    } else if (!builds.items.empty()) {
        session.note_inexact(decimal_number(detail::field(builds.items.at(1), "from_id")));
    }
    if (builds.items.empty()) {
        notes.members.erase("sobol_builds");
        return;
    }
    notes.members["sobol_builds"] = builds;
}

// ---- the sampler ----

// The sampler of a study, and the points that the study keeps for it and for the count of
// different ones.
class Points final {
public:
    Points(const cli::PreparedStudy& prepared, const Study& study)
        : numbers_(prepared.space, prepared.finite_cardinality),
          grid_(prepared.options.sampler == "grid") {
        const auto& options = prepared.options;
        const auto& space = prepared.space;
        const auto& size = numbers_.size();
        const bool random = options.sampler == "random";
        const bool each_once = options.sampler == "tpe" &&
            options.candidate_policy != CandidatePolicy::SamplerDefault;
        if (const auto& older = detail::field(study.identity, "warm_start");
            older.kind != detail::Json::Kind::Null)
            older_trials_ = decimal_number(detail::field(older, "trials"));
        all_ = each_once || (!grid_ && size && *size <= kMostPointsAsBits);
        if (all_ || (older_trials_ != 0 && (grid_ || random)))
            tried_ = std::make_shared<TriedPoints>(size, all_);

        if (grid_) {
            proposer_ = std::make_unique<GridPoints>(space, tried_);
        } else if (random) {
            proposer_ = std::make_unique<RandomPoints>(
                space, continuation_seed(options.seed, older_trials_), numbers_, tried_);
        } else if (options.sampler == "candidates") {
            // Every new trial has a higher id than the one before it, so the list is read once.
            const auto cursor =
                std::make_shared<detail::CandidateListCursor>(*options.candidate_list, space);
            proposer_ = std::make_unique<PointsById>(
                [list = options.candidate_list, cursor](std::uint64_t id) {
                    cursor->skip_to(id);
                    return cursor->next();
                });
        } else if (options.sampler == "sobol") {
            const auto sampler = std::make_shared<const SobolSampler>(
                space, options.seed, *detail::sobol_scramble_from_name(options.sobol_scramble),
                0, 0);
            proposer_ = std::make_unique<PointsById>(
                [sampler](std::uint64_t id) -> std::optional<Candidate> {
                    return sampler->at(id);
                },
                options.sobol_descriptor->numeric_build_identity.value_or(""));
        } else if (options.sampler == "tpe") {
            // The study counts its trials itself, so the sampler gets no limit.
            tpe_ = std::make_unique<TpeSampler>(
                space, options.seed,
                options.direction == cli::Direction::kMaximize ? ObjectiveDirection::Maximize
                                                               : ObjectiveDirection::Minimize,
                0, options.tpe_config,
                each_once ? CandidatePolicy::WithoutReplacement
                          : CandidatePolicy::SamplerDefault);
            numeric_build_ = detail::sampler_checkpoint_numeric_identity(tpe_->sampler_state());
            if (each_once)
                tpe_->reserve_in(tried_);
            proposer_ = std::make_unique<TpePoints>(*tpe_);
        } else {
            throw TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "sampler"}},
                "a study with the sampler " + options.sampler + " can't be kept in a folder");
        }
    }

    Points(const Points&) = delete;
    Points& operator=(const Points&) = delete;

    const PointNumbers& numbers() const noexcept { return numbers_; }
    const std::shared_ptr<TriedPoints>& tried() const noexcept { return tried_; }
    Proposer& proposer() const noexcept { return *proposer_; }
    // Only for TPE.
    const std::string& numeric_build() const noexcept { return numeric_build_; }
    std::uint64_t duplicates_skipped() const {
        return tpe_ ? tpe_->duplicate_proposals_skipped() : 0;
    }

    // TPE learns the trials of the older study. Their points have to stand in the study's own
    // files by then.
    void learn(const cli::Options& options) {
        const auto& older = *options.warm_history;
        // Only batches without a lag leave a state behind that another study can take up.
        learn(older.trials, options.schedule == "rolling" || options.batch_lag != 0
                                ? std::string() : older.sampler_state);
    }
    void learn(std::shared_ptr<const WarmStartSource> trials, const std::string& state = {}) {
        if (!tpe_)
            return;
        try {
            tpe_->warm_start(std::move(trials), state);
        } catch (const std::exception& error) {
            throw detail::WarmStartError(error.what());
        }
    }

    // How many different points the study has tried, if it knows that.
    std::optional<std::uint64_t> different(const Session& session, const Study& study) const {
        if (all_)
            return session.different_points();
        if (!grid_)
            return std::nullopt;
        // The grid gives each point once, and none of the older study.
        auto points = session.trials() - older_trials_;
        for (const auto& entry : study.tried)
            points += entry.first_id < study.first_id ? entry.rows : 0;
        return points;
    }

    // Why it doesn't.
    const char* why_unknown() const noexcept {
        return numbers_.size() ? "the search space has more than 100,000,000 points"
                               : "the search space has no countable number of points";
    }

private:
    const PointNumbers numbers_;
    const bool grid_;
    std::uint64_t older_trials_ = 0;
    bool all_ = false;  // the study keeps the points of all its trials
    std::shared_ptr<TriedPoints> tried_;
    std::unique_ptr<TpeSampler> tpe_;
    std::string numeric_build_;
    std::unique_ptr<Proposer> proposer_;
};

// ---- an older study ----

inline std::int64_t report_count(const detail::Json& value, std::int64_t limit) {
    if (value.kind != detail::Json::Kind::Number)
        return kMissingCount;
    const std::string_view text = value.value;
    const auto marker = text.find_first_of("eE");
    const auto mantissa = text.substr(0, marker);
    const auto last_nonzero = mantissa.find_last_not_of("-0.");
    if (last_nonzero == std::string_view::npos)
        return 0;
    if (mantissa.front() == '-')
        return kMissingCount;

    std::int64_t exponent = 0;
    if (marker != std::string_view::npos) {
        auto power = text.substr(marker + 1);
        if (power.front() == '+')
            power.remove_prefix(1);
        const auto end = power.data() + power.size();
        const auto [stop, error] = std::from_chars(power.data(), end, exponent);
        if (error != std::errc{} || stop != end)
            return kMissingCount;
    }

    const auto whole_digits = std::min(mantissa.find('.'), mantissa.size());
    std::int64_t digits = 0;
    std::int64_t count = 0;
    for (const char character : mantissa.substr(0, last_nonzero + 1)) {
        if (character == '.')
            continue;
        const auto digit = character - '0';
        if (count > (limit - digit) / 10)
            return kMissingCount;
        count = count * 10 + digit;
        ++digits;
    }
    const auto required_exponent = digits - static_cast<std::int64_t>(whole_digits);
    if (exponent < required_exponent)
        return kMissingCount;
    while (exponent > required_exponent) {
        if (count > limit / 10)
            return kMissingCount;
        count *= 10;
        --exponent;
    }
    return count;
}

inline int trade_count(const detail::Json* report, const char* name) {
    const auto* value = report && report->kind == detail::Json::Kind::Object
        ? report->find(name) : nullptr;
    return value ? static_cast<int>(report_count(*value, std::numeric_limits<int>::max()))
                 : kMissingCount;
}

// A trial of an older study from its line. What the line doesn't say stays as `trial` has it, and
// what the study has no column for is left out. The older study can have listed the same
// constraints in another order: that of the line's own space, otherwise that of `listed`.
template <class Trial>
Trial older_trial(const TrialLayout& layout, const std::vector<std::string>& constraints,
                  std::vector<std::string> listed, const detail::Json& line, Trial trial,
                  bool& invalid_report) {
    using detail::Json;
    using Kind = Json::Kind;
    const auto find = [](const Json* owner, const char* name, Kind kind) -> const Json* {
        const auto* value = owner ? owner->find(name) : nullptr;
        return value && value->kind == kind ? value : nullptr;
    };
    const auto maybe = [](const Json& value) {
        return value.kind == Kind::Number ? std::optional<double>(value.real()) : std::nullopt;
    };
    const auto real = [&](const Json* owner, const char* name) {
        const auto* value = find(owner, name, Kind::Number);
        return value ? maybe(*value) : std::nullopt;
    };
    // A binary history has no report. JSON can have a partial one, including real zeros.
    const auto count = [&](const Json* owner, const char* name,
                           std::int64_t limit = std::numeric_limits<std::int64_t>::max()) {
        const auto* value = owner ? owner->find(name) : nullptr;
        if (!value || value->kind == Kind::Null)
            return kMissingCount;
        const auto number = report_count(*value, limit);
        if (number == kMissingCount)
            invalid_report = true;
        return number;
    };
    const auto count32 = [&](const Json* owner, const char* name) {
        constexpr auto limit = std::numeric_limits<std::int32_t>::max();
        return static_cast<std::int32_t>(count(owner, name, limit));
    };
    const auto flag = [&](const Json* owner, const char* name) {
        const auto* value = find(owner, name, Kind::Bool);
        return value && value->value == "true";
    };
    const auto text = [&](const Json* owner, const char* name) {
        const auto* value = find(owner, name, Kind::String);
        return value ? std::optional<std::string>(value->text()) : std::nullopt;
    };
    constexpr auto kNone = std::numeric_limits<double>::quiet_NaN();

    trial.status = detail::field(line, "status").text();
    trial.feasible = flag(&line, "feasible");
    trial.objective = real(&line, "objective");
    trial.total_trades = count32(&line, "total_trades");
    trial.closed_trades = trade_count(line.find("metrics"), "metrics.all.num_trades");
    trial.net_profit = real(&line, "net_profit").value_or(kNone);
    const auto* backtest = line.find("backtest");
    if (backtest && backtest->kind != Kind::Object) {
        if (backtest->kind != Kind::Null)
            invalid_report = true;
        backtest = nullptr;
    }
    trial.input_bars_processed = count(backtest, "input_bars_processed");
    trial.script_bars_processed = count(backtest, "script_bars_processed");
    trial.input_tf_seconds = count32(backtest, "input_tf_seconds");
    trial.script_tf_seconds = count32(backtest, "script_tf_seconds");
    trial.script_tf_ratio = count32(backtest, "script_tf_ratio");
    const auto* aggregation = backtest ? backtest->find("needs_aggregation") : nullptr;
    trial.aggregation_known = aggregation && aggregation->kind == Kind::Bool;
    if (aggregation && aggregation->kind != Kind::Null && !trial.aggregation_known)
        invalid_report = true;
    trial.needs_aggregation = trial.aggregation_known && aggregation->value == "true";
    trial.magnifier_sample_ticks_total = count(backtest, "magnifier_sample_ticks_total");

    if (const auto* own = find(find(find(&line, "space", Kind::Object), "objective",
                                    Kind::Object), "constraints", Kind::Array)) {
        listed.clear();
        for (const auto& item : own->items)
            listed.push_back(item.text());
    }
    if (const auto* given = find(&line, "constraint_values", Kind::Array);
        given && given->items.size() == listed.size())
        for (std::size_t place = 0; place < constraints.size(); ++place) {
            const auto found = std::find(listed.begin(), listed.end(), constraints[place]);
            if (found == listed.end())
                continue;
            trial.constraint_values[place] =
                maybe(given->items[static_cast<std::size_t>(found - listed.begin())]);
            found->clear();  // the same constraint twice has two values
        }

    if (const auto* metrics = find(&line, "metrics", Kind::Object))
        for (const auto& metric : layout.metrics)
            if (const auto* value = metrics->find(metric.name))
                trial.metrics[metric.name] = maybe(*value).value_or(kNone);
    trial.error = text(&line, "error").value_or("");
    trial.failure.code = text(&line, "failure_code");
    if (const auto* args = find(&line, "failure_args", Kind::Object))
        trial.failure.args = detail::dump_json(*args);
    trial.failure.origin = text(&line, "failure_origin").value_or("");

    if (layout.rungs) {
        const auto* pruning = find(&line, "pruning", Kind::Object);
        trial.bars_processed_total = count(pruning, "bars_processed_total");
        trial.script_bars_processed_total = count(pruning, "script_bars_processed_total");
        trial.magnifier_ticks_total = count(pruning, "magnifier_sample_ticks_total");
        trial.pruning_cut = real(pruning, "cut");
        if (const auto* scores = find(pruning, "rung_scores", Kind::Array))
            for (const auto& score : scores->items)
                if (trial.rung_scores.size() < *layout.rungs)
                    trial.rung_scores.push_back(maybe(score));
    }

    if (const auto* blocks = find(&line, "block_returns", Kind::Object);
        blocks && layout.return_blocks != 0) {
        ReturnBlockMoments moments;
        const auto status = text(blocks, "status").value_or("");
        for (const auto known : {ReturnBlocksStatus::Ok, ReturnBlocksStatus::NonPositiveEquity,
                                 ReturnBlocksStatus::Nonfinite})
            if (status == return_blocks_status_text(known))
                moments.status = known;
        if (const auto* list = find(blocks, "count", Kind::Array))
            for (const auto& item : list->items)
                moments.count.push_back(detail::json_integer(item));
        for (const auto& [name, target] :
             {std::make_pair("sum", &moments.sum), std::make_pair("m2", &moments.m2)})
            if (const auto* list = find(blocks, name, Kind::Array))
                for (const auto& item : list->items)
                    target->push_back(maybe(item).value_or(kNone));
        // Blocks of another number say nothing here.
        const auto wanted =
            moments.status == ReturnBlocksStatus::Ok ? std::size_t{layout.return_blocks} : 0;
        if (moments.status != ReturnBlocksStatus::NotRequested &&
            moments.count.size() == wanted && moments.sum.size() == wanted &&
            moments.m2.size() == wanted) {
            ReturnBlockLayout usable;
            usable.usable = true;
            trial.return_blocks = std::move(moments);
            trial.return_block_layout =
                std::make_shared<const ReturnBlockLayout>(std::move(usable));
        }
    }
    return trial;
}

// Makes the trials of the older study the first rows of this one. `blank` makes a trial from a
// candidate, as a run does; `judge` says what the study learns from it.
template <class Blank, class Judge>
void take_over(Session& session, const cli::PreparedStudy& prepared, Blank blank, Judge judge) {
    const auto& older = *prepared.options.warm_history;
    const auto& constraints = prepared.options.constraints;
    const auto& listed = older.constraints.empty() ? constraints : older.constraints;
    bool invalid_report = false;
    for (std::uint64_t row = 0; row < older.size(); ++row) {
        const auto line = older.trials->record(row);
        const auto candidate = older.trials->observation(prepared.space, row).candidate;
        const auto trial = older_trial(session.study().layout, constraints, listed, line,
                                       blank(candidate), invalid_report);
        session.take_over(trial, judge(trial));
        if (session.waiting_bytes() >= kMostWaitingBytes)
            session.flush();
    }
    session.flush();
    if (invalid_report)
        cli::say("Some report counts or flags in the older trials could not be read. "
                 "The study marks those fields as unknown.");
}

// ---- the return blocks ----

// All trials have the same blocks. Where those begin and end stands once, among the notes that
// the state keeps for the run.
inline constexpr char kBlocksNote[] = "return_blocks";

inline detail::Json block_layout_json(const ReturnBlockLayout& layout) {
    const auto list = [](const std::vector<std::int64_t>& numbers) {
        auto out = detail::array_json();
        for (const auto number : numbers)
            out.items.push_back(integer_json(number));
        return out;
    };
    auto out = detail::object_json();
    out.members["blocks"] = integer_json(layout.blocks);
    out.members["intervals"] = integer_json(layout.intervals);
    out.members["sizes"] = list(layout.n_b);
    out.members["times_ms"] = list(layout.boundary_time_ms);
    return out;
}

inline std::shared_ptr<const ReturnBlockLayout> noted_block_layout(const detail::Json& notes) {
    using detail::field;
    const auto* note = notes.find(kBlocksNote);
    if (!note)
        return nullptr;
    const auto list = [&](const char* name) {
        std::vector<std::int64_t> out;
        for (const auto& item : field(*note, name).items)
            out.push_back(detail::json_integer(item));
        return out;
    };
    ReturnBlockLayout layout;
    layout.usable = true;
    layout.blocks = static_cast<std::uint32_t>(detail::json_integer(field(*note, "blocks")));
    layout.intervals = detail::json_integer(field(*note, "intervals"));
    layout.n_b = list("sizes");
    layout.boundary_time_ms = list("times_ms");
    return std::make_shared<const ReturnBlockLayout>(std::move(layout));
}

// ---- during a part ----

// Commits, makes the joins that are due if `may_join`, and commits those too.
inline void commit_part(Session& session, StudyWriter& writer, TriedPoints* tried, bool last,
                        bool may_join, const Tell& tell) {
    const auto commit = [&] {
        const auto changes = session.commit(last);
        tell(*writer.study(), changes);
    };
    commit();
    if (!may_join)
        return;
    const auto before = *writer.study();
    std::vector<std::pair<JoinRange, FileEntry>> points;
    bool any = false;
    for (const auto& join : writer.possible_joins(before)) {
        auto joined = writer.join_if_possible(before, join);
        if (!joined)
            continue;
        if (join.kind == FileKind::kTried)
            points.emplace_back(join.range, *joined);
        replace_files(session.study(), std::move(*joined));
        any = true;
    }
    if (!any)
        return;
    commit();
    // From the back, so that the places in front stay the same.
    for (auto join = points.rbegin(); join != points.rend(); ++join)
        tried->replace(writer.folder(), before, join->first, join->second);
}

// Where the workers lay down what they have finished. The coordinator takes it in the order in
// which it came.
template <class Trial>
class Desk final {
public:
    struct Item {
        std::optional<Trial> trial;  // nothing if it wasn't run or came after a timeout
        std::exception_ptr failure;
    };

    // The program ends where there is no memory for the item: the coordinator would wait for it for
    // ever.
    void put(Item item) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        items_.push_back(std::move(item));
        came_.notify_one();
    }

    // All that came since the last call. Waits for a moment if that is nothing.
    std::deque<Item> take() {
        std::unique_lock<std::mutex> lock(mutex_);
        came_.wait_for(lock, std::chrono::milliseconds(50), [&] { return !items_.empty(); });
        return std::exchange(items_, {});
    }

    // Tells the coordinator that a trial has used up its time. Nothing can stop that trial but
    // the end of the process, and the coordinator sees to it. So this call doesn't come back.
    [[noreturn]] void time_out(const char* reason) {
        std::unique_lock<std::mutex> lock(mutex_);
        timeout_ = reason;
        for (;;)
            never_.wait(lock);
    }

    // The reason, once that has happened.
    std::optional<std::string> timeout() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return timeout_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable came_;
    std::condition_variable never_;
    std::deque<Item> items_;
    std::optional<std::string> timeout_;
};

// ---- what the user reads ----

inline detail::Json entries_json(const std::vector<FileEntry>& entries) {
    auto out = detail::array_json();
    for (const auto& entry : entries)
        out.items.push_back(entry.json());
    return out;
}

// The row that --progress-fd gets after a commit.
inline std::string commit_row(const Study& study, const FileChanges& changes) {
    auto commit = study_facts(study);
    commit.members["files_added"] = entries_json(changes.added);
    commit.members["files_replaced"] = entry_names(changes.replaced);
    auto out = detail::object_json();
    out.members["study_commit"] = std::move(commit);
    return detail::dump_json(out) + '\n';
}

// The member `study_folder` of the result. `first_new` is the first trial that no earlier part has
// proposed.
inline detail::Json part_json(const Session& session, const Study& study,
                              std::uint64_t first_new,
                              const std::optional<std::uint64_t>& last_id,
                              const FileChanges& changes,
                              const std::vector<std::string>& missing, bool rolling,
                              const char* why_uncounted) {
    using detail::Json;
    std::optional<std::uint64_t> from;
    std::string why;
    const auto inexact = [&](std::uint64_t id, const char* reason) {
        from = std::min(from.value_or(id), id);
        why += (why.empty() ? "" : "; ") + std::string(reason);
    };
    if (rolling)
        inexact(study.first_id,
                "with the rolling schedule the order in which trials finish decides what comes "
                "next");
    if (session.inexact_from())
        inexact(*session.inexact_from(),
                "the sampler's state came from another numeric build, so its points can differ "
                "in their last bits");
    const auto& counted = study.strategies.items;
    // Imported ids can have gaps. study.first_id is where the folder's own trials begin.
    if (!study.rows.empty()) {
        const auto first = study.rows.front().first_id;
        if (counted.empty() || first < decimal_number(detail::field(counted.front(), "from_id")))
            inexact(first, "the strategy build is unknown for some older trials");
    }
    // Another version of the optimizer alone changes nothing here.
    const auto other = std::adjacent_find(
        counted.begin(), counted.end(),
        [](const Json& one, const Json& next) { return !same_strategy(one, next); });
    if (other != counted.end())
        inexact(decimal_number(detail::field(other[1], "from_id")),
                "from there on another strategy library has counted");

    auto out = study_facts(study);
    out.members["first_id"] = last_id ? decimal_json(session.first_id()) : Json{};
    out.members["last_id"] = last_id ? decimal_json(*last_id) : Json{};
    out.members["first_proposed_id"] =
        session.next_id() != first_new ? decimal_json(first_new) : Json{};
    out.members["trials"] = decimal_json(session.trials_here());
    out.members["all_trials"] = decimal_json(study.trials);
    out.members["exact"] = Json::boolean(!from);
    out.members["inexact_from"] = from ? decimal_json(*from) : Json{};
    out.members["inexact_reason"] = from ? Json::string(why) : Json{};
    out.members["uncounted_reason"] = why_uncounted ? Json::string(why_uncounted) : Json{};
    out.members["files_added"] = entries_json(changes.added);
    out.members["files_replaced"] = entry_names(changes.replaced);
    out.members["files_missing"] = names_json(missing);
    return out;
}

}  // namespace pineforge::hpo::study
