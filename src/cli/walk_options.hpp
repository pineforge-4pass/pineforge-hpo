#pragma once

#include "command.hpp"
#include "walk_windows.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace pineforge::hpo::cli {

// As many chart bars as a LENGTH can have.
inline constexpr std::uint32_t kMostWarmupBars = 999'999'999;

// What `walk-forward` was asked for.
struct WalkOptions {
    Options study;  // the search that every window runs
    std::filesystem::path folder;
    WalkRequest request;
    std::string start_iso, end_iso;
    // Chart bars before a test window that only warm the strategy up: every one that there is,
    // unless somebody asks for fewer.
    std::optional<std::uint32_t> warmup_bars;
    std::uint32_t train_warmup_bars = 0;  // the same before a training window
    std::filesystem::path planner;
    std::string planner_sha256;
};

// Reads `walk-forward` with its options; argv[0] is the program's name.
WalkOptions parse_walk_options(int argc, char** argv);

// How the price file is to be cut, as one JSON object.
std::string walk_request_json(const WalkOptions& options);

}  // namespace pineforge::hpo::cli
