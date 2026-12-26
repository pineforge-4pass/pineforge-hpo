// A study's folder without a strategy: made-up trials go in through the program's own code, and
// every test looks at what stands on the disk afterwards.

#define main pineforge_hpo_native_entry
#include "../src/cli/main.cpp"
#undef main
#include "../src/cli/study_tried.hpp"

#include <iterator>
#include <set>
#include <sstream>

#include <sys/wait.h>

namespace {

namespace cli = pineforge::hpo::cli;
namespace detail = pineforge::hpo::detail;
namespace study = pineforge::hpo::study;
using Path = std::filesystem::path;

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

// The code and the message of a refusal, or nothing.
template <class Work>
std::pair<std::string, std::string> refusal(Work work) {
    try {
        work();
    } catch (const pfh::HpoError& error) {
        return {error.code(), error.what()};
    }
    return {};
}

std::string read(const Path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void write(const Path& path, const std::string& bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << bytes;
    output.close();
    require(static_cast<bool>(output), "cannot write " + path.string());
}

// Writes one byte of a file anew, where it stands.
void put(const Path& path, std::size_t at, char byte) {
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(static_cast<std::streamoff>(at));
    file.put(byte);
    file.close();
    require(static_cast<bool>(file), "cannot write " + path.string());
}

char damaged(char byte, std::size_t at) {
    return static_cast<char>(byte ^ (at % 2 == 0 ? 0x01 : 0x80));
}

Path fresh(const Path& folder) {
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    return folder;
}

// For the many commits of these tests. They end a process and never the computer, so nothing has
// to reach the disk.
study::Probe quick() {
    study::Probe out;
    out.sync = false;
    return out;
}

// What the program says on standard error meanwhile.
template <class Work>
std::string said(Work work) {
    std::ostringstream out;
    auto* const before = std::cerr.rdbuf(out.rdbuf());
    try {
        work();
    } catch (...) {
        std::cerr.rdbuf(before);
        throw;
    }
    std::cerr.rdbuf(before);
    return out.str();
}

std::size_t count(const std::string& text, const std::string& part) {
    std::size_t many = 0;
    for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + 1))
        ++many;
    return many;
}

// ---- made-up trials ----

study::TrialLayout made_up_layout() {
    study::TrialLayout out;
    out.parameters = {
        {"length", pfh::ParameterType::Integer, {}},
        {"factor", pfh::ParameterType::Real, {}},
        {"both_sides", pfh::ParameterType::Boolean, {}},
        {"kind \"of\" exit", pfh::ParameterType::String,
         {std::string("fast"), std::string("sl\xc3\xb6w\n"), std::int64_t{1}, 1.0, -0.0, 0.0,
          true}}};
    out.constraints = 2;
    out.metrics = {{"max_drawdown", false}, {"net_profit", true}, {"win_rate", false}};
    out.rungs = 2;
    out.return_blocks = 4;
    out.tpe = true;
    out.tpe_history_switch = 1000;
    out.space_hash = std::string(64, 'a');
    out.space = std::make_shared<const std::string>(
        "{\"objective\":{\"expression\":\"net_profit\"},"
        "\"parameters\":{\"a \\\"b\\\"\":[1.50,2]}}");
    return out;
}

// Every member that a line can have, present and absent, comes up among a few dozen trials.
cli::TrialRecord made_up_trial(const study::TrialLayout& layout, std::uint64_t id) {
    static const char* const states[] = {"ok",          "ok",           "constraint_violation",
                                         "engine_error", "trial_timeout", "pruned"};
    cli::TrialRecord out;
    const double nothing = std::numeric_limits<double>::quiet_NaN();
    const auto number = static_cast<std::int64_t>(id % 1000);
    out.row_space = layout.row_space;
    out.space_json = layout.space;
    out.space_hash = layout.space_hash;
    out.tpe_enabled = layout.tpe;
    out.tpe_history_switch = layout.tpe_history_switch;
    out.trial_id = id;
    out.candidate.id = id;
    out.candidate.values = {{"length", number - 500},
                            {"factor", static_cast<double>(number) * 0.1 / 3.0},
                            {"both_sides", number % 2 == 0},
                            {"kind \"of\" exit",
                             layout.parameters[3].choices[static_cast<std::size_t>(id % 7)]}};
    out.status = states[id % 6];
    const bool completed = id % 6 < 3;
    out.feasible = id % 6 < 2;
    if (completed)
        out.objective = static_cast<double>(number) * 12.34 - 1000.0;
    out.constraint_values = {completed ? std::optional<double>(number / 8.0) : std::nullopt,
                             id % 4 == 0 ? std::optional<double>(nothing) : std::nullopt};
    out.metrics.emplace("net_profit", completed ? *out.objective : nothing);
    if (completed)
        out.metrics.emplace("win_rate", number / 1000.0);
    if (id % 5 == 0)
        out.metrics.emplace("max_drawdown", id % 10 == 0 ? -0.0 : 1e-300);
    out.total_trades = static_cast<int>(id % 97);
    if (completed)
        out.net_profit = *out.objective / 7.0;
    out.input_bars_processed = 5000;
    out.script_bars_processed = 1250;
    out.magnifier_sample_ticks_total = id % 3 == 0 ? 20000 : 0;
    out.input_tf_seconds = 900;
    out.script_tf_seconds = 3600;
    out.script_tf_ratio = 4;
    out.needs_aggregation = true;
    if (!completed && id % 6 != 5) {
        out.error = id % 12 == 3 ? "the strategy ended: \xff\xfe \"a\\b\"\n\x01"
                                 : "a long message " + std::string(5000, 'x') + "\xc3\xbc";
        out.failure.origin = id % 6 == 3 ? "engine" : "hpo";
        if (id % 12 != 4)
            out.failure.code = "strategy_failed";
        if (id % 24 == 3)
            out.failure.args = "{ \"b\": 2.50, \"a\": \"x\", \"c\": null }";
        else if (id % 24 == 15)
            out.failure.args = "not JSON";
    }
    out.pruning_enabled = true;
    out.rung_scores.assign(id % 6 == 5 ? 1 : 2, std::nullopt);
    out.rung_scores.front() = number / 3.0;
    out.bars_processed_total = 7500;
    out.script_bars_processed_total = 1875;
    out.magnifier_ticks_total = 30000;
    if (id % 6 == 5)
        out.pruning_cut = 333.25;
    pfh::ReturnBlockLayout blocks;
    blocks.blocks = 4;
    blocks.intervals = 1000;
    blocks.usable = id % 9 != 8;
    out.return_block_layout = std::make_shared<const pfh::ReturnBlockLayout>(blocks);
    if (completed) {
        pfh::ReturnBlockMoments moments;
        moments.status = id % 6 == 1 && id % 5 == 0 ? pfh::ReturnBlocksStatus::NonPositiveEquity
                                                    : pfh::ReturnBlocksStatus::Ok;
        moments.count = {250, 250, 249, 251};
        moments.sum = {0.1 * static_cast<double>(number), -0.25, 0.0, 1e-9};
        moments.m2 = {0.5, 0.125, 0.0, 3.0 / 7.0};
        out.return_blocks = moments;
    }
    return out;
}

// ---- a study of such trials ----

// Whether a study keeps the points that it tried, and how many points its space has.
enum class Points { kNone, kAsBits, kAsNumbers };
constexpr std::uint64_t kPointsAsBits = 997;

study::Study made_up_study(std::uint64_t next_id = 0, Points points = Points::kNone) {
    study::Study out;
    out.id = "0123456789abcdef0123456789abcdef";
    out.next_id = next_id;
    out.identity.members["seed"] = study::decimal_json(7);
    if (points != Points::kNone)
        out.identity.members["points"] =
            study::decimal_json(points == Points::kAsBits ? kPointsAsBits : 0);
    out.layout = made_up_layout();
    auto strategy = detail::object_json();
    strategy.members["from_id"] = study::decimal_json(next_id);
    strategy.members["engine"] = detail::Json::string("2.0.0");
    out.strategies.items.push_back(std::move(strategy));
    return out;
}

// The points of a study, ready to be asked, or nothing if it keeps none.
std::unique_ptr<study::TriedPoints> open_points(const Path& folder, const study::Study& of) {
    const auto* points = of.identity.find("points");
    if (!points)
        return nullptr;
    const auto space = study::decimal_number(*points);
    auto out = std::make_unique<study::TriedPoints>(
        space ? std::optional<std::uint64_t>(space) : std::nullopt, true);
    out->open(folder, of);
    return out;
}

// Every fifth trial has a point that an earlier one had already.
std::uint64_t made_up_point(const study::Study& of, std::uint64_t id) {
    const auto source = id % 5 == 4 ? id - 3 : id;
    const auto space = study::decimal_number(of.identity.members.at("points"));
    return space ? source * 7 % space : source * 0x9e3779b97f4a7c15U;
}

// The next trials, with one commit.
void add_trials(study::StudyWriter& writer, std::uint64_t many) {
    auto next = *writer.study();
    const auto tried = open_points(writer.folder(), next);
    const study::RowTable table(next.layout.columns());
    study::RowBuffer rows(table);
    std::vector<std::uint64_t> points;
    for (std::uint64_t index = 0; index < many; ++index) {
        const auto id = next.next_id + index;
        study::add_trial(next.layout, made_up_trial(next.layout, id), rows.row());
        rows.end_row();
        if (tried)
            points.push_back(made_up_point(next, id));
    }
    next.rows.push_back(writer.write_rows(next, table, rows));
    if (tried) {
        tried->add(writer, next, next.next_id, next.next_id + many - 1, std::move(points));
        tried->finish(writer, next);
    }
    next.next_id += many;
    next.trials += many;
    next.state = writer.write_state(next.next_id, "{\"made\":\"up\"}\n");
    writer.commit(std::move(next));
}

// A folder with so many trials in parts of these lengths, over and over.
Path folder_with(const Path& folder, const std::vector<std::uint64_t>& parts, int commits,
                 std::uint64_t first_id = 0, Points points = Points::kNone) {
    study::StudyWriter writer(fresh(folder), false, quick());
    writer.commit(made_up_study(first_id, points));
    for (int commit = 0; commit < commits; ++commit)
        add_trials(writer, parts[static_cast<std::size_t>(commit) % parts.size()]);
    return folder;
}

// The program itself: pineforge-hpo-native study ...
std::string command(const std::vector<std::string>& options, const Path& output) {
    std::vector<std::string> words{std::string("pineforge-hpo-native"), std::string("study")};
    words.insert(words.end(), options.begin(), options.end());
    std::vector<char*> arguments;
    for (auto& word : words)
        arguments.push_back(word.data());
    std::ofstream file(output, std::ios::binary | std::ios::trunc);
    auto* const before = std::cout.rdbuf(file.rdbuf());
    const int code = pineforge_hpo_native_entry(static_cast<int>(arguments.size()),
                                                arguments.data());
    std::cout.rdbuf(before);
    file.close();
    require(code == 0, "study " + words[2] + " ended with " + std::to_string(code));
    return read(output);
}

std::string lines(std::uint64_t first, std::uint64_t behind) {
    const auto layout = made_up_layout();
    std::string out;
    for (auto id = first; id < behind; ++id)
        out += cli::render_trial(made_up_trial(layout, id)) + '\n';
    return out;
}

// Whether the folder holds this study whole and nothing else. Gives its number of trials.
std::uint64_t whole(const Path& folder) {
    const auto found = study::read_study(folder);
    const auto files = study::check_files(folder, found, false);
    require(files.missing.empty(), "a file of the study is missing");
    std::set<std::string> named(files.right.begin(), files.right.end());
    named.insert("study.json");
    for (const auto& item : std::filesystem::directory_iterator(folder))
        require(named.erase(item.path().filename().string()) == 1,
                "a leftover: " + item.path().filename().string());
    require(named.empty(), "a file of the study isn't there");
    if (const auto tried = open_points(folder, found)) {
        std::set<std::uint64_t> points;
        for (std::uint64_t id = 0; id < found.next_id; ++id)
            points.insert(made_up_point(found, id));
        for (const auto point : points)
            require(tried->contains(point), "a tried point is lost");
        require(tried->size() == points.size(), "there are points that no trial had");
    }
    return found.trials;
}

// ---- the tests ----

// Exported rows are the lines that the run would have written, byte for byte.
void export_is_what_the_run_writes(const Path& root) {
    const auto folder = folder_with(root / "export", {1, 3, 64, 7, 200}, 40);
    const auto trials = whole(folder);
    require(trials == 8 * 275, "another number of trials");
    require(command({"export", folder.string()}, root / "all.jsonl") == lines(0, trials),
            "the exported lines are others than those of the run");
    require(command({"export", folder.string(), "--from", "66", "--to", "300"},
                    root / "some.jsonl") == lines(66, 301),
            "a range of trials is exported in another way");
    command({"join", folder.string()}, root / "join.json");
    require(whole(folder) == trials, "a join changes the number of trials");
    require(study::read_study(folder).rows.size() < 16, "files that were due weren't joined");
    require(command({"export", folder.string()}, root / "joined.jsonl") == lines(0, trials),
            "a join changes the rows");

    // The other ways to print the space and the history switch.
    const cli::RowSpace spaces[] = {cli::RowSpace::kFull, cli::RowSpace::kHash,
                                    cli::RowSpace::kNone};
    for (std::size_t way = 0; way < 3; ++way) {
        auto layout = made_up_layout();
        layout.row_space = spaces[way];
        layout.tpe = way != 0;
        layout.tpe_history_switch.reset();
        layout = study::TrialLayout::from_json(
            detail::parse_json(detail::dump_json(layout.json())));
        const study::RowTable table(layout.columns());
        study::RowBlock block(table);
        const auto trial = made_up_trial(layout, 12);
        study::add_trial(layout, trial, block);
        require(cli::render_trial(study::trial_at<cli::TrialRecord>(layout, block, 0)) ==
                    cli::render_trial(trial),
                "a line without its space is another one");
    }
}

// Changes the folder in a process of its own, which is killed in front of step number `last`.
// Gives false if it came to its end, since there aren't so many steps.
template <class Work>
bool killed_at(const Path& folder, int last, Work work) {
    const auto child = ::fork();
    require(child >= 0, "cannot start a process");
    if (child == 0) {
        int steps = 0;
        auto probe = quick();
        probe.step = [&](const char*) {
            if (++steps == last)
                ::kill(::getpid(), SIGKILL);
        };
        try {
            study::StudyWriter writer(folder, false, probe);
            work(writer);
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            ::_exit(1);
        }
        ::_exit(0);
    }
    int status = 0;
    require(::waitpid(child, &status, 0) == child, "cannot wait for a process");
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return false;
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL, "a commit failed");
    return true;
}

// Kills the process in front of every step in turn. Afterwards the folder holds either the study
// of the commit before or the new one, and the next part goes on from there.
template <class Work>
int kill_at_every_step(const Path& root, const Path& base, const std::string& after, Work work) {
    const auto before = study::read_study(base).text();
    for (int last = 1;; ++last) {
        const auto folder = root / "killed";
        std::filesystem::remove_all(folder);
        std::filesystem::copy(base, folder);
        const bool killed = killed_at(folder, last, work);
        const auto found = study::read_study(folder);
        require(found.text() == after || (killed && found.text() == before),
                "a killed commit leaves neither the old study nor the new one");
        require(study::check_files(folder, found, false).missing.empty(),
                "a killed commit loses a file");
        if (!killed)
            return last - 1;
        {
            study::StudyWriter writer(folder, false, quick());
            add_trials(writer, 5);
        }
        require(whole(folder) == found.trials + 5, "the next part counts other trials");
        require(command({"export", folder.string()}, root / "killed.jsonl") ==
                    lines(0, found.trials + 5),
                "after a kill a row is lost or stands twice");
    }
}

void a_kill_at_every_step(const Path& root) {
    const auto commit = [](study::StudyWriter& writer) { add_trials(writer, 30); };
    const auto join = [](study::StudyWriter& writer) {
        auto next = *writer.study();
        const auto due = study::due_joins(next);
        require(due.size() == 2, "sixteen small files of each kind aren't due");
        for (const auto& each : due)
            study::replace_files(next, study::join_files(writer.folder(), *writer.study(), each,
                                                         writer.probe()));
        writer.commit(std::move(next));
    };
    const auto after = [&](const Path& base, auto work) {
        const auto folder = root / "unkilled";
        std::filesystem::remove_all(folder);
        std::filesystem::copy(base, folder);
        study::StudyWriter writer(folder, false);
        work(writer);
        return writer.study()->text();
    };
    const auto bits = folder_with(root / "bits", {20}, 16, 0, Points::kAsBits);
    require(kill_at_every_step(root, bits, after(bits, commit), commit) >= 19,
            "a commit has fewer steps than there are");
    const auto numbers = folder_with(root / "numbers", {20}, 16, 0, Points::kAsNumbers);
    require(kill_at_every_step(root, numbers, after(numbers, join), join) >= 45,
            "a join has fewer steps than there are");

    // The very first commit: afterwards there is a study or none, but never half of one.
    bool killed = true;
    for (int last = 1; killed; ++last) {
        const auto folder = fresh(root / "first");
        killed = killed_at(folder, last,
                           [](study::StudyWriter& writer) { writer.commit(made_up_study()); });
        study::StudyWriter writer(folder, false);
        if (!writer.study())
            writer.commit(made_up_study());
        add_trials(writer, 5);
        require(whole(folder) == 5, "a killed first commit leaves half a study");
    }
}

// One changed byte anywhere and a cut anywhere are found, and the file is named.
void a_changed_byte_and_a_cut(const Path& root) {
    const auto damage = [](const Path& folder, const std::vector<std::string>& names) {
        const auto refused = [&](const std::string& name, const std::string& what) {
            const auto [code, message] = refusal(
                [&] { study::check_files(folder, study::read_study(folder), false); });
            const bool unknown = name == "study.json" && code == "hpo_study_format_unsupported";
            require(unknown || (code == "hpo_study_file_damaged" &&
                                message.find(name) != std::string::npos),
                    what + " in " + name + " isn't refused: " + code + ' ' + message);
        };
        for (const auto& name : names) {
            const auto right = read(folder / name);
            for (std::size_t at = 0; at < right.size(); ++at) {
                put(folder / name, at, damaged(right[at], at));
                refused(name, "byte " + std::to_string(at));
                put(folder / name, at, right[at]);
            }
            for (std::size_t size = 0; size < right.size(); size += size < 64 ? 1 : 61) {
                write(folder / name, right.substr(0, size));
                refused(name, "a cut at " + std::to_string(size));
            }
            write(folder / name, right + '\n');
            refused(name, "a byte more");
            write(folder / name, right);
        }
        whole(folder);
    };
    const auto numbers = folder_with(root / "numbers", {3, 2}, 2, 0, Points::kAsNumbers);
    std::vector<std::string> names{"study.json"};
    const auto files = study::check_files(numbers, study::read_study(numbers), false);
    names.insert(names.end(), files.right.begin(), files.right.end());
    require(names.size() == 6, "another number of files");
    damage(numbers, names);
    const auto bits = folder_with(root / "bits", {3, 2}, 2, 0, Points::kAsBits);
    damage(bits, {study::read_study(bits).tried.front().name});

    // A joined file is read back before anything names it.
    const auto base = folder_with(root / "joined", {20}, 16);
    const auto before = read(base / "study.json");
    study::Probe probe;
    probe.step = [&](const char* step) {
        if (std::string(step) != "sync")
            return;
        const auto path = base / "rows-0-319.pfr.tmp";
        auto bytes = read(path);
        bytes[bytes.size() / 2] = static_cast<char>(bytes[bytes.size() / 2] ^ 0x10);
        write(path, bytes);
    };
    {
        study::StudyWriter writer(base, false, probe);
        const auto refused_join = refusal([&] {
            study::join_files(base, *writer.study(), study::due_joins(*writer.study()).front(),
                              writer.probe());
        });
        require(refused_join.first == "hpo_study_file_damaged", "a damaged join isn't refused");
    }
    require(read(base / "study.json") == before && whole(base) == 320,
            "a damaged join changes the study");
}

// Sorted points in a file: at every length at which its lists grow, each point is found and no
// other one, and a changed byte is found at the latest when a question leads there.
void points_as_sorted_numbers(const Path& root) {
    const auto path = root / "points";
    const auto point = [](std::uint64_t place) {
        return (std::uint64_t{1} << 63) + 3 * place;
    };
    const auto write_points = [&](std::uint64_t many) {
        const study::Probe probe{};
        study::OutputFile out(path, probe);
        study::PointWriter run(out);
        for (std::uint64_t place = 0; place < many; ++place)
            run.add(point(place));
        run.finish();
        out.finish();
        require(out.bytes() == study::run_bytes(many), "a file of points has another size");
    };
    for (const std::uint64_t many : {0, 1, 511, 512, 513, 131072, 131073, 200000}) {
        write_points(many);
        const study::PointRun run(path, many, "points");
        // As a proposal asks: what the answer needs is fetched in front.
        const auto found = [&](std::uint64_t wanted) {
            run.fetch_page(wanted);
            run.fetch_block(wanted);
            return run.contains(wanted);
        };
        for (std::uint64_t place = 0; place < many; ++place)
            require(found(point(place)) && !found(point(place) - 1) && !found(point(place) + 1),
                    "one of " + std::to_string(many) + " points or its neighbour is wrong");
        require(!found(0) && !found(std::numeric_limits<std::uint64_t>::max()),
                "a point is found that isn't there");
    }

    // Three blocks, so every part of the format is there. One question for each of them.
    constexpr std::uint64_t kMany = 1025;
    write_points(kMany);
    const auto right = read(path);
    for (std::size_t at = 0; at < right.size(); ++at) {
        put(path, at, damaged(right[at], at));
        const auto code = refusal([&] {
            const study::PointRun run(path, kMany, "points");
            for (std::uint64_t place = 0; place < kMany; place += study::kPointsPerBlock)
                run.contains(point(place));
        }).first;
        require(code == "hpo_study_file_damaged",
                "byte " + std::to_string(at) + " of the points isn't refused");
        put(path, at, right[at]);
    }
}

void a_missing_file(const Path& root) {
    const auto folder = folder_with(root / "missing", {4}, 3, 0, Points::kAsNumbers);
    const auto found = study::read_study(folder);
    std::filesystem::remove(folder / found.rows[1].name);
    require(study::check_files(folder, found, false).missing ==
                std::vector<std::string>{found.rows[1].name},
            "a missing file isn't listed");
    study::check_files(folder, found, true);  // the next part doesn't need it
    auto refused = refusal([&] {
        study::each_row(folder, 0, 100, [](const auto&, const auto&, std::size_t) {});
    });
    require(refused.first == "hpo_study_file_missing" &&
                refused.second.find(found.rows[1].name) != std::string::npos,
            "an export without one of its files isn't refused by name");
    // The next part needs these two. The state goes last, since it is looked at first.
    for (const auto& name : {found.tried[1].name, found.state->name}) {
        std::filesystem::remove(folder / name);
        refused = refusal([&] { study::check_files(folder, found, true); });
        require(refused.first == "hpo_study_file_missing" &&
                    refused.second.find(name) != std::string::npos,
                "a missing " + name + " isn't refused by name");
    }

    // A folder that has lost its study.json isn't taken for a new one.
    std::filesystem::remove(folder / "study.json");
    refused = refusal([&] { study::StudyWriter writer(folder, false); });
    require(refused.first == "hpo_study_file_missing" &&
                refused.second.find("study.json") != std::string::npos,
            "rows without a study.json are taken for a new study");
}

// A check can take minutes, and meanwhile a part commits and joins files. What has gone and isn't
// named any more by then isn't missing.
void a_check_beside_a_part(const Path& root) {
    const auto folder = folder_with(root / "beside", {20}, 15, 0, Points::kAsNumbers);
    const auto asked = study::read_study(folder);
    {
        study::StudyWriter writer(folder, false, quick());
        add_trials(writer, 20);
    }
    study::check_files(folder, asked, true);  // the state that it needed was replaced
    const auto lost = asked.rows[1].name;
    std::filesystem::rename(folder / lost, root / lost);
    require(study::check_files(folder, asked, false).missing == std::vector<std::string>{lost},
            "beside a part another file than the lost one is missing");
    std::filesystem::rename(root / lost, folder / lost);

    command({"join", folder.string()}, root / "join.json");
    const auto beside = study::check_files(folder, asked, false);
    require(beside.missing.empty() && beside.right.empty(),
            "files that a part has joined are missing");
    study::check_files(folder, asked, true);
    require(whole(folder) == 320, "a join beside a check changes the study");
}

// Wherever the disk is full, the study of the last commit stays, and the next commit works.
void a_full_disk(const Path& root) {
    const auto folder = folder_with(root / "full", {4}, 2);
    const auto before = read(folder / "study.json");
    for (int last = 1;; ++last) {
        int writes = 0;
        study::Probe probe;
        probe.write = [&](std::size_t) { return ++writes == last ? ENOSPC : 0; };
        std::string code;
        {
            study::StudyWriter writer(folder, false, probe);
            code = refusal([&] { add_trials(writer, 4); }).first;
        }
        if (code.empty()) {
            require(last > 5, "a commit writes fewer times than it does");
            break;
        }
        require(code == "hpo_study_disk_full", "a full disk is called " + code);
        require(read(folder / "study.json") == before, "a full disk changes the study");
        study::check_files(folder, study::read_study(folder), false);
    }
    require(whole(folder) == 12, "after a full disk the study has other trials");
}

// A part can do without a join. Where the disk has no room for it or one of its files is damaged,
// the part goes on, says so once, and joins what it can.
void a_join_that_cannot_be_made(const Path& root) {
    const auto join = [](study::StudyWriter& writer) {
        study::join_due(writer, true, [](const study::Study&, const study::FileChanges&) {});
    };
    const auto full = folder_with(root / "full", {20}, 16);
    const auto before = read(full / "study.json");
    {
        int writes = 0;
        auto probe = quick();
        probe.write = [&](std::size_t) {
            ++writes;
            return ENOSPC;
        };
        study::StudyWriter writer(full, false, probe);
        const auto text = said([&] {
            join(writer);
            join(writer);
        });
        require(count(text, "no room on the disk") == 1, "a join without room is told so: " + text);
        require(writes == 1, "a part tries a join again for which there was no room");
    }
    require(read(full / "study.json") == before && whole(full) == 320,
            "a join without room changes the study");
    {
        study::StudyWriter writer(full, false, quick());
        join(writer);
        require(writer.study()->rows.size() == 1, "a later part doesn't make the join");
    }
    require(whole(full) == 320, "the later join changes the study");

    // What a killed join has left can take the room that the next commit needs.
    write(full / "rows-0-319.pfr.tmp", "half of a join");
    study::StudyWriter(full, false, quick());
    require(whole(full) == 320, "a half written file stays until the next commit");

    const auto folder = folder_with(root / "damaged", {20}, 40);
    const auto bad = study::read_study(folder).rows[5].name;
    const auto bytes = read(folder / bad);
    const auto middle = bytes.size() / 2;
    put(folder / bad, middle, damaged(bytes[middle], middle));
    {
        study::StudyWriter writer(folder, false, quick());
        const auto text = said([&] {
            for (int commit = 0; commit < 3; ++commit) {
                join(writer);
                add_trials(writer, 20);
            }
        });
        require(count(text, bad) == 1, "a join with a damaged file is told so: " + text);
        require(writer.study()->rows.size() < 40, "nothing is joined beside a damaged file");
    }
    require(command({"export", folder.string(), "--from", "120"}, root / "behind.jsonl") ==
                lines(120, 860),
            "the rows behind a damaged file are other ones");
    require(refusal([&] {
                study::check_files(folder, study::read_study(folder), false);
            }).second.find(bad) != std::string::npos,
            "the damaged file isn't in its place any more");

    // Its neighbours are joined among themselves.
    std::vector<study::FileEntry> files(40);
    for (std::size_t place = 0; place < files.size(); ++place) {
        files[place].name = std::to_string(place);
        files[place].bytes = 10000;
    }
    const auto due = study::due_joins(files, 0, files.size(), {"20"});
    require(due.size() == 2 && due[0].begin == 0 && due[0].end == 16 && due[1].begin == 21 &&
                due[1].end == 37,
            "a damaged file doesn't separate its neighbours");
}

// Ids pass 2^53, where many programs lose digits, and go up to the last one.
void very_large_ids(const Path& root) {
    const auto first = std::numeric_limits<std::uint64_t>::max() - 100;
    const auto folder = folder_with(root / "large", {1, 60, 7}, 3, first);
    require(whole(folder) == 68, "another number of trials");
    require(command({"export", folder.string()}, root / "large.jsonl") ==
                lines(first, first + 68),
            "very large ids are exported in another way");
    require(command({"export", folder.string(), "--from", std::to_string(first + 1), "--to",
                     std::to_string(first + 1)},
                    root / "one.jsonl") == lines(first + 1, first + 2),
            "one trial with a very large id isn't found");
    require(command({"info", folder.string()}, root / "info.json")
                    .find("\"next_id\":\"" + std::to_string(first + 68) + '"') !=
                std::string::npos,
            "the next id isn't written in full");
}

void one_program_at_a_time(const Path& root) {
    const auto folder = folder_with(root / "locked", {4}, 1);
    const study::StudyWriter writer(folder, false);
    require(refusal([&] { study::StudyWriter second(folder, false); }).first ==
                "hpo_study_locked",
            "two programs change one folder");
    study::check_files(folder, study::read_study(folder), false);  // reading goes on
}

void replaced_files_can_stay(const Path& root) {
    const auto folder = folder_with(root / "kept", {20}, 16);
    const auto files = study::read_study(folder).rows;
    command({"join", folder.string(), "--keep-replaced"}, root / "kept.json");
    require(study::read_study(folder).rows.size() == 1, "sixteen files weren't joined");
    write(folder / "rows-320-329.pfr", "what a killed part left");
    write(folder / "a file of somebody else", "stays");
    {
        study::StudyWriter writer(folder, true);
        add_trials(writer, 5);
    }
    for (const auto& entry : files)
        require(std::filesystem::exists(folder / entry.name), "a replaced file didn't stay");
    require(!std::filesystem::exists(folder / "rows-320-329.pfr"), "a leftover stays");
    {
        study::StudyWriter writer(folder, false);
        add_trials(writer, 5);
    }
    std::filesystem::remove(folder / "a file of somebody else");
    require(whole(folder) == 330, "replaced files stay without being asked to");
}

void an_unknown_format(const Path& root) {
    const auto folder = folder_with(root / "later", {4}, 1);
    auto text = read(folder / "study.json");
    text.replace(text.find("/v1"), 3, "/v2");
    write(folder / "study.json", text);
    require(refusal([&] { study::read_study(folder); }).first == "hpo_study_format_unsupported",
            "a later format isn't refused");
}

// However many commits: few files, and every row is written only a few times. The files have their
// real sizes: what stands in each of them beside its rows stands only once in a joined one.
void joining_keeps_few_files(const Path&) {
    constexpr std::uint64_t kBesideRows = 1700;
    constexpr std::uint64_t kFinal = std::uint64_t{192} << 20;
    for (const std::uint64_t commit : {3000, 10000, 20000, 700000, 5000000}) {
        std::vector<study::FileEntry> files;
        std::uint64_t next_id = 0;
        std::uint64_t written = 0;
        std::size_t most = 0;
        for (int index = 0; index < 40000 && written < (std::uint64_t{20} << 30); ++index) {
            study::FileEntry entry;
            entry.first_id = entry.last_id = next_id++;
            // Parts of different lengths, and now and then a very short one.
            entry.bytes = index % 10 == 9 ? 2000 : commit + commit / 10 * (index % 7);
            written += entry.bytes;
            files.push_back(entry);
            for (;;) {
                const auto due = study::due_joins(files, 0, files.size());
                if (due.empty())
                    break;
                auto& first = files[due.front().begin];
                first.last_id = files[due.front().end - 1].last_id;
                first.bytes = due.front().bytes -
                    (due.front().end - due.front().begin - 1) * kBesideRows;
                // Otherwise the next small file would be a reason to write all of it again.
                require(due.front().bytes < kFinal || first.bytes >= kFinal,
                        "the last step makes a file that isn't final");
                written += first.bytes;
                files.erase(files.begin() + static_cast<std::ptrdiff_t>(due.front().begin + 1),
                            files.begin() + static_cast<std::ptrdiff_t>(due.front().end));
            }
            std::size_t open = 0;
            for (const auto& file : files) {
                require(file.bytes < 2 * kFinal, "a file grew too large");
                open += file.bytes < kFinal ? 1 : 0;
            }
            most = std::max(most, open);
        }
        std::uint64_t bytes = 0;
        for (const auto& file : files)
            bytes += file.bytes;
        require(most <= 100, "there are " + std::to_string(most) + " files that aren't final");
        require(written <= 6 * bytes, "rows are written too often");
        for (std::size_t place = 1; place < files.size(); ++place)
            require(files[place].first_id == files[place - 1].last_id + 1, "a file was lost");
    }
}

// What a plan says of parts that would take too long to make here.
void the_bounds_of_a_long_part(const Path&) {
    auto wide = made_up_study();
    wide.layout.return_blocks = 1000;
    // For a part of a minute that commits once a minute.
    const auto bounds = [&](std::uint64_t trials) {
        const auto found = study::part_bounds(wide, {trials, 60.0, 60.0});
        return std::vector<std::uint64_t>{found.commits, found.new_files, found.memory,
                                          found.written, found.state,     found.each_commit};
    };
    // A row holds two thousand doubles. No more than 64 MiB of rows wait for a commit, so a fast
    // part doesn't wait for the minute. Each commit makes a file of rows, a state and perhaps one
    // of points.
    constexpr std::uint64_t kCommits = std::uint64_t{1'000'000} * 16'000 >> 26;
    const auto million = bounds(1'000'000);
    require(million[0] >= kCommits && million[1] >= 3 * kCommits,
            "a plan of a fast part counts " + std::to_string(million[0]) + " commits and " +
                std::to_string(million[1]) + " files");

    // However many trials: more of them never have a lower bound, so no sum wraps around.
    auto fewer = bounds(1);
    for (unsigned bits = 1; bits <= 64; ++bits) {
        const auto more = bounds(std::numeric_limits<std::uint64_t>::max() >> (64 - bits));
        for (std::size_t place = 0; place < more.size(); ++place)
            require(more[place] >= fewer[place], "bound " + std::to_string(place) +
                                                     " wraps around at 2^" + std::to_string(bits));
        fewer = more;
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::pair<const char*, void (*)(const Path&)> tests[] = {
        {"export is what the run writes", export_is_what_the_run_writes},
        {"a kill at every step", a_kill_at_every_step},
        {"a changed byte and a cut", a_changed_byte_and_a_cut},
        {"points as sorted numbers", points_as_sorted_numbers},
        {"a missing file", a_missing_file},
        {"a check beside a part", a_check_beside_a_part},
        {"a full disk", a_full_disk},
        {"a join that can't be made", a_join_that_cannot_be_made},
        {"very large ids", very_large_ids},
        {"one program at a time", one_program_at_a_time},
        {"replaced files can stay", replaced_files_can_stay},
        {"an unknown format", an_unknown_format},
        {"joining keeps few files", joining_keeps_few_files},
        {"the bounds of a long part", the_bounds_of_a_long_part}};
    if (argc != 2) {
        std::cerr << "usage: test_study_folder FOLDER\n";
        return 1;
    }
    bool right = true;
    int number = 0;
    for (const auto& [name, test] : tests) {
        try {
            test(fresh(Path(argv[1]) / std::to_string(++number)));
            std::cerr << "right: " << name << '\n';
        } catch (const std::exception& error) {
            std::cerr << "WRONG: " << name << ": " << error.what() << '\n';
            right = false;
        }
    }
    return right ? 0 : 1;
}
