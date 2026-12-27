#include "walk_options.hpp"

#include "json_object.hpp"
#include "walk_forward.hpp"

#include <pineforge/hpo/error.hpp>

#include <stdexcept>
#include <vector>

namespace pineforge::hpo::cli {
namespace {

struct ModeName {
    WalkMode mode;
    const char* name;
};

constexpr ModeName kModes[] = {
    {WalkMode::Rolling, "rolling"},
    {WalkMode::Anchored, "anchored"},
    {WalkMode::Both, "both"},
};

WalkMode parse_mode(const std::string& text) {
    for (const ModeName& known : kModes)
        if (text == known.name)
            return known.mode;
    usage_error("--wf-mode must be rolling, anchored or both");
}

std::uint32_t parse_warmup(const std::string& text, const std::string& option) {
    const std::uint64_t bars = parse_u64(text, option);
    if (bars > kMostWarmupBars)
        usage_error(option + " takes 0 to " + std::to_string(kMostWarmupBars) + " bars");
    return static_cast<std::uint32_t>(bars);
}

void refuse(bool given, const std::string& option, const std::string& reason) {
    if (given)
        usage_error("walk-forward takes no " + option + ": " + reason);
}

}  // namespace

const char* walk_forward_help() {
    return "Walk-forward options (walk-forward also takes the options of run, but not --output,\n"
           "--trials-file, --trade-start-ms, --window-start-ms, --window-end-ms, --warm-start and\n"
           "--scheduler-stats):\n"
           "  --output-dir DIR            folder for the results of every window; after a break\n"
           "                              the same command goes on where it stopped\n"
           "  --wf-mode rolling|anchored|both\n"
           "                              the training moves along (default), or keeps its start\n"
           "                              and grows\n"
           "  --wf-train LENGTH           length of a training window\n"
           "  --wf-test LENGTH            length of the test window after it\n"
           "  --wf-step LENGTH            from one test window's start to the next one's\n"
           "                              (default: --wf-test)\n"
           "  --wf-gap LENGTH             left out between a training and its test\n"
           "                              (default: none)\n"
           "                              LENGTH is 12mo, 8w, 90d or 5000bars: bars are rows of\n"
           "                              the price file, the others count in the chart timezone\n"
           "  --wf-start-ms MS            use the price file from this time on (default: all)\n"
           "  --wf-end-ms MS              use it up to this time; it counts as complete up to\n"
           "                              there, so the last test may end after its last bar\n"
           "  Both accept UTC dates and Unix times as for --trade-start-ms. The end is\n"
           "  exclusive. For a session opening the evening before, give its opening time,\n"
           "  for example 2024-06-30T22:00. Bars count by their opening.\n"
           "  --wf-warmup-bars N          chart bars before a test that only warm the strategy up\n"
           "                              (default: every one that there is)\n"
           "  --wf-train-warmup-bars N    the same before a training window (default: 0)\n"
           "  --window-plan FILE          planner library of the strategy's artifact\n"
           "  --window-plan-sha256 HEX    its SHA-256\n\n";
}

WalkOptions parse_walk_options(int argc, char** argv) {
    WalkOptions out;
    std::string run = "run";
    std::vector<char*> rest{argv[0], run.data()};
    for (int i = 2; i < argc; ++i) {
        const std::string option = argv[i];
        const auto value = [&] { return require_value(argc, argv, i, option); };
        if (option == "--output-dir")
            out.folder = value();
        else if (option == "--wf-mode")
            out.request.mode = parse_mode(value());
        else if (option == "--wf-train")
            out.request.train = parse_walk_length(value(), option);
        else if (option == "--wf-test")
            out.request.test = parse_walk_length(value(), option);
        else if (option == "--wf-step")
            out.request.step = parse_walk_length(value(), option);
        else if (option == "--wf-gap")
            out.request.gap = parse_walk_length(value(), option, true);
        else if (option == "--wf-start-ms")
            out.request.start_ms = parse_moment(value(), option, out.start_iso);
        else if (option == "--wf-end-ms")
            out.request.end_ms = parse_moment(value(), option, out.end_iso);
        else if (option == "--wf-warmup-bars")
            out.warmup_bars = parse_warmup(value(), option);
        else if (option == "--wf-train-warmup-bars")
            out.train_warmup_bars = parse_warmup(value(), option);
        else if (option == "--window-plan")
            out.planner = value();
        else if (option == "--window-plan-sha256")
            out.planner_sha256 = value();
        else
            rest.push_back(argv[i]);
    }
    out.study = parse_options(static_cast<int>(rest.size()), rest.data());
    out.study.processes = true;
    const Options& study = out.study;
    refuse(study.trade_start_ms.has_value(), "--trade-start-ms",
           "every window has its own start of trading");
    refuse(study.window.has_value(), "--window-start-ms and --window-end-ms",
           "it cuts windows of its own, and --wf-start-ms and --wf-end-ms say from which bars");
    refuse(!study.warm_start.empty(), "--warm-start", "every window searches from the beginning");
    refuse(!study.output.empty(), "--output", "its results go into --output-dir");
    refuse(!study.trials_file.empty(), "--trials-file",
           "the trials of every window go into --output-dir");
    refuse(!study.scheduler_stats.empty(), "--scheduler-stats", "it runs one search per window");
    refuse(!study.study_dir.empty(), "--study-dir", "every window has a study of its own");

    if (out.folder.empty())
        usage_error("walk-forward needs --output-dir");
    if (out.request.train.count == 0 || out.request.test.count == 0)
        usage_error("walk-forward needs --wf-train and --wf-test");
    if (out.request.step.count == 0)
        out.request.step = out.request.test;
    out.request.timezone = study.chart_timezone;
    if (study.input_timeframe.empty())
        usage_error("walk-forward needs --input-tf, the timeframe of the price file");
    if (study.max_trials == 0 && study.sampler != "grid" && study.sampler != "candidates")
        usage_error(study.sampler + " sampling needs --max-trials in a walk-forward: "
                    "--max-wall-seconds is for all its windows together");
    if (out.planner.empty())
        throw TypedHpoError<std::runtime_error>(
            "hpo_walkforward_unavailable", {{"reason", "window_plan_missing"}},
            "walk-forward needs the planner library of the strategy's artifact: "
            "--window-plan FILE and --window-plan-sha256 HEX");
    if (out.planner_sha256.empty())
        usage_error("--window-plan needs --window-plan-sha256");
    out.study.walk_directory = out.folder;
    out.study.walk_planner = out.planner;
    if (out.request.mode != WalkMode::Anchored)
        out.study.walk_modes.emplace_back("rolling");
    if (out.request.mode != WalkMode::Rolling)
        out.study.walk_modes.emplace_back("anchored");
    return out;
}

std::string walk_request_json(const WalkOptions& options) {
    const WalkRequest& request = options.request;
    JsonObject out;
    for (const ModeName& known : kModes)
        if (request.mode == known.mode)
            out.text("mode", known.name);
    return out.text("train", walk_length_text(request.train))
        .text("test", walk_length_text(request.test))
        .text("step", walk_length_text(request.step))
        .json("gap", request.gap.count == 0 ? "null" : json_text(walk_length_text(request.gap)))
        .integer("start_ms", request.start_ms)
        .integer("end_ms", request.end_ms)
        .integer("warmup_bars", options.warmup_bars)
        .integer("train_warmup_bars", options.train_warmup_bars)
        .str();
}

}  // namespace pineforge::hpo::cli
