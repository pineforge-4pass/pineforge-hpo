#pragma once

#include "command.hpp"

#include <csignal>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace pineforge::hpo::cli {

inline std::string stop_cause(std::string_view reason, std::optional<std::uint64_t> failed,
                              std::uint64_t patience = 0) {
    if (reason == "deadline")
        return "the search reached its time limit";
    if (reason == "trial_timeout")
        return "a trial exceeded its time limit";
    if (reason == "trial_failed")
        return (failed ? "trial " + std::to_string(*failed) : "a trial") +
               " failed (--fail-fast)";
    if (reason == "no_improvement")
        return std::to_string(patience) + (patience == 1 ? " trial" : " trials") +
               " without an improvement";
    if (reason == "cancelled") {
        switch (signal_cancelled.load(std::memory_order_relaxed)) {
        case SIGINT: return "Ctrl-C (SIGINT)";
        case SIGTERM: return "received SIGTERM";
        }
    }
    return "the run was cancelled";
}

inline std::uint64_t requested_trials(const Options& options,
                                      std::optional<std::uint64_t> cardinality) {
    if (options.max_trials)
        return options.max_trials;
    return options.sampler == "grid" ? cardinality.value_or(0) : 0;
}

// Keep an option on one line and quote it for a shell, even with spaces or apostrophes.
inline std::string path_argument(const std::filesystem::path& path) {
    std::string quoted = "'";
    for (const char c : path.native()) {
        if (static_cast<unsigned char>(c) < ' ' || c == 127)
            return {};
        if (c == '\'')
            quoted += "'\\''";
        else
            quoted += c;
    }
    return quoted + "'";
}

// Only after the writer has succeeded. A stream such as /dev/null keeps no history.
inline bool saved_history(const std::filesystem::path& path) {
    std::error_code error;
    return !path.empty() && std::filesystem::is_regular_file(path, error) &&
           std::filesystem::file_size(path, error) > 0 && !error;
}

inline std::string continue_search(const Options& options, std::uint64_t completed,
                                   std::uint64_t remaining, bool space_used) {
    const auto budget = remaining ? " --max-trials " + std::to_string(remaining) : "";
    if (!options.study_dir.empty()) {
        const auto folder = path_argument(options.study_dir);
        return "Continue with " + (folder.empty() ? "the same --study-dir" :
                                   "--study-dir " + folder) + budget + ".";
    }
    if (options.sampler == "candidates" || options.sampler == "dlib_global")
        return "Run the search again from the beginning.";
    if (space_used && options.sampler != "sobol")
        return "Every setting has already been tried.";

    // Rows alone have neither earlier parts nor a Sobol descriptor. A result with
    // --trials-out all keeps both, even when its individual rows omit the space.
    std::string source;
    if ((completed || options.warm_history) && options.trials_out == "all" &&
        saved_history(options.output))
        source = path_argument(options.output);
    const bool rows_only = source.empty();
    if (rows_only && completed && !options.warm_history && options.sampler != "sobol" &&
        options.row_space == RowSpace::kFull && saved_history(options.trials_file))
        source = path_argument(options.trials_file);
    const bool redirected = source.empty() && options.output.empty() &&
                            options.trials_out == "all" && (completed || options.warm_history);
    if (source.empty() && !redirected)
        return "To keep a resumable result, rerun with --trials-out all and --output FILE.";

    // A launcher may save stdout after this process exits. Don't promise it did.
    const std::string next = redirected
        ? "If you saved the result, run again with --warm-start FILE" + budget
        : "Run again with --warm-start " + source + budget;
    const std::string suffix = rows_only && !redirected ? " Give --trials-file a new name." : "";
    if (options.sampler == "grid")
        return next + " to skip settings already tried." + suffix;
    if (options.sampler == "random")
        return next + " for fresh random draws that skip the saved settings." + suffix;
    if (options.sampler == "tpe")
        return next + " so TPE can learn from the saved history." + suffix;
    return next + " to continue at the next Sobol index.";
}

}  // namespace pineforge::hpo::cli
