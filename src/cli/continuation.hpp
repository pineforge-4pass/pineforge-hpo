#pragma once

#include <pineforge/hpo/error.hpp>

#include "editor_text.hpp"
#include "json.hpp"
#include "sha256.hpp"
#include "work_file.hpp"
#include "../core/sampler_checkpoint.hpp"

#include <pineforge/hpo/sampler.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace pineforge::hpo::detail {

inline constexpr int space_hash_version = 1;

class WarmStartError : public TypedHpoError<> {
public:
    explicit WarmStartError(const std::string& message)
        : TypedHpoError<>("hpo_warm_start_rejected", {}, "warm-start incompatible: " + message) {}
};

class SpaceExhausted : public TypedHpoError<> {
public:
    SpaceExhausted()
        : TypedHpoError<>(
              "hpo_space_exhausted", {}, "space exhausted: every parameter vector was tried") {}
};

inline const Json& field(const Json& document, const std::string& name) {
    const auto* value = document.find(name);
    if (!value)
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "missing " + name);
    return *value;
}

inline Json object_json() {
    Json result;
    result.kind = Json::Kind::Object;
    return result;
}

inline Json array_json() {
    Json result;
    result.kind = Json::Kind::Array;
    return result;
}

inline std::string dump_json(const Json& document) {
    switch (document.kind) {
    case Json::Kind::Null: return "null";
    case Json::Kind::Bool:
    case Json::Kind::Number: return document.value;
    case Json::Kind::String: {
        std::ostringstream output;
        output << '"';
        for (const auto character : document.value) {
            const auto byte = static_cast<unsigned char>(character);
            if (character == '"' || character == '\\')
                output << '\\' << character;
            else if (character == '\b')
                output << "\\b";
            else if (character == '\f')
                output << "\\f";
            else if (character == '\n')
                output << "\\n";
            else if (character == '\r')
                output << "\\r";
            else if (character == '\t')
                output << "\\t";
            else if (byte < 0x20)
                output << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                       << static_cast<unsigned>(byte) << std::dec;
            else
                output << character;
        }
        output << '"';
        return output.str();
    }
    case Json::Kind::Array:
    case Json::Kind::Object: {
        const bool array = document.kind == Json::Kind::Array;
        std::string output = array ? "[" : "{";
        std::size_t index = 0;
        if (array) {
            for (const auto& item : document.items) {
                if (index++)
                    output += ',';
                output += dump_json(item);
            }
        } else {
            for (const auto& entry : document.members) {
                if (index++)
                    output += ',';
                output += dump_json(Json::string(entry.first)) + ':' + dump_json(entry.second);
            }
        }
        return output + (array ? "]" : "}");
    }
    }
    throw TypedHpoError<std::logic_error>("hpo_invariant", {}, "invalid JSON kind");
}

inline Json scalar_json(const ParameterValue& value) {
    return std::visit([](const auto& scalar) {
        using Scalar = std::decay_t<decltype(scalar)>;
        if constexpr (std::is_same_v<Scalar, std::string>)
            return Json::string(scalar);
        else if constexpr (std::is_same_v<Scalar, bool>)
            return Json::boolean(scalar);
        else {
            auto text = serialize_parameter_value(ParameterValue(scalar));
            if constexpr (std::is_same_v<Scalar, double>) {
                if (text.find_first_of(".eE") == std::string::npos)
                    text += ".0";
            }
            return Json::number(std::move(text));
        }
    }, value);
}

inline std::int64_t json_integer(const Json& value) {
    if (value.kind != Json::Kind::Number || value.value.find_first_of(".eE") != std::string::npos)
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "expected int64 JSON integer");
    std::size_t consumed = 0;
    std::int64_t parsed;
    try {
        parsed = std::stoll(value.value, &consumed);
    } catch (const std::out_of_range& error) {
        throw TypedHpoError<std::out_of_range>(
            "hpo_study_spec_invalid", {{"reason", "study"}}, error.what());
    } catch (const std::invalid_argument& error) {
        throw TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "study"}}, error.what());
    }
    if (consumed != value.value.size())
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "invalid integer");
    return parsed;
}

inline std::uint64_t json_id(const Json& value) {
    if (value.kind != Json::Kind::Number || value.value.empty() || value.value.front() == '-' ||
        value.value.find_first_of(".eE") != std::string::npos)
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "expected uint64 trial_id");
    std::size_t consumed = 0;
    std::uint64_t parsed;
    try {
        parsed = std::stoull(value.value, &consumed);
    } catch (const std::out_of_range& error) {
        throw TypedHpoError<std::out_of_range>(
            "hpo_study_spec_invalid", {{"reason", "study"}}, error.what());
    } catch (const std::invalid_argument& error) {
        throw TypedHpoError<std::invalid_argument>(
            "hpo_study_spec_invalid", {{"reason", "study"}}, error.what());
    }
    if (consumed != value.value.size() || parsed == std::numeric_limits<std::uint64_t>::max())
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "trial_id leaves no continuation ID");
    return parsed;
}

inline ParameterValue scalar_value(const Json& value) {
    if (value.kind == Json::Kind::String)
        return value.text();
    if (value.kind == Json::Kind::Bool)
        return value.value == "true";
    if (value.kind == Json::Kind::Number) {
        if (value.value.find_first_of(".eE") == std::string::npos)
            return json_integer(value);
        return value.real();
    }
    throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                            "expected scalar parameter");
}

inline Json recorded_space(const SearchSpace& space, const std::string& expression,
                           const std::string& direction,
                           const std::vector<std::string>& constraints) {
    auto result = object_json();
    auto parameters = object_json();
    for (const auto& dimension : space.dimensions()) {
        auto parameter = object_json();
        std::visit([&](const auto& item) {
            using Item = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<Item, IntegerDimension> ||
                          std::is_same_v<Item, RealDimension>) {
                parameter.members["kind"] = Json::string(
                    std::is_same_v<Item, IntegerDimension> ? "integer" : "real");
                parameter.members["low"] = scalar_json(item.low());
                parameter.members["high"] = scalar_json(item.high());
                parameter.members["log"] = Json::boolean(item.log());
                if constexpr (std::is_same_v<Item, IntegerDimension>)
                    parameter.members["step"] = scalar_json(item.step());
                else
                    parameter.members["step"] = item.step() ? scalar_json(*item.step()) : Json{};
            } else if constexpr (std::is_same_v<Item, BooleanDimension>) {
                parameter.members["kind"] = Json::string("boolean");
            } else {
                parameter.members["kind"] = Json::string("categorical");
                auto choices = array_json();
                for (const auto& choice : item.choices())
                    choices.items.push_back(scalar_json(choice));
                parameter.members["choices"] = std::move(choices);
            }
        }, dimension);
        parameters.members[std::string(dimension_name(dimension))] = std::move(parameter);
    }
    result.members["parameters"] = std::move(parameters);
    auto objective = object_json();
    objective.members["expression"] = Json::string(expression);
    objective.members["direction"] = Json::string(direction);
    auto constraint_array = array_json();
    for (const auto& constraint : constraints)
        constraint_array.items.push_back(Json::string(constraint));
    objective.members["constraints"] = std::move(constraint_array);
    result.members["objective"] = std::move(objective);
    return result;
}

inline std::string real_bits(double value) {
    if (value == 0.0)
        value = 0.0;
    std::uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    std::ostringstream output;
    output << std::hex << std::setw(16) << std::setfill('0') << bits;
    return output.str();
}

inline Json canonical_scalar(const Json& value) {
    auto result = array_json();
    const auto scalar = scalar_value(value);
    result.items.push_back(Json::string(std::holds_alternative<std::int64_t>(scalar)
        ? "integer" : std::holds_alternative<double>(scalar) ? "real" :
          std::holds_alternative<bool>(scalar) ? "boolean" : "string"));
    result.items.push_back(std::holds_alternative<double>(scalar)
        ? Json::string(real_bits(std::get<double>(scalar))) : scalar_json(scalar));
    if (std::holds_alternative<std::int64_t>(scalar))
        result.items.back() = Json::string(std::to_string(std::get<std::int64_t>(scalar)));
    return result;
}

inline std::string canonical_space(const Json& space) {
    auto result = object_json();
    result.members["space_hash_version"] = Json::number(std::to_string(space_hash_version));
    auto parameters = object_json();
    if (field(space, "parameters").kind != Json::Kind::Object)
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "parameters must be an object");
    for (const auto& entry : field(space, "parameters").members) {
        const auto& source = entry.second;
        auto parameter = object_json();
        const auto kind = field(source, "kind").text();
        parameter.members["kind"] = Json::string(kind);
        if (kind == "integer" || kind == "real") {
            for (const auto* name : {"low", "high", "step"}) {
                const auto& number = field(source, name);
                parameter.members[name] = number.kind == Json::Kind::Null ? Json{} :
                    Json::string(kind == "integer" ? std::to_string(json_integer(number)) :
                                                 real_bits(number.real()));
            }
            parameter.members["log"] = field(source, "log");
            if (parameter.members["log"].kind != Json::Kind::Bool)
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}}, "log must be boolean");
        } else if (kind == "categorical") {
            auto choices = array_json();
            if (field(source, "choices").kind != Json::Kind::Array)
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}}, "choices must be an array");
            for (const auto& choice : field(source, "choices").items)
                choices.items.push_back(canonical_scalar(choice));
            parameter.members["choices"] = std::move(choices);
        } else if (kind != "boolean") {
            throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                    "unknown parameter kind");
        }
        parameters.members[entry.first] = std::move(parameter);
    }
    result.members["parameters"] = std::move(parameters);
    const auto& source = field(space, "objective");
    auto objective = object_json();
    objective.members["expression"] = field(source, "expression");
    objective.members["direction"] = field(source, "direction");
    field(source, "expression").text();
    field(source, "direction").text();
    auto constraints = field(source, "constraints");
    if (constraints.kind != Json::Kind::Array)
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "constraints must be an array");
    for (const auto& constraint : constraints.items)
        constraint.text();
    std::sort(constraints.items.begin(), constraints.items.end(), [](const auto& left,
                                                                  const auto& right) {
        return left.text() < right.text();
    });
    objective.members["constraints"] = std::move(constraints);
    result.members["objective"] = std::move(objective);
    return dump_json(result);
}

inline std::string space_hash(const Json& space) { return sha256(canonical_space(space)); }

inline double symbol_number(const Json& value, const std::string& name) {
    char* end = nullptr;
    const auto number = std::strtod(value.value.c_str(), &end);
    if (value.kind != Json::Kind::Number || end != value.value.c_str() + value.value.size() ||
        !(number > 0) || !std::isfinite(number))
        throw TypedHpoError<std::runtime_error>(
            "hpo_study_spec_invalid", {{"reason", "study"}},
            "symbol feed " + name + " must be a positive finite number");
    return number;
}

// Each number in it as its value. JSON has no word on spelling: who reads a record and writes it
// again may write 1 for 1.0.
inline void numbers_by_value(Json& value) {
    if (value.kind == Json::Kind::Number)
        value = Json::string(real_bits(value.real()));
    for (auto& member : value.members)
        numbers_by_value(member.second);
    for (auto& item : value.items)
        numbers_by_value(item);
}

// `by_value` is for two records beside each other. The digest that a result holds is of the record
// as the runner prints it.
inline std::string symbol_feeds_identity(const Json* record, bool by_value = false) {
    if (!record)
        return {};
    auto normalized = *record;
    const auto* symbols = normalized.kind == Json::Kind::Object ? normalized.find("symbols") : nullptr;
    if (!symbols || symbols->kind != Json::Kind::Object)
        throw TypedHpoError<std::runtime_error>(
            "hpo_study_spec_invalid", {{"reason", "study"}},
            "invalid symbol feeds header record: symbols must be an object");
    for (auto& symbol : normalized.members.find("symbols")->second.members) {
        const auto* facts_record = symbol.second.kind == Json::Kind::Object ?
            symbol.second.find("facts") : nullptr;
        const auto* feeds_record = symbol.second.kind == Json::Kind::Object ?
            symbol.second.find("feeds") : nullptr;
        if (!facts_record || facts_record->kind != Json::Kind::Object ||
            !feeds_record || feeds_record->kind != Json::Kind::Object)
            throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                    "invalid symbol feeds header record for " +
                                                        symbol.first +
                                                        ": facts and feeds must be objects");
        auto& facts = symbol.second.members.find("facts")->second;
        for (const std::string name : {"mintick", "pointvalue"}) {
            const auto number = facts.members.find(name);
            if (number != facts.members.end())
                number->second = Json::string(real_bits(symbol_number(number->second, name)));
        }
    }
    if (by_value)
        numbers_by_value(normalized);
    return sha256(dump_json(normalized));
}

// The Python command asks for a history before it has read the feeds; the run compares them.
inline bool symbol_feeds_deferred(const Json& current) {
    const auto* deferred = current.find("_defer_symbol_feeds");
    return deferred && deferred->kind == Json::Kind::Bool && deferred->value == "true";
}

inline void validate_symbol_feeds_identity(const Json* parent, const Json& current,
                                           bool* difference = nullptr) {
    if (symbol_feeds_deferred(current))
        return;
    if (symbol_feeds_identity(parent, true) !=
        symbol_feeds_identity(current.find("symbol_feeds"), true)) {
        if (difference) {
            *difference = true;
            return;
        }
        throw TypedHpoError<std::runtime_error>(
            "hpo_study_spec_invalid", {{"reason", "study"}},
            "symbol feeds differ from parent (facts or feed values)");
    }
}

inline Json space_from_spec(const Json& spec) {
    const auto& strategies = field(spec, "strategies");
    if (strategies.kind != Json::Kind::Array || strategies.items.size() != 1)
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "space-info requires a single-strategy StudySpec");
    const auto& parameters = field(strategies.items.front(), "search_space");
    if (parameters.kind != Json::Kind::Object)
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "search_space must be an object");
    std::vector<Dimension> dimensions;
    for (const auto& entry : parameters.members) {
        const auto& parameter = entry.second;
        const auto kind = field(parameter, "kind").text();
        const auto* step = parameter.find("step");
        const auto* log = parameter.find("log");
        if (log && log->kind != Json::Kind::Bool)
            throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                    "log must be boolean");
        const bool logarithmic = log && log->value == "true";
        if (kind == "integer")
            dimensions.emplace_back(IntegerDimension(entry.first,
                json_integer(field(parameter, "low")), json_integer(field(parameter, "high")),
                step ? json_integer(*step) : 1, logarithmic));
        else if (kind == "real")
            dimensions.emplace_back(RealDimension(entry.first, field(parameter, "low").real(),
                field(parameter, "high").real(), step && step->kind != Json::Kind::Null ?
                std::optional<double>(step->real()) : std::nullopt, logarithmic));
        else if (kind == "boolean")
            dimensions.emplace_back(BooleanDimension(entry.first));
        else if (kind == "categorical") {
            std::vector<ParameterValue> choices;
            const auto& values = field(parameter, "choices");
            if (values.kind != Json::Kind::Array)
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}}, "choices must be an array");
            for (const auto& value : values.items)
                choices.push_back(scalar_value(value));
            dimensions.emplace_back(CategoricalDimension(entry.first, std::move(choices)));
        } else
            throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                    "unknown parameter kind");
    }
    const auto& objective = field(spec, "objective");
    if (field(objective, "kind").text() != "expression")
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "space-info requires an expression objective");
    std::vector<std::string> constraints;
    if (const auto* values = objective.find("constraints")) {
        if (values->kind != Json::Kind::Array)
            throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                    "constraints must be an array");
        for (const auto& value : values->items)
            constraints.push_back(value.text());
    }
    const auto direction = field(objective, "direction").text();
    if (direction != "maximize" && direction != "minimize")
        throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                "unknown objective direction");
    return recorded_space(SearchSpace(std::move(dimensions)),
        field(objective, "expression").text(), direction, constraints);
}

inline SearchSpace search_space_from_recorded(const Json& space) {
    auto strategy = object_json();
    strategy.members["search_space"] = field(space, "parameters");
    auto spec = object_json();
    spec.members["strategies"] = array_json();
    spec.members["strategies"].items.push_back(std::move(strategy));
    spec.members["objective"] = field(space, "objective");
    spec.members["objective"].members["kind"] = Json::string("expression");
    const auto normalized = space_from_spec(spec);
    std::vector<Dimension> dimensions;
    for (const auto& entry : field(normalized, "parameters").members) {
        const auto& parameter = entry.second;
        const auto kind = field(parameter, "kind").text();
        if (kind == "integer")
            dimensions.emplace_back(IntegerDimension(entry.first,
                json_integer(field(parameter, "low")), json_integer(field(parameter, "high")),
                json_integer(field(parameter, "step")), field(parameter, "log").value == "true"));
        else if (kind == "real") {
            const auto& step = field(parameter, "step");
            dimensions.emplace_back(RealDimension(entry.first, field(parameter, "low").real(),
                field(parameter, "high").real(), step.kind == Json::Kind::Null ? std::nullopt :
                std::optional<double>(step.real()), field(parameter, "log").value == "true"));
        } else if (kind == "boolean")
            dimensions.emplace_back(BooleanDimension(entry.first));
        else {
            std::vector<ParameterValue> choices;
            for (const auto& value : field(parameter, "choices").items)
                choices.push_back(scalar_value(value));
            dimensions.emplace_back(CategoricalDimension(entry.first, std::move(choices)));
        }
    }
    return SearchSpace(std::move(dimensions));
}

inline std::string candidate_key(const Candidate& candidate) {
    auto result = object_json();
    for (const auto& entry : candidate.values)
        result.members[entry.first] = canonical_scalar(scalar_json(entry.second));
    return dump_json(result);
}

// An internal caller supplies the exact descriptor of its already admitted catalogue.
// This contract performs no data loading, engine admission or sampler work.
class ContinuationDataContext final {
public:
    explicit ContinuationDataContext(const std::string& descriptor)
        : descriptor_(parse_json(descriptor, descriptor.size())),
          canonical_descriptor_(dump_json(descriptor_)) {
        if (field(descriptor_, "schema").text() != "pineforge-hpo-data-context/v1" ||
            field(descriptor_, "datasets").kind != Json::Kind::Object ||
            field(descriptor_, "datasets").members.empty() ||
            field(descriptor_, "bindings").kind != Json::Kind::Object)
            throw WarmStartError("invalid admitted data context");
        for (const auto& dataset : field(descriptor_, "datasets").members)
            dataset_ids_.insert(dataset.first);
        constexpr char domain[] = "pineforge:hpo:data-context:v1";
        digest_ = sha256(std::string(domain, sizeof(domain)) + canonical_descriptor_);
    }

    const std::string& canonical_descriptor() const noexcept { return canonical_descriptor_; }
    const std::string& data_context_sha256() const noexcept { return digest_; }
    const std::set<std::string>& dataset_ids() const noexcept { return dataset_ids_; }

    void validate_owner(const Json& owner, bool required = false, bool complete = false) const {
        const auto* digest = owner.find("data_context_sha256");
        if ((required || digest) && (!digest || digest->text() != digest_))
            throw WarmStartError("missing or differing data_context_sha256");
        const auto* ids = owner.find("dataset_ids");
        if (complete || ids) {
            if (!ids || ids->kind != Json::Kind::Array)
                throw WarmStartError("missing or differing dataset_ids");
            std::set<std::string> actual;
            for (const auto& id : ids->items) {
                if (!actual.insert(id.text()).second)
                    throw WarmStartError("duplicate dataset_ids");
            }
            if (actual != dataset_ids_)
                throw WarmStartError("missing or differing dataset_ids");
        }
        const auto* runtime = owner.find("applied_runtime");
        const auto* descriptor = runtime ? runtime->find("data_context") : nullptr;
        if (complete || descriptor) {
            if (!descriptor || dump_json(*descriptor) != canonical_descriptor_)
                throw WarmStartError("missing or differing data context descriptor");
        }
        if (const auto* direct = owner.find("data_context");
            direct && dump_json(*direct) != canonical_descriptor_)
            throw WarmStartError("differing data context descriptor");
        if (const auto* id = owner.find("dataset_id");
            complete && id && id->kind != Json::Kind::Null)
            throw WarmStartError("bound result cannot declare one global dataset_id");
    }

    Json row_identity(const Json& parameters) const {
        const Json* chart = nullptr;
        std::string title;
        for (const auto& binding : field(descriptor_, "bindings").members) {
            if (field(binding.second, "role").text() == "chart") {
                if (chart)
                    throw WarmStartError("data context requires one chart binding");
                title = binding.first;
                chart = &binding.second;
            }
        }
        if (!chart)
            throw WarmStartError("data context requires one chart binding");
        const auto& symbol = field(parameters, title);
        const auto& choices = field(*chart, "choices");
        if (symbol.kind != Json::Kind::String || choices.kind != Json::Kind::Array ||
            std::none_of(choices.items.begin(), choices.items.end(), [&](const auto& choice) {
                return choice.kind == Json::Kind::String && choice.text() == symbol.text();
            }))
            throw WarmStartError("trial symbol is outside the admitted binding");
        const auto& id = field(field(*chart, "datasets"), symbol.text());
        const auto& dataset = field(field(descriptor_, "datasets"), id.text());
        if (field(dataset, "symbol").text() != symbol.text())
            throw WarmStartError("trial binding contradicts dataset symbol");
        auto result = object_json();
        result.members = {{"symbol", symbol}, {"dataset_id", id},
                          {"data_context_sha256", Json::string(digest_)}};
        return result;
    }

    void annotate_row(Json& row) const {
        const auto identity = row_identity(field(row, "parameters"));
        for (const auto& item : identity.members)
            row.members[item.first] = item.second;
    }

    void validate_row(const Json& row) const {
        validate_owner(row, true);
        const auto identity = row_identity(field(row, "parameters"));
        for (const auto& item : identity.members) {
            const auto* value = row.find(item.first);
            if (!value || value->kind != Json::Kind::String || value->text() != item.second.text())
                throw WarmStartError(
                    "trial symbol or dataset_id contradicts its parameters and binding");
        }
    }

private:
    Json descriptor_;
    std::string canonical_descriptor_;
    std::string digest_;
    std::set<std::string> dataset_ids_;
};

inline bool has_warm_data_context(const Json& owner) {
    const auto* runtime = owner.find("applied_runtime");
    const auto* space = owner.find("space");
    return owner.find("data_context_sha256") || owner.find("data_context") ||
        owner.find("dataset_ids") || (runtime && runtime->find("data_context")) ||
        (owner.find("parameters") && owner.find("symbol") && owner.find("dataset_id")) ||
        (space && has_warm_data_context(*space));
}

inline void validate_warm_data_context(const Json& owner, const ContinuationDataContext* context,
                                       bool required = false, bool complete = false) {
    if (context)
        context->validate_owner(owner, required, complete);
    else if (has_warm_data_context(owner))
        throw WarmStartError("bound parent requires a data context; binding cannot be dropped");
    if (const auto* space = owner.find("space"))
        validate_warm_data_context(*space, context);
}

inline std::string read_document(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw TypedHpoError<std::runtime_error>("hpo_input_file_invalid", {},
                                                "cannot read " + path.string());
    std::string result;
    char buffer[8192];
    while (input.read(buffer, sizeof(buffer)) || input.gcount() != 0) {
        result.append(buffer, static_cast<std::size_t>(input.gcount()));
        if (result.size() > 256 * 1024 * 1024)
            throw TypedHpoError<std::runtime_error>(
                "hpo_input_file_invalid", {},
                "document exceeds 256 MiB: " + path.string());
    }
    if (input.bad())
        throw TypedHpoError<std::runtime_error>("hpo_input_file_invalid", {},
                                                "failed reading " + path.string());
    return result;
}

inline Json read_study_spec(const std::filesystem::path& path, JsonMemberOrder* order = nullptr,
                            std::size_t limit = 256 * 1024 * 1024) {
    const auto bytes = read_document(path);
    // A study named by a legacy parent has a smaller frame limit, including any mark.
    if (bytes.size() > limit)
        throw TypedHpoError<std::runtime_error>(
            "hpo_input_file_invalid", {}, "JSON frame exceeds " + std::to_string(limit) + " bytes");
    return parse_editor_json(bytes, limit, order);
}

// The states of a recorded trial; the binary form holds a state's place in this list.
inline constexpr std::array<const char*, 9> warm_states{
    "ok", "constraint_violation", "engine_error", "objective_error", "constraint_error",
    "trial_error", "trial_timeout", "pruned", "partial"};

// The recorded trials of a parent, in the order of their IDs.
class WarmTrials : public WarmStartSource {
public:
    virtual std::uint8_t state(std::uint64_t row) const = 0;  // a place in warm_states
    // What the trial records, whatever its state; NaN for nothing.
    virtual double recorded_objective(std::uint64_t row) const = 0;
    virtual Json record(std::uint64_t row) const = 0;
    virtual std::uint64_t ordinal(const SearchSpace& space, std::uint64_t row) const {
        return space.candidate_ordinal(observation(space, row).candidate);
    }
    virtual std::uint64_t tried_count() const noexcept = 0;
    virtual bool contains(const Candidate& candidate) const = 0;
    virtual std::string digest() const = 0;  // of the parent's bytes

    std::optional<double> objective(std::uint64_t row) const final {
        const auto value = recorded_objective(row);
        return state(row) == 0 && std::isfinite(value) ? std::optional<double>(value)
                                                       : std::nullopt;
    }
};

// Those of a JSON parent. What a sampler asks for is kept, a few words a trial; a whole row is
// read again from its place in the parent's text.
class JsonWarmSource final : public WarmTrials {
public:
    JsonWarmSource(KeptBytes bytes, const SearchSpace& space, const std::filesystem::path& output)
        : digest_(bytes.sha256()), bytes_(parent_text(std::move(bytes), output, offset_)),
          space_(space), columns_(space.dimensions().size()) {
        for (const auto& dimension : space_.dimensions())
            kinds_.push_back(dimension_kind(dimension));
    }

    const KeptBytes& bytes() const noexcept { return bytes_; }
    std::string_view text() const noexcept { return bytes_.view().substr(offset_); }

    // `row` is a part of bytes(), `objective` what it records, whatever its state.
    void add(std::string_view row, const Candidate& candidate, std::size_t state,
             std::optional<double> objective) {
        rows_.push_back(row);
        ids_.push_back(candidate.id);
        states_.push_back(static_cast<std::uint8_t>(state));
        objectives_.push_back(objective.value_or(std::numeric_limits<double>::quiet_NaN()));
        const auto added = cells(candidate);
        cells_.insert(cells_.end(), added.begin(), added.end());
    }

    // Behind the last row: tried_count() and contains() can answer from here on.
    void seal() {
        tried_.resize(ids_.size());
        std::iota(tried_.begin(), tried_.end(), std::uint64_t{0});
        std::sort(tried_.begin(), tried_.end(), [this](auto left, auto right) {
            return compare(row_cells(left), row_cells(right)) < 0;
        });
        tried_.erase(std::unique(tried_.begin(), tried_.end(), [this](auto left, auto right) {
            return compare(row_cells(left), row_cells(right)) == 0;
        }), tried_.end());
    }

    std::uint64_t size() const noexcept override { return ids_.size(); }
    std::uint64_t id(std::uint64_t row) const override { return ids_.at(row); }
    ParameterValue parameter(std::uint64_t row, std::size_t dimension) const override {
        const auto cell = cells_.at(row * columns_ + dimension);
        return std::visit([cell](const auto& item) -> ParameterValue {
            using Item = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<Item, IntegerDimension>) {
                return static_cast<std::int64_t>(cell);
            } else if constexpr (std::is_same_v<Item, RealDimension>) {
                double value;
                std::memcpy(&value, &cell, sizeof(value));
                return value;
            } else if constexpr (std::is_same_v<Item, BooleanDimension>) {
                return cell != 0;
            } else {
                auto value = item.choices().at(static_cast<std::size_t>(cell & ~kNegativeZero));
                if (auto* const real = std::get_if<double>(&value); real && *real == 0.0)
                    *real = cell & kNegativeZero ? -0.0 : 0.0;
                return value;
            }
        }, space_.dimensions().at(dimension));
    }
    std::uint8_t state(std::uint64_t row) const override { return states_.at(row); }
    double recorded_objective(std::uint64_t row) const override { return objectives_.at(row); }
    Json record(std::uint64_t row) const override {
        const auto text = rows_.at(row);
        bytes_.passed(text.size());
        return parse_json(text, text.size());
    }
    std::string digest() const override { return digest_; }
    std::uint64_t tried_count() const noexcept override { return tried_.size(); }
    bool contains(const Candidate& candidate) const override {
        const auto wanted = cells(candidate);
        const auto found = std::lower_bound(tried_.begin(), tried_.end(), wanted.data(),
            [this](auto row, const std::uint64_t* cells) {
                return compare(row_cells(row), cells) < 0;
            });
        return found != tried_.end() && compare(row_cells(*found), wanted.data()) == 0;
    }

private:
    // The bits of -0.0. A parent keeps the sign that its rows give a zero.
    static constexpr std::uint64_t kNegativeZero = std::uint64_t{1} << 63;

    // One word a parameter: an integer, the bits of a real, or the place of a choice with the sign
    // of a zero before it.
    std::vector<std::uint64_t> cells(const Candidate& candidate) const {
        std::vector<std::uint64_t> result;
        result.reserve(columns_);
        for (const auto& dimension : space_.dimensions()) {
            const auto& value = candidate.values.at(std::string(dimension_name(dimension)));
            const auto* const real = std::get_if<double>(&value);
            std::uint64_t cell = 0;
            if (const auto* categorical = std::get_if<CategoricalDimension>(&dimension)) {
                const auto& choices = categorical->choices();
                cell = static_cast<std::uint64_t>(
                    std::find(choices.begin(), choices.end(), value) - choices.begin());
                if (real && *real == 0.0 && std::signbit(*real))
                    cell |= kNegativeZero;
            } else if (real) {
                std::memcpy(&cell, real, sizeof(cell));
            } else if (const auto* integer = std::get_if<std::int64_t>(&value)) {
                cell = static_cast<std::uint64_t>(*integer);
            } else {
                cell = std::get<bool>(value);
            }
            result.push_back(cell);
        }
        return result;
    }
    const std::uint64_t* row_cells(std::uint64_t row) const {
        return cells_.data() + row * columns_;
    }
    // Some fixed order in which the two zeros are the same value.
    int compare(const std::uint64_t* left, const std::uint64_t* right) const {
        for (std::size_t column = 0; column < columns_; ++column) {
            const auto plain = [kind = kinds_[column]](std::uint64_t cell) {
                if (kind == DimensionKind::Categorical)
                    return cell & ~kNegativeZero;
                return kind == DimensionKind::Real && cell == kNegativeZero ? 0 : cell;
            };
            const auto a = plain(left[column]), b = plain(right[column]);
            if (a != b)
                return a < b ? -1 : 1;
        }
        return 0;
    }

    // Rows must keep pointing into stable text for replay. Reuse the original snapshot for
    // UTF-8. For UTF-16, release pages as we go and keep only the converted work file and
    // the original digest. Never inspect the converted text for another mark.
    static KeptBytes parent_text(KeptBytes source, const std::filesystem::path& output,
                                 std::size_t& offset) {
        auto rest = source.view();
        const auto encoding = take_editor_mark(rest);
        if (encoding == EditorEncoding::Utf8) {
            offset = source.view().size() - rest.size();
            return source;
        }
        const auto read = [&](char* data, std::size_t size) {
            const auto before = rest.size();
            const auto count = read_utf16(rest, encoding, data, size);
            source.passed(before - rest.size());
            return count;
        };
        return KeptBytes(read, rest.size() / 2, output, ".pineforge-hpo-parent-XXXXXX",
                         "the work file of the decoded parent result");
    }

    std::string digest_;
    std::size_t offset_ = 0;
    KeptBytes bytes_;
    SearchSpace space_;
    std::size_t columns_;
    std::vector<DimensionKind> kinds_;
    std::vector<std::string_view> rows_;
    std::vector<std::uint64_t> ids_;
    std::vector<std::uint8_t> states_;
    std::vector<double> objectives_;
    std::vector<std::uint64_t> cells_;
    std::vector<std::uint64_t> tried_;
};

// A JSON parent as it was read: the document without its trials, and where each of them stands.
struct JsonParent {
    struct Row {
        std::string_view text;
        std::optional<std::uint64_t> id;  // nothing where the row has no valid one

        // Or an error that says what is wrong with it.
        std::uint64_t valid_id() const {
            return id ? *id : json_id(field(parse_json(text, text.size()), "trial_id"));
        }
    };

    static Row row(std::string_view text, const Json& record) {
        try {
            return {text, json_id(field(record, "trial_id"))};
        } catch (const std::exception&) {
            return {text, std::nullopt};
        }
    }

    std::shared_ptr<JsonWarmSource> source;
    std::optional<Json> document;  // nothing where the text is not one JSON document
    std::vector<Row> inherited;
    std::vector<Row> trials;
};

inline KeptBytes read_json_parent(const std::filesystem::path& path,
                                  const std::filesystem::path& output) {
    const OpenFile input(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (input.get() < 0)
        throw TypedHpoError<std::runtime_error>("hpo_input_file_invalid", {},
                                                "cannot read " + path.string());
    struct stat status {};
    const auto expected = ::fstat(input.get(), &status) == 0 && status.st_size > 0
                              ? static_cast<std::uint64_t>(status.st_size) : 0;
    const auto read = [&](char* data, std::size_t size) {
        for (;;) {
            const auto count = ::read(input.get(), data, size);
            if (count >= 0)
                return static_cast<std::size_t>(count);
            if (errno != EINTR)
                throw TypedHpoError<std::runtime_error>("hpo_input_file_invalid", {},
                                                        "failed reading " + path.string());
        }
    };
    return KeptBytes(read, expected, output, ".pineforge-hpo-parent-XXXXXX",
                     "the work file of the parent result");
}

inline JsonParent parse_json_parent(KeptBytes bytes, const SearchSpace& space,
                                    const std::filesystem::path& output = {}) {
    JsonParent parent;
    parent.source = std::make_shared<JsonWarmSource>(std::move(bytes), space, output);
    const auto& kept = parent.source->bytes();
    const auto text = parent.source->text();
    try {
        parent.document = JsonParser(text, text.size()).run_rows(
            {"trials", "warm_start_trials"},
            [&](const std::string& array, std::string_view row, const Json& record) {
                (array == "warm_start_trials" ? parent.inherited : parent.trials)
                    .push_back(JsonParent::row(row, record));
                kept.passed(row.size());
            });
    } catch (const std::runtime_error&) {
        parent.inherited.clear();
        parent.trials.clear();
    }
    return parent;
}

struct WarmHistory {
    std::shared_ptr<const WarmTrials> trials;  // none where there is no parent
    bool binary = false;                       // the parent's form
    std::string sampler_state;
    std::vector<std::vector<std::optional<double>>> rung_scores;  // of the trials that have some
    // In the order in which a complete result lists them. Rows without a space of their own have
    // their constraint_values in this order.
    std::vector<std::string> constraints;
    std::uint64_t completed = 0;
    std::uint64_t feasible = 0;
    std::uint64_t next_id = 0;
    std::optional<ContinuationDataContext> data_context;
    Json engine_warnings;
    std::string warning_best_id;
    // The builds of the strategy that a complete result names, as it has them (strategy_builds.hpp).
    std::optional<Json> strategies;
    std::optional<Json> scoring_identity;
    // Whether the parent says which window its trials had: a complete result does, rows alone and
    // the binary form don't. And the window's start and end, if they had one.
    bool tells_window = false;
    std::optional<std::pair<std::int64_t, std::int64_t>> window;

    std::uint64_t size() const { return trials ? trials->size() : 0; }
    std::uint64_t tried_count() const { return trials ? trials->tried_count() : 0; }
    bool contains(const Candidate& candidate) const {
        return trials && trials->contains(candidate);
    }
    std::string source_digest() const { return trials ? trials->digest() : std::string{}; }
};

// `path` is the parent's own, for a study file that it names; its text is not read from there.
inline WarmHistory admit_json_parent(JsonParent parent, const std::filesystem::path& path,
                                     const SearchSpace& space, const Json& current_space,
                                     const ContinuationDataContext* data_context = nullptr,
                                     bool* feed_difference = nullptr) {
    WarmHistory history;
    if (data_context)
        history.data_context = *data_context;
    try {
        const auto& document = parent.document;
        const auto& kept = parent.source->bytes();
        const Json* parent_space = nullptr;
        std::optional<Json> legacy_space;
        if (document && document->kind == Json::Kind::Object && document->find("trials")) {
            validate_warm_data_context(*document, data_context, true, data_context != nullptr);
            if (const auto* state = document->find("tpe_sampler_state")) {
                history.sampler_state = state->text();
                const auto& checkpoint = history.sampler_state;
                sampler_checkpoint_payload(checkpoint);
            }
            if (const auto* builds = document->find("strategies"))
                history.strategies = *builds;
            if (const auto* warnings = document->find("engine_warnings")) {
                history.engine_warnings = *warnings;
                if (const auto* best = document->find("best_trial_id");
                    best && best->kind == Json::Kind::Number)
                    history.warning_best_id = best->value;
            }
            if (const auto* scoring = document->find("scoring_identity"))
                history.scoring_identity = *scoring;
            history.tells_window = true;
            const auto* applied = document->find("applied_runtime");
            if (const auto* window = applied ? applied->find("window") : nullptr)
                history.window.emplace(json_integer(field(*window, "start_ms")),
                                       json_integer(field(*window, "end_ms")));
            if (const auto* mode = document->find("trials_out"); mode && mode->text() != "all")
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}},
                    "summary/none result is not a complete trial history");
            if (field(*document, "trials").kind != Json::Kind::Array)
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}}, "trials must be an array");
            if (const auto* count = document->find("trials_completed"); count &&
                json_integer(*count) != static_cast<std::int64_t>(parent.trials.size()))
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}},
                    "result does not contain all completed trials");
            if (const auto* inherited = document->find("warm_start_trials");
                inherited && inherited->kind != Json::Kind::Array)
                throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid",
                                                        {{"reason", "study"}},
                                                        "warm_start_trials must be an array");
            if (const auto* warm = document->find("warm_start"); warm &&
                json_integer(field(*warm, "trials")) !=
                    static_cast<std::int64_t>(parent.inherited.size()))
                throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid",
                                                        {{"reason", "study"}},
                                                        "result is missing ancestor trials");
            parent_space = document->find("space");
            if (!parent_space) {
                if (const auto* spec = document->find("study_spec"))
                    legacy_space = space_from_spec(*spec);
                else if (const auto* source = document->find("study")) {
                    auto spec_path = std::filesystem::path(source->text());
                    if (spec_path.is_relative())
                        spec_path = path.parent_path() / spec_path;
                    legacy_space = space_from_spec(
                        read_study_spec(spec_path, nullptr, 1024 * 1024));
                }
                if (legacy_space)
                    parent_space = &*legacy_space;
            }
        } else if (!document || document->kind != Json::Kind::Array) {
            // One trial a line. A document of another shape can only be a line of its own.
            parent.inherited.clear();
            parent.trials.clear();
            for (auto rest = parent.source->text(); !rest.empty();) {
                const auto end = std::min(rest.find('\n'), rest.size());
                const auto line = rest.substr(0, end);
                rest.remove_prefix(std::min(end + 1, rest.size()));
                kept.passed(line.size());
                if (line.find_first_not_of(" \r\t") != std::string_view::npos)
                    parent.trials.push_back(JsonParent::row(line, parse_json(line, line.size())));
            }
        }
        auto rows = std::move(parent.inherited);
        rows.insert(rows.end(), parent.trials.begin(), parent.trials.end());
        if (rows.empty())
            throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid", {{"reason", "study"}},
                                                    "parent has no trials");
        const auto expected = canonical_space(current_space);
        const auto expected_hash = sha256(expected);
        const auto verify_hash = [&](const Json& owner) {
            const auto* version = owner.find("space_hash_version");
            const auto* hash = owner.find("space_hash");
            if (version && json_integer(*version) == space_hash_version && hash &&
                hash->text() != expected_hash)
                throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid",
                                                        {{"reason", "study"}},
                                                        "recorded space_hash does not match space");
        };
        if (parent_space && canonical_space(*parent_space) != expected)
            throw TypedHpoError<std::runtime_error>(
                "hpo_study_spec_invalid", {{"reason", "study"}},
                "search space or objective differs (space_hash)");
        if (parent_space)
            for (const auto& item : field(field(*parent_space, "objective"), "constraints").items)
                history.constraints.push_back(item.text());
        if (!history.scoring_identity)
            feed_difference = nullptr;
        if (parent_space && (!data_context || parent_space->find("symbol_feeds")))
            validate_symbol_feeds_identity(parent_space->find("symbol_feeds"), current_space,
                                           feed_difference);
        if (document && document->kind == Json::Kind::Object) {
            if (const auto* runtime = document->find("applied_runtime")) {
                if (!data_context || runtime->find("symbol_feeds"))
                    validate_symbol_feeds_identity(runtime->find("symbol_feeds"), current_space,
                                                   feed_difference);
            }
            if (const auto* digest = document->find("runtime_sha256");
                digest && !symbol_feeds_deferred(current_space)) {
                if (digest->text() != symbol_feeds_identity(current_space.find("symbol_feeds"))) {
                    if (!feed_difference)
                        throw TypedHpoError<std::runtime_error>(
                            "hpo_study_spec_invalid", {{"reason", "study"}},
                            "symbol feeds differ from parent (runtime_sha256)");
                    *feed_difference = true;
                }
            }
        }
        if (parent_space && document)
            verify_hash(*document);
        if (rows.size() > 1) {
            std::sort(rows.begin(), rows.end(), [](const auto& left, const auto& right) {
                return left.valid_id() < right.valid_id();
            });
        }
        std::optional<std::uint64_t> previous;
        for (const auto& row : rows) {
            kept.passed(row.text.size());
            const auto record = parse_json(row.text, row.text.size());
            const auto* recorded = record.find("space");
            if (!recorded && !parent_space)
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}},
                    "missing recorded space; compatibility cannot be proven");
            if (recorded && canonical_space(*recorded) != expected)
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}},
                    "search space or objective differs (space_hash)");
            if (recorded && (!data_context || recorded->find("symbol_feeds")))
                validate_symbol_feeds_identity(recorded->find("symbol_feeds"), current_space,
                                               feed_difference);
            verify_hash(record);
            const auto status = field(record, "status").text();
            const auto state = std::find(warm_states.begin(), warm_states.end(), status);
            if (state == warm_states.end())
                throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid",
                                                        {{"reason", "study"}},
                                                        "unknown trial status: " + status);
            Candidate candidate;
            candidate.id = json_id(field(record, "trial_id"));
            if (previous == candidate.id)
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}}, "duplicate trial_id");
            previous = candidate.id;
            history.next_id = candidate.id + 1;
            const auto& values = field(record, "parameters");
            if (values.kind != Json::Kind::Object)
                throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid",
                                                        {{"reason", "study"}},
                                                        "parameters must be an object");
            for (const auto& dimension : space.dimensions()) {
                const auto name = std::string(dimension_name(dimension));
                const auto& value = field(values, name);
                ParameterValue scalar = dimension_kind(dimension) == DimensionKind::Real
                    ? ParameterValue(value.real()) : scalar_value(value);
                if (const auto* categorical = std::get_if<CategoricalDimension>(&dimension)) {
                    if (value.kind == Json::Kind::Number && !categorical->contains(scalar)) {
                        const ParameterValue real = value.real();
                        if (categorical->contains(real))
                            scalar = real;
                    }
                }
                candidate.values.emplace(name, std::move(scalar));
            }
            if (values.members.size() != candidate.values.size() || !space.is_valid(candidate))
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}}, "invalid trial parameters");
            validate_warm_data_context(record, data_context, true);
            if (data_context)
                data_context->validate_row(record);
            try {
                if (space.finite_cardinality())
                    candidate = space.candidate_at(space.candidate_ordinal(candidate),
                                                   candidate.id);
            } catch (const std::overflow_error&) {
            }
            const auto& feasible = field(record, "feasible");
            if (feasible.kind != Json::Kind::Bool)
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}}, "feasible must be boolean");
            const auto& objective = field(record, "objective");
            const bool completed = status == "ok" || status == "constraint_violation";
            const bool is_feasible = feasible.value == "true";
            if ((status == "ok" && !is_feasible) || (status != "ok" && is_feasible))
                throw TypedHpoError<std::runtime_error>(
                    "hpo_study_spec_invalid", {{"reason", "study"}},
                    "inconsistent status/feasibility/objective");
            const auto score = objective.kind == Json::Kind::Null
                                   ? std::nullopt : std::optional<double>(objective.real());
            history.completed += completed;
            history.feasible += is_feasible;
            parent.source->add(row.text, candidate,
                               static_cast<std::size_t>(state - warm_states.begin()), score);
            std::vector<std::optional<double>> scores;
            if (const auto* pruning = record.find("pruning")) {
                if (pruning->kind != Json::Kind::Object)
                    throw TypedHpoError<std::runtime_error>("hpo_study_spec_invalid",
                                                            {{"reason", "study"}},
                                                            "pruning must be an object");
                if (const auto* rungs = pruning->find("rung_scores")) {
                    if (rungs->kind != Json::Kind::Array)
                        throw TypedHpoError<std::runtime_error>(
                            "hpo_study_spec_invalid", {{"reason", "study"}},
                            "pruning.rung_scores must be an array");
                    for (const auto& rung : rungs->items)
                        scores.push_back(rung.kind == Json::Kind::Null ? std::nullopt :
                            std::optional<double>(rung.real()));
                }
            }
            if (!scores.empty())
                history.rung_scores.push_back(std::move(scores));
        }
        parent.source->seal();
        history.trials = std::move(parent.source);
        return history;
    } catch (const std::exception& error) {
        throw WarmStartError(error.what());
    }
}

// A file of any length. `output` decides where the work file of a long one goes.
inline WarmHistory load_json_warm_history(const std::filesystem::path& path,
                                          const SearchSpace& space, const Json& current_space,
                                          const ContinuationDataContext* data_context = nullptr,
                                         const std::filesystem::path& output = {},
                                         bool* feed_difference = nullptr) {
    if (path.empty()) {
        WarmHistory history;
        if (data_context)
            history.data_context = *data_context;
        return history;
    }
    try {
        auto parent = parse_json_parent(read_json_parent(path, output), space, output);
        return admit_json_parent(std::move(parent), path, space, current_space, data_context,
                                 feed_difference);
    } catch (const WarmStartError&) {
        throw;
    } catch (const WorkFileError&) {
        throw;
    } catch (const std::exception& error) {
        throw WarmStartError(error.what());
    }
}

}

#include "warm_binary.hpp"
