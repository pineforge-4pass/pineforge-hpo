#pragma once

// What the next part of a study needs, and what it can take at most, from study.json alone. So a
// program that keeps the files elsewhere knows what to fetch and how much room the part wants.
// docs/study-folder.md says how the bounds are meant.

#include "continuation.hpp"
#include "study_folder.hpp"
#include "study_points.hpp"
#include "study_rows.hpp"
#include "study_trials.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace pineforge::hpo::study {

inline detail::Json study_facts(const Study& study) {
    auto out = detail::object_json();
    out.members["study_id"] = detail::Json::string(study.id);
    out.members["next_id"] = decimal_json(study.next_id);
    out.members["trials"] = decimal_json(study.trials);
    return out;
}

inline detail::Json names_json(const std::vector<std::string>& names) {
    auto out = detail::array_json();
    for (const auto& name : names)
        out.items.push_back(detail::Json::string(name));
    return out;
}

struct PlannedPart {
    std::uint64_t trials = 0;
    double seconds = 86400.0;  // how long the part runs at most
    double commit_seconds = 60.0;
};

// All sizes are bytes, and all are too large rather than too small.
struct PartBounds {
    std::uint64_t commits = 0;
    std::uint64_t memory = 0;
    std::uint64_t written = 0;
    std::uint64_t new_files = 0;
    std::uint64_t state = 0;
    std::uint64_t each_commit = 0;
    std::uint64_t each_failed_trial = 0;
    // Only if the state keeps every trial.
    std::uint64_t state_each_trial = 0;
};

inline PartBounds part_bounds(const Study& study, const PlannedPart& part) {
    // A study can have any number of trials. So that no sum here wraps around, every number, every
    // product and every bound stops at this one.
    constexpr auto kLargest = std::numeric_limits<std::uint64_t>::max() / 64;
    const auto capped = [](std::uint64_t value) { return value < kLargest ? value : kLargest; };
    const auto times = [](std::uint64_t left, std::uint64_t right) {
        return right != 0 && left > kLargest / right ? kLargest : left * right;
    };
    // A part that was stopped before it had taken an older study over leaves that to the next one.
    const bool begins = !study.state;
    auto trials = capped(part.trials);
    if (const auto* older = study.identity.find("warm_start");
        begins && older && older->kind != detail::Json::Kind::Null)
        trials = capped(trials + capped(decimal_number(detail::field(*older, "trials"))));
    const auto text = [&](const char* owner, const char* name = nullptr) -> std::string {
        const auto* group = study.identity.find(owner);
        const auto* value = group && name ? group->find(name) : group;
        return value && value->kind == detail::Json::Kind::String ? value->text() : "";
    };
    const auto setting = [&](const std::string& word) -> std::uint64_t {
        return word.empty() ? 0 : whole_number(word);
    };

    const RowTable table(study.layout.columns());
    std::uint64_t texts = 0;
    for (std::size_t column = 0; column < table.columns(); ++column)
        texts += table.type(column) == ColumnType::kText ? 1 : 0;
    const std::uint64_t columns = table.columns();
    const std::uint64_t parameters = study.layout.parameters.size();
    const std::uint64_t rungs = study.layout.rungs.value_or(0);

    // A number takes up to 8 bytes in a file, and up to 20 digits and a blank in the state.
    const std::uint64_t row = 9 * columns + 64;
    const std::uint64_t head = table.json().size() + 256 * columns + 8192;
    const std::uint64_t row_in_state = 21 * (columns - texts) + 32 * texts + 256;
    const std::uint64_t point_in_state = 21 * parameters + 43;
    // The message of a failed trial and its arguments: in a row, and in the state, where one
    // character can take six.
    constexpr std::uint64_t kMessages = 2 * 4096 + 16384;
    constexpr std::uint64_t kMessagesInState = 6 * 4096 + 2 * 16384;

    PartBounds out;
    // How often the part commits. That needs a trial that was proposed or has finished since the
    // last time. Then it waits for the time between two commits, or for rows that take too much
    // memory. At the end, and when an older study was taken over, it doesn't wait. Trials that run
    // at a time limit can go on for half a minute.
    const auto by_trials = times(2, trials) + 1;
    const double by_time = part.commit_seconds > 0.0
        ? (part.seconds + 30.0) / part.commit_seconds + 1.0 : static_cast<double>(by_trials);
    const auto timed = by_time < static_cast<double>(by_trials)
        ? static_cast<std::uint64_t>(by_time) : by_trials;
    const auto by_memory = times(trials, row + kMessages) / kMostWaitingBytes;
    const auto commits = std::min(by_trials, timed + by_memory) + (begins ? 2 : 1);

    // The state: the best rows, the pruner, the open trials, rows behind a slow one of them, and
    // what the sampler remembers.
    const bool rolling = text("schedule") == "rolling";
    const std::uint64_t open = rolling
        ? 16384 + 1024 : times(setting(text("batch_size")), setting(text("batch_lag")) + 1);
    std::uint64_t in_files = 0;
    for (const auto& entry : study.rows)
        in_files += entry.rows;
    const auto waiting =
        std::min(open, capped(study.trials - std::min(study.trials, in_files)) + trials);
    std::uint64_t remembered = 0;
    if (study.layout.tpe) {
        const auto bounded = std::max(
            study.layout.tpe_history_switch.value_or(0),
            setting(text("sampler_settings", "gamma_cap")) + 64 +
                setting(text("sampler_settings", "bad_reservoir_size")));
        remembered = times(2, bounded) + open;
        if (!study.layout.tpe_history_switch) {
            out.state_each_trial = point_in_state;
            remembered = capped(study.next_id) + trials + open;
        }
    }
    out.state = capped(32768 + times(100, row_in_state) + times(21 * 1024, rungs) +
                       times(open, point_in_state + 21 * rungs + 256) +
                       times(waiting, row_in_state) + times(remembered, point_in_state));
    if (study.state)
        out.state = std::max(out.state, study.state->bytes);

    // The points: as bits they are written whole with every commit. Before the first row nobody
    // knows of which kind they are.
    std::uint64_t bits = 0;
    bool runs = false;
    for (const auto& entry : study.tried) {
        bits += entry.bits() ? entry.bytes : 0;
        runs = runs || !entry.bits();
    }
    if (study.rows.empty()) {
        bits = kMostPointsAsBits / 8;
        runs = true;
    }
    const auto points = runs ? capped(run_bytes(trials)) : 0;

    // A join takes its rows into a larger class. So the larger a file, the fewer joins wait for
    // it. These numbers say for each class how often a row can still be written again.
    constexpr std::uint64_t kJoinsLeft[] = {6, 4, 3, 2, 0};
    static_assert(std::size(kJoinsLeft) == std::size(kClassBegins) + 1);
    std::uint64_t joined = times(kJoinsLeft[0], times(trials, row) + points);
    std::uint64_t small_files = 0;
    std::uint64_t small_bytes = 0;
    for (const auto* list : {&study.rows, &study.tried})
        for (const auto& entry : *list) {
            const auto place = static_cast<std::size_t>(
                std::upper_bound(std::begin(kClassBegins), std::end(kClassBegins), entry.bytes) -
                std::begin(kClassBegins));
            if (entry.bits() || kJoinsLeft[place] == 0)
                continue;
            ++small_files;
            small_bytes += entry.bytes;
            joined = capped(joined + times(kJoinsLeft[place], entry.kind == FileKind::kRows
                                                                  ? times(entry.rows, row)
                                                                  : entry.bytes));
        }
    // The joins at the start of the part, each with a commit of its own. There can be more than the
    // plan names, since a joined file is smaller than its sources together. But each takes sixteen
    // files or more, or it is one of the last step. That makes a file that is final, or else so
    // much smaller than its sources.
    const auto first_joins = due_joins(study).empty() ? 0
        : small_files / (kNeighbours - 1) +
            small_bytes / (kLastJoin - kClassBegins[kLastJoinedClass]) + 1;

    // Behind each commit there can be a second one for its joins. It writes no points. The first
    // one of a study writes nothing but study.json.
    out.commits = 2 * commits + first_joins + (begins ? 1 : 0);
    // study.json names two more files with every commit. It shows the best trials up to a limit, or
    // a single one that is longer.
    const auto study_file =
        capped(study.text().size() + 160 * 1024 + head + times(2 * 300, commits));
    out.each_commit = capped(out.state + study_file + bits + head + points);
    out.written = capped(times(trials, row) + points + joined +
                         times(commits, 2 * (out.state + study_file) + bits + 2 * head) +
                         times(first_joins + 1, study_file + head));
    // Rows, points and state; joined rows, joined points and the state behind them.
    out.new_files = times(6, commits) + first_joins;
    out.each_failed_trial = std::max(kMessages, kMessagesInState);

    // A block holds its rows unpacked. A join has two of them for writing and two for comparing;
    // the rows of the part wait in one more, and packed ones behind it.
    const std::uint64_t block = 2 * 8 * columns *
        std::min<std::uint64_t>(table.block_rows(), std::min(study.trials, kLargest) + trials);
    out.memory = 6 * block + std::min(times(trials, row), (std::uint64_t{64} << 20) + block) +
        6 * out.state + 8 * study_file + 3 * bits + times(runs ? 64 : 0, trials) +
        times(remembered, 128 + 64 * parameters) + (std::uint64_t{16} << 20);
    return out;
}

inline detail::Json study_plan(const Study& study, const PlannedPart& part) {
    using detail::Json;
    const auto bounds = part_bounds(study, part);
    auto out = study_facts(study);
    out.members["first_new_id"] = decimal_json(std::max(study.first_id, study.next_id));
    out.members["part_trials"] = decimal_json(part.trials);

    auto needed = detail::array_json();
    for (const auto* entry : needed_files(study))
        needed.items.push_back(entry->json());
    out.members["needed"] = std::move(needed);
    auto joins = detail::array_json();
    for (const auto& join : due_joins(study)) {
        const auto& entries = join.kind == FileKind::kRows ? study.rows : study.tried;
        std::vector<std::string> names;
        for (auto place = join.range.begin; place < join.range.end; ++place)
            names.push_back(entries[place].name);
        auto item = detail::object_json();
        item.members["kind"] = Json::string(kind_word(join.kind));
        item.members["bytes"] = decimal_json(join.range.bytes);
        item.members["files"] = names_json(names);
        joins.items.push_back(std::move(item));
    }
    out.members["joins"] = std::move(joins);

    auto most = detail::object_json();
    most.members["commits"] = decimal_json(bounds.commits);
    most.members["memory_bytes"] = decimal_json(bounds.memory);
    most.members["written_bytes"] = decimal_json(bounds.written);
    most.members["new_files"] = decimal_json(bounds.new_files);
    most.members["state_bytes"] = decimal_json(bounds.state);
    most.members["each_commit_bytes"] = decimal_json(bounds.each_commit);
    most.members["each_failed_trial_bytes"] = decimal_json(bounds.each_failed_trial);
    out.members["at_most"] = std::move(most);

    // A sampler that keeps every observation has a state without a bound.
    Json grows;
    if (bounds.state_each_trial != 0) {
        grows = detail::object_json();
        grows.members["bytes_now"] = decimal_json(study.state ? study.state->bytes : 0);
        grows.members["bytes_each_trial"] = decimal_json(bounds.state_each_trial);
        grows.members["bytes_after"] = decimal_json(bounds.state);
        grows.members["reason"] = Json::string(
            "without a history switch TPE keeps every observation, and every commit writes them "
            "all");
    }
    out.members["state_grows"] = std::move(grows);
    return out;
}

}  // namespace pineforge::hpo::study
