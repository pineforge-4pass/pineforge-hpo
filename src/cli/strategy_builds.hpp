#pragma once

// Which builds of the strategy have made the trials of a study, and which version of the optimizer
// ran them. The result of a run names each build with the engine and the converter in it, and so
// does the folder of a study. So a run that goes on with older trials can say when they come from
// another engine or converter.

#include <pineforge/hpo/error.hpp>
#include <pineforge/hpo/strategy_plugin.hpp>

#include "continuation.hpp"
#include "sha256.hpp"
#include "study.hpp"
#include "study_trials.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifndef PINEFORGE_HPO_VERSION
#define PINEFORGE_HPO_VERSION "unknown"
#endif

namespace pineforge::hpo::study {

inline std::string file_sum(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    detail::Sha256 sum;
    std::vector<char> buffer(std::size_t{1} << 20);
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        sum.update(buffer.data(), static_cast<std::size_t>(input.gcount()));
    }
    if (!input.eof())
        throw TypedHpoError<std::runtime_error>("hpo_input_file_invalid", {},
                                                "cannot read " + path.string());
    return sum.hex_digest();
}

// What stands for a version that nobody has written down.
inline constexpr const char* kUnknownVersion = "unknown";

inline constexpr const char* kOptimizer = "pineforge_hpo_version";

// The converter that has made the C++ of a library. The manifest beside the library names it, if
// it is the manifest of just this build: the one with this key, or else with this sum.
inline std::string converter_version(const std::filesystem::path& library, const std::string& key,
                                     const std::string& library_sum, detail::Json* script) {
    using detail::field;
    try {
        const auto text = detail::read_document(library.parent_path() / "manifest.json");
        const auto manifest = detail::parse_json(text, text.size());
        if (key.empty() ? field(manifest, "plugin_sha256").text() != library_sum
                        : field(manifest, "artifact_key").text() != key)
            return kUnknownVersion;
        const auto& request = field(manifest, "request_identity");
        const auto* source = request.find("source_sha256");
        if (script && source && source->kind == detail::Json::Kind::String &&
            detail::sobol_is_sha256_hex(source->value))
            script->members["source_sha256"] = *source;
        return field(field(request, "codegen"), "version").text();
    } catch (const std::exception&) {
        // A library without such a manifest can run all the same.
    }
    return kUnknownVersion;
}

// The strategy that counts the trials of this run, and the version of the optimizer that runs it.
// The sum of a library takes some hundredths of a second, so a short search has it only where no
// key names the build.
inline detail::Json strategy_json(const cli::PreparedStudy& prepared, bool with_sum = true,
                                  detail::Json* script = nullptr) {
    using detail::Json;
    const auto& library = prepared.options.strategy;
    const auto& key = prepared.options.artifact_key;
    const auto sum = with_sum || key.empty() ? file_sum(library) : std::string{};
    std::string engine = kUnknownVersion;
    try {
        engine = prepared.plugin->engine_version().full;
    } catch (const HpoError&) {
        // A library whose engine tells no usable version can run all the same.
    }
    auto out = detail::object_json();
    out.members["artifact_key"] = key.empty() ? Json{} : Json::string(key);
    out.members["library_sha256"] = sum.empty() ? Json{} : Json::string(sum);
    out.members["engine"] = Json::string(engine);
    out.members["codegen"] = Json::string(converter_version(library, key, sum, script));
    if (script && script->members.empty())
        script->members["library_sha256"] = Json::string(sum.empty() ? file_sum(library) : sum);
    out.members[kOptimizer] = Json::string(PINEFORGE_HPO_VERSION);
    return out;
}

// The key of an artifact names its whole build. Without two keys the libraries have to be the
// same files.
inline bool same_strategy(const detail::Json& left, const detail::Json& right) {
    using detail::field;
    const auto same = [&](const char* name) {
        const auto& first = field(left, name);
        const auto& second = field(right, name);
        return first.kind != detail::Json::Kind::Null && second.kind != detail::Json::Kind::Null
            ? std::optional<bool>(first.text() == second.text()) : std::nullopt;
    };
    return same("artifact_key").value_or(same("library_sha256").value_or(false));
}

// Whether both have one entry in the list: the same strategy, run by the same version of the
// optimizer.
inline bool same_entry(const detail::Json& left, const detail::Json& right) {
    return same_strategy(left, right) &&
        detail::field(left, kOptimizer).text() == detail::field(right, kOptimizer).text();
}

// The builds that a complete result names for its trials. None if it was written before results
// had them, or if somebody has changed the list: nothing but the note below hangs on it.
inline detail::Json builds_of(const detail::WarmHistory& older) {
    using Kind = detail::Json::Kind;
    if (!older.strategies || older.strategies->kind != Kind::Array)
        return detail::array_json();
    try {
        for (const auto& build : older.strategies->items) {
            for (const auto* name : {"engine", "codegen", kOptimizer})
                (void)detail::field(build, name).text();
            for (const auto* name : {"artifact_key", "library_sha256"})
                if (const auto& value = detail::field(build, name); value.kind != Kind::Null)
                    (void)value.text();
            (void)decimal_number(detail::field(build, "from_id"));
        }
    } catch (const std::exception&) {
        return detail::array_json();
    }
    return *older.strategies;
}

// Adds the build whose trials begin at `from_id`, unless it has made the ones in front of them.
inline void add_build(detail::Json& builds, detail::Json build, std::uint64_t from_id) {
    if (!builds.items.empty() && same_entry(builds.items.back(), build)) {
        auto& sum = builds.items.back().members["library_sha256"];
        if (sum.kind == detail::Json::Kind::Null)
            sum = detail::field(build, "library_sha256");
        return;
    }
    build.members["from_id"] = decimal_json(from_id);
    builds.items.push_back(std::move(build));
}

// What a user has to know about the older trials in front of a run: that they come from another
// engine or converter, or that they don't say from which. Empty if there is nothing to say.
inline std::string note_on_older_trials(const detail::Json& builds, const detail::Json& now,
                                        bool missing_settings) {
    const auto versions = [](const detail::Json& build) {
        return "engine " + detail::field(build, "engine").text() + " and codegen " +
            detail::field(build, "codegen").text();
    };
    const std::string inputs = "which prices, timeframe and inputs were used";
    const std::string missing = missing_settings ? "the older trials don't say " + inputs : "";
    if (detail::field(now, "engine").text() == kUnknownVersion &&
        detail::field(now, "codegen").text() == kUnknownVersion)
        return missing;
    const auto mine = versions(now);
    std::vector<std::string> others;
    for (const auto& build : builds.items) {
        auto one = versions(build);
        if (one != mine && std::find(others.begin(), others.end(), one) == others.end())
            others.push_back(std::move(one));
    }
    const bool some_unnamed = builds.items.empty() ||
        decimal_number(detail::field(builds.items.front(), "from_id")) != 0;
    if (others.empty() && !some_unnamed)
        return missing;
    std::string text;
    for (const auto& one : others)
        text += (text.empty() ? "older trials were made with " : ", others with ") + one;
    if (others.empty())
        text = std::string(builds.items.empty() ? "the" : "some of the") +
            " older trials don't say which engine and codegen made them";
    else if (some_unnamed)
        text += ", and some don't say with which";
    if (missing_settings)
        text += others.empty() ? ", nor " + inputs : "; " + missing;
    return text + "; the new ones are made with " + mine +
        ". Where a version has changed what the strategy does, their numbers don't belong together";
}

}  // namespace pineforge::hpo::study
