#pragma once

// A trial as a row of a study's folder: which columns the table `trials` has, how a finished
// trial goes into them and how it comes out again. docs/study-folder.md lists the columns.

#include <pineforge/hpo/return_stats.hpp>
#include <pineforge/hpo/search_space.hpp>
#include <pineforge/hpo/types.hpp>

#include "candidate_list.hpp"
#include "failure_json.hpp"
#include "study.hpp"
#include "study_rows.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pineforge::hpo::study {

[[noreturn]] inline void unfit_trial(const std::string& why) {
    throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                          "a trial doesn't fit the table of its study: " + why);
}

// Ids and counts stand in JSON as texts, since many readers lose the digits above 2^53.
inline detail::Json decimal_json(std::uint64_t number) {
    return detail::Json::string(std::to_string(number));
}

inline std::uint64_t whole_number(const std::string& text) {
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text.front() == '0') ||
        text.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("not a whole number: " + text);
    return std::stoull(text);
}

inline std::uint64_t decimal_number(const detail::Json& value) {
    return whole_number(value.text());
}

// Counts in a report are nonnegative. A history may have kept the score but not the report.
inline constexpr std::int64_t kMissingCount = -1;

// The boolean column has no third value. Use the spare range in the signed ratio column
// when the flag is missing: -2 for a missing ratio, -3 for zero, -4 for one, and so on.
// The same operation decodes it. A known flag leaves the ratio (including -1) alone.
inline constexpr std::int64_t ratio_without_flag(std::int64_t value) {
    return -3 - value;
}

// What is the same for all trials of a study. It stands once in study.json, not in the rows.
struct TrialLayout {
    struct Parameter {
        std::string name;
        ParameterType type = ParameterType::Integer;
        // Only for a parameter with a list of choices. Its column holds places in this list.
        std::vector<ParameterValue> choices;

        ColumnType column() const {
            if (!choices.empty())
                return ColumnType::kUnsigned;
            if (type == ParameterType::Real)
                return ColumnType::kReal;
            return type == ParameterType::Boolean ? ColumnType::kBoolean : ColumnType::kInteger;
        }

        std::uint64_t cell(const ParameterValue& value) const {
            if (!choices.empty()) {
                for (std::size_t place = 0; place < choices.size(); ++place)
                    if (same(choices[place], value))
                        return place;
            } else if (const auto* whole = std::get_if<std::int64_t>(&value);
                       whole && type == ParameterType::Integer) {
                return static_cast<std::uint64_t>(*whole);
            } else if (const auto* real = std::get_if<double>(&value);
                       real && type == ParameterType::Real && std::isfinite(*real)) {
                return bits_of(*real);
            } else if (const auto* flag = std::get_if<bool>(&value);
                       flag && type == ParameterType::Boolean) {
                return *flag ? 1 : 0;
            }
            unfit_trial("the parameter " + name + " has a value that it can't have");
        }

        ParameterValue value(std::uint64_t cell) const {
            if (!choices.empty()) {
                if (cell >= choices.size())
                    unfit_trial("the parameter " + name + " has no choice with this number");
                return choices[static_cast<std::size_t>(cell)];
            }
            if (type == ParameterType::Integer)
                return ParameterValue(static_cast<std::int64_t>(cell));
            if (type == ParameterType::Real)
                return ParameterValue(real_of(cell));
            return ParameterValue(cell != 0);
        }

    private:
        // Doubles by their bits: 0.0 and -0.0 are printed in different ways.
        static bool same(const ParameterValue& left, const ParameterValue& right) {
            const auto* first = std::get_if<double>(&left);
            const auto* second = std::get_if<double>(&right);
            return first && second ? bits_of(*first) == bits_of(*second) : left == right;
        }
    };

    struct Metric {
        std::string name;
        // Every trial lists it, if need be as null. The others are listed only by trials whose
        // report had a number for them.
        bool always = true;
    };

    std::vector<Parameter> parameters;  // in the order in which they were declared
    std::uint32_t constraints = 0;
    std::vector<Metric> metrics;
    std::optional<std::uint32_t> rungs;  // only with a pruner
    std::uint32_t return_blocks = 0;
    bool tpe = false;
    std::optional<std::uint64_t> tpe_history_switch;
    cli::RowSpace row_space = cli::RowSpace::kFull;
    std::string space_hash;
    std::shared_ptr<const std::string> space;  // as every line prints it

    // A column that is new in a later version may stand here only for a study whose `table` asks
    // for it. Otherwise the row files of every older study would count as damaged.
    std::vector<ColumnEntry> columns() const {
        using Type = ColumnType;
        std::vector<ColumnEntry> out{
            {"trial_id", Type::kUnsigned},
            {"status", Type::kText},
            {"feasible", Type::kBoolean},
            {"objective", Type::kReal, true},
            {"total_trades", Type::kInteger},
            {"net_profit", Type::kReal, true},
            {"backtest.input_bars_processed", Type::kInteger},
            {"backtest.script_bars_processed", Type::kInteger},
            {"backtest.input_tf_seconds", Type::kInteger},
            {"backtest.script_tf_seconds", Type::kInteger},
            {"backtest.script_tf_ratio", Type::kInteger},
            {"backtest.needs_aggregation", Type::kBoolean},
            {"backtest.magnifier_sample_ticks_total", Type::kInteger}};
        for (const auto& parameter : parameters)
            out.push_back({"parameters." + parameter.name, parameter.column()});
        out.push_back({"constraint_values", Type::kReal, true, constraints});
        for (const auto& metric : metrics) {
            if (!metric.always)
                out.push_back({"listed." + metric.name, Type::kBoolean});
            out.push_back({"metrics." + metric.name, Type::kReal, true});
        }
        out.push_back({"error", Type::kText});
        out.push_back({"failure_code", Type::kText, true});
        out.push_back({"failure_args", Type::kText, true});
        out.push_back({"failure_origin", Type::kText, true});
        out.push_back({"error_as_bytes", Type::kBoolean});
        if (rungs) {
            out.push_back({"pruning.rungs_completed", Type::kUnsigned});
            out.push_back({"pruning.bars_processed_total", Type::kInteger});
            out.push_back({"pruning.script_bars_processed_total", Type::kInteger});
            out.push_back({"pruning.magnifier_sample_ticks_total", Type::kInteger});
            out.push_back({"pruning.cut", Type::kReal, true});
            out.push_back({"pruning.rung_scores", Type::kReal, true, *rungs});
        }
        if (return_blocks != 0) {
            out.push_back({"block_returns.status", Type::kText, true});
            out.push_back({"block_returns.count", Type::kInteger, false, return_blocks});
            out.push_back({"block_returns.sum", Type::kReal, true, return_blocks});
            out.push_back({"block_returns.m2", Type::kReal, true, return_blocks});
        }
        return out;
    }

    detail::Json json() const {
        using detail::Json;
        auto out = detail::object_json();
        auto list = detail::array_json();
        for (const auto& parameter : parameters) {
            auto item = detail::object_json();
            item.members["name"] = Json::string(parameter.name);
            item.members["type"] = Json::string(
                parameter.choices.empty()
                    ? type_words().at(static_cast<std::size_t>(parameter.type))
                    : "choice");
            if (!parameter.choices.empty()) {
                auto choices = detail::array_json();
                for (const auto& choice : parameter.choices)
                    choices.items.push_back(detail::scalar_json(choice));
                item.members["choices"] = std::move(choices);
            }
            list.items.push_back(std::move(item));
        }
        out.members["parameters"] = std::move(list);
        out.members["constraints"] = Json::number(std::to_string(constraints));
        list = detail::array_json();
        for (const auto& metric : metrics) {
            auto item = detail::object_json();
            item.members["name"] = Json::string(metric.name);
            item.members["always"] = Json::boolean(metric.always);
            list.items.push_back(std::move(item));
        }
        out.members["metrics"] = std::move(list);
        out.members["rungs"] = rungs ? Json::number(std::to_string(*rungs)) : Json{};
        out.members["return_blocks"] = Json::number(std::to_string(return_blocks));
        if (tpe)
            out.members["tpe_history_switch"] =
                tpe_history_switch ? decimal_json(*tpe_history_switch) : Json{};
        out.members["row_space"] =
            Json::string(space_words().at(static_cast<std::size_t>(row_space)));
        out.members["space_hash"] = Json::string(space_hash);
        out.members["space"] = space ? Json::string(*space) : Json{};
        return out;
    }

    static TrialLayout from_json(const detail::Json& document) {
        using detail::field;
        using Kind = detail::Json::Kind;
        const auto count = [&](const detail::Json& value) {
            const auto number = detail::json_integer(value);
            if (number < 0 || number > std::numeric_limits<std::uint32_t>::max())
                throw std::out_of_range("a number of columns is out of range");
            return static_cast<std::uint32_t>(number);
        };
        const auto place = [](const std::array<const char*, 3>& words, const std::string& word) {
            const auto found = std::find(words.begin(), words.end(), word);
            if (found == words.end())
                throw std::invalid_argument("an unknown word: " + word);
            return static_cast<std::size_t>(found - words.begin());
        };
        TrialLayout out;
        for (const auto& item : field(document, "parameters").items) {
            Parameter parameter;
            parameter.name = field(item, "name").text();
            const auto type = field(item, "type").text();
            if (type != "choice") {
                parameter.type = static_cast<ParameterType>(place(type_words(), type));
            } else {
                for (const auto& choice : field(item, "choices").items)
                    parameter.choices.push_back(detail::scalar_value(choice));
                if (parameter.choices.empty())
                    throw std::invalid_argument("a list without choices");
            }
            out.parameters.push_back(std::move(parameter));
        }
        out.constraints = count(field(document, "constraints"));
        for (const auto& item : field(document, "metrics").items)
            out.metrics.push_back(
                {field(item, "name").text(), field(item, "always").value == "true"});
        if (const auto& rungs = field(document, "rungs"); rungs.kind != Kind::Null)
            out.rungs = count(rungs);
        out.return_blocks = count(field(document, "return_blocks"));
        if (const auto* history = document.find("tpe_history_switch")) {
            out.tpe = true;
            if (history->kind != Kind::Null)
                out.tpe_history_switch = decimal_number(*history);
        }
        out.row_space =
            static_cast<cli::RowSpace>(place(space_words(), field(document, "row_space").text()));
        out.space_hash = field(document, "space_hash").text();
        if (const auto& space = field(document, "space"); space.kind != Kind::Null)
            out.space = std::make_shared<const std::string>(space.text());
        return out;
    }

private:
    // In the order of ParameterType and of RowSpace.
    static const std::array<const char*, 3>& type_words() {
        static constexpr std::array<const char*, 3> words{"integer", "real", "boolean"};
        return words;
    }
    static const std::array<const char*, 3>& space_words() {
        static constexpr std::array<const char*, 3> words{"full", "hash", "none"};
        return words;
    }
};

// The parameters of a search space as the columns that they get, in the order of their declaration.
inline std::vector<TrialLayout::Parameter> layout_parameters(const SearchSpace& space) {
    std::vector<TrialLayout::Parameter> out;
    for (const auto& dimension : space.dimensions()) {
        TrialLayout::Parameter parameter;
        parameter.name = std::string(dimension_name(dimension));
        switch (dimension_kind(dimension)) {
        case DimensionKind::Integer:
            parameter.type = ParameterType::Integer;
            break;
        case DimensionKind::Real:
            parameter.type = ParameterType::Real;
            break;
        case DimensionKind::Boolean:
            parameter.type = ParameterType::Boolean;
            break;
        case DimensionKind::Categorical:
            parameter.choices = std::get<CategoricalDimension>(dimension).choices();
            break;
        }
        out.push_back(std::move(parameter));
    }
    return out;
}

// Every byte as the character with its number, and back. So a message that isn't UTF-8 can stand
// in a file and comes out with the same bytes.
inline std::string bytes_as_text(std::string_view bytes) {
    std::string out;
    for (const char character : bytes) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x80) {
            out.push_back(character);
            continue;
        }
        out.push_back(static_cast<char>(0xc0 | (byte >> 6)));
        out.push_back(static_cast<char>(0x80 | (byte & 0x3f)));
    }
    return out;
}

inline std::string text_as_bytes(std::string_view text) {
    std::string out;
    for (std::size_t at = 0; at < text.size(); ++at) {
        const auto first = static_cast<unsigned char>(text[at]);
        if (first < 0x80 || at + 1 == text.size()) {
            out.push_back(text[at]);
            continue;
        }
        const auto second = static_cast<unsigned char>(text[++at]);
        out.push_back(static_cast<char>(((first & 0x03) << 6) | (second & 0x3f)));
    }
    return out;
}

// Whether the trial's line has a member `block_returns`.
template <class Trial>
bool has_return_blocks(const Trial& trial) {
    return trial.return_blocks && trial.return_block_layout &&
        trial.return_block_layout->usable &&
        (trial.status == "ok" || trial.status == "constraint_violation");
}

// Adds a finished trial as the next row. The order is that of TrialLayout::columns.
template <class Trial>
void add_trial(const TrialLayout& layout, const Trial& trial, RowBlock& block) {
    if (trial.data_context)
        unfit_trial("it has a data context of its own");
    if (trial.candidate.values.size() != layout.parameters.size())
        unfit_trial("it has another number of parameters");
    if (trial.constraint_values.size() != layout.constraints)
        unfit_trial("it has another number of constraints");
    if (trial.pruning_enabled != layout.rungs.has_value() ||
        trial.rung_scores.size() > layout.rungs.value_or(0))
        unfit_trial("it has other rungs");

    std::size_t column = 0;
    const auto number = [&](std::int64_t value) {
        block.add(column++, static_cast<std::uint64_t>(value));
    };
    const auto flag = [&](bool value) { block.add(column++, value ? 1 : 0); };
    const auto real = [&](double value) { block.add(column++, bits_of(value)); };
    const auto maybe = [&](const std::optional<double>& value) {
        block.add(column++, value ? bits_of(*value) : kMissingReal);
    };
    const auto text = [&](std::optional<std::string_view> value) {
        block.add_text(column++, value);
    };

    block.add(column++, trial.trial_id);
    text(trial.status);
    flag(trial.feasible);
    maybe(trial.objective);
    number(trial.total_trades);
    real(trial.net_profit);
    number(trial.input_bars_processed);
    number(trial.script_bars_processed);
    number(trial.input_tf_seconds);
    number(trial.script_tf_seconds);
    number(trial.aggregation_known ? trial.script_tf_ratio
                                   : ratio_without_flag(trial.script_tf_ratio));
    flag(trial.needs_aggregation);
    number(trial.magnifier_sample_ticks_total);
    for (const auto& parameter : layout.parameters) {
        const auto* value = trial.candidate.find(parameter.name);
        if (!value)
            unfit_trial("the parameter " + parameter.name + " has no value");
        block.add(column++, parameter.cell(*value));
    }
    for (const auto& value : trial.constraint_values)
        maybe(value);
    std::size_t listed = 0;
    for (const auto& metric : layout.metrics) {
        const auto found = trial.metrics.find(metric.name);
        const bool there = found != trial.metrics.end();
        if (metric.always && !there)
            unfit_trial("the metric " + metric.name + " is missing");
        if (!metric.always)
            flag(there);
        maybe(there ? std::optional<double>(found->second) : std::nullopt);
        listed += there ? 1 : 0;
    }
    if (listed != trial.metrics.size())
        unfit_trial("it has a metric that the study doesn't know");

    auto error = detail::capped_error(trial.error);
    auto code = trial.failure.code;
    const auto args = detail::canonical_failure_args(trial.failure.args);
    const bool as_bytes = !detail::candidate_list_valid_utf8(error) ||
        (code && !detail::candidate_list_valid_utf8(*code));
    if (as_bytes) {
        error = bytes_as_text(error);
        if (code)
            code = bytes_as_text(*code);
    }
    text(error);
    text(code);
    text(args);
    text(trial.failure.origin.empty() ? std::nullopt
                                      : std::optional<std::string_view>(trial.failure.origin));
    flag(as_bytes);

    if (layout.rungs) {
        block.add(column++, trial.rung_scores.size());
        number(trial.bars_processed_total);
        number(trial.script_bars_processed_total);
        number(trial.magnifier_ticks_total);
        maybe(trial.pruning_cut);
        for (std::size_t rung = 0; rung < *layout.rungs; ++rung)
            maybe(rung < trial.rung_scores.size() ? trial.rung_scores[rung] : std::nullopt);
    }
    if (layout.return_blocks != 0) {
        const bool there = has_return_blocks(trial);
        const bool sizes = there && trial.return_blocks->status == ReturnBlocksStatus::Ok;
        if (there)
            text(return_blocks_status_text(trial.return_blocks->status));
        else
            text(std::nullopt);
        if (sizes &&
            (trial.return_blocks->count.size() != layout.return_blocks ||
             trial.return_blocks->sum.size() != layout.return_blocks ||
             trial.return_blocks->m2.size() != layout.return_blocks))
            unfit_trial("it has another number of return blocks");
        for (std::size_t place = 0; place < layout.return_blocks; ++place)
            number(sizes ? trial.return_blocks->count[place] : 0);
        for (std::size_t place = 0; place < layout.return_blocks; ++place)
            maybe(sizes ? std::optional<double>(trial.return_blocks->sum[place]) : std::nullopt);
        for (std::size_t place = 0; place < layout.return_blocks; ++place)
            maybe(sizes ? std::optional<double>(trial.return_blocks->m2[place]) : std::nullopt);
    }
}

// The trial that stands in a row. Its line is the one that the run would have printed.
template <class Trial>
Trial trial_at(const TrialLayout& layout, const RowBlock& block, std::size_t row) {
    std::size_t column = 0;
    const auto number = [&] { return static_cast<std::int64_t>(block.bits(column++, row)); };
    const auto flag = [&] { return block.bits(column++, row) != 0; };
    const auto maybe = [&]() -> std::optional<double> {
        const auto bits = block.bits(column++, row);
        return bits == kMissingReal ? std::nullopt : std::optional<double>(real_of(bits));
    };
    const auto text = [&]() -> std::optional<std::string> {
        const auto found = block.text(column++, row);
        return found ? std::optional<std::string>(*found) : std::nullopt;
    };

    Trial trial;
    trial.row_space = layout.row_space;
    trial.space_json = layout.space;
    trial.space_hash = layout.space_hash;
    trial.tpe_enabled = layout.tpe;
    trial.tpe_history_switch = layout.tpe_history_switch;
    trial.trial_id = block.bits(column++, row);
    trial.candidate.id = trial.trial_id;
    trial.status = text().value_or("");
    trial.feasible = flag();
    trial.objective = maybe();
    trial.total_trades = static_cast<int>(number());
    trial.net_profit = real_of(block.bits(column++, row));
    trial.input_bars_processed = number();
    trial.script_bars_processed = number();
    trial.input_tf_seconds = static_cast<std::int32_t>(number());
    trial.script_tf_seconds = static_cast<std::int32_t>(number());
    const auto ratio = number();
    trial.aggregation_known = ratio >= kMissingCount;
    trial.script_tf_ratio = static_cast<std::int32_t>(
        trial.aggregation_known ? ratio : ratio_without_flag(ratio));
    trial.needs_aggregation = flag();
    trial.magnifier_sample_ticks_total = number();
    for (const auto& parameter : layout.parameters)
        trial.candidate.values.emplace(parameter.name, parameter.value(block.bits(column++, row)));
    for (std::uint32_t place = 0; place < layout.constraints; ++place)
        trial.constraint_values.push_back(maybe());
    for (const auto& metric : layout.metrics) {
        const bool there = metric.always || flag();
        const auto value = real_of(block.bits(column++, row));
        if (there)
            trial.metrics.emplace(metric.name, value);
    }
    auto error = text().value_or("");
    auto code = text();
    trial.failure.args = text();
    trial.failure.origin = text().value_or("");
    if (flag()) {
        error = text_as_bytes(error);
        if (code)
            code = text_as_bytes(*code);
    }
    trial.error = std::move(error);
    trial.failure.code = std::move(code);
    if (layout.rungs) {
        trial.pruning_enabled = true;
        const auto completed = block.bits(column++, row);
        trial.bars_processed_total = number();
        trial.script_bars_processed_total = number();
        trial.magnifier_ticks_total = number();
        trial.pruning_cut = maybe();
        for (std::uint32_t rung = 0; rung < *layout.rungs; ++rung) {
            const auto score = maybe();
            if (rung < completed)
                trial.rung_scores.push_back(score);
        }
    }
    if (layout.return_blocks != 0) {
        const auto status = text();
        ReturnBlockMoments moments;
        for (const auto known : {ReturnBlocksStatus::Ok, ReturnBlocksStatus::NonPositiveEquity,
                                 ReturnBlocksStatus::Nonfinite})
            if (status && *status == return_blocks_status_text(known))
                moments.status = known;
        const bool sizes = moments.status == ReturnBlocksStatus::Ok;
        for (std::uint32_t place = 0; place < layout.return_blocks; ++place) {
            const auto count = number();
            if (sizes)
                moments.count.push_back(count);
        }
        for (auto* list : {&moments.sum, &moments.m2})
            for (std::uint32_t place = 0; place < layout.return_blocks; ++place) {
                const auto value = real_of(block.bits(column++, row));
                if (sizes)
                    list->push_back(value);
            }
        if (status) {
            // The line only asks whether there is a layout. Its times stand in the state.
            ReturnBlockLayout usable;
            usable.usable = true;
            trial.return_blocks = std::move(moments);
            trial.return_block_layout =
                std::make_shared<const ReturnBlockLayout>(std::move(usable));
        }
    }
    return trial;
}

}  // namespace pineforge::hpo::study
