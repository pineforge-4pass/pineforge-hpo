#pragma once

// The command `study`: what stands in a study's folder, what its next part needs, whether it is
// whole, its row files joined, its rows as JSON lines.

#include <pineforge/hpo/error.hpp>

#include "continuation.hpp"
#include "study_folder.hpp"
#include "study_plan.hpp"
#include "study_rows.hpp"
#include "study_trials.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pineforge::hpo::study {

struct CommandLine {
    std::string action;
    std::filesystem::path folder;
    bool needed = false;
    bool keep_replaced = false;
    PlannedPart part;
    std::uint64_t from = 0;
    std::uint64_t to = std::numeric_limits<std::uint64_t>::max();
    std::filesystem::path output;
};

[[noreturn]] inline void command_usage(const std::string& message) {
    throw TypedHpoError<std::invalid_argument>(
        "hpo_cli_usage", {}, message + "\nRun `pineforge-hpo-native --help` for usage.");
}

inline CommandLine parse_command(int argc, char** argv) {
    CommandLine out;
    out.action = argc > 2 ? argv[2] : "";
    const bool plan = out.action == "plan";
    const bool check = out.action == "check";
    const bool join = out.action == "join";
    const bool print = out.action == "export";
    if (!plan && !check && !join && !print && out.action != "info")
        command_usage("study takes one of the actions plan, check, join, info and export");
    if (argc < 4 || std::string(argv[3]).empty() || argv[3][0] == '-')
        command_usage("study " + out.action + " takes the folder of a study");
    out.folder = argv[3];
    bool trials_given = false;
    for (int index = 4; index < argc; ++index) {
        const std::string option = argv[index];
        const auto value = [&]() -> std::string {
            if (index + 1 >= argc)
                command_usage(option + " requires a value");
            return argv[++index];
        };
        const auto number = [&](const char* what) -> std::uint64_t {
            const auto text = value();
            try {
                return whole_number(text);
            } catch (const std::exception&) {
                command_usage(option + " must be " + what);
            }
        };
        const auto id = [&] { return number("the id of a trial"); };
        const auto seconds = [&] {
            const auto text = value();
            std::size_t read = 0;
            double given = -1.0;
            try {
                given = std::stod(text, &read);
            } catch (const std::exception&) {
            }
            if (read != text.size() || !std::isfinite(given) || given < 0.0)
                command_usage(option + " must be a number of seconds");
            return given;
        };
        if (plan && option == "--trials") {
            out.part.trials = number("a number of trials");
            trials_given = true;
        } else if (plan && option == "--max-wall-seconds")
            out.part.seconds = seconds();
        else if (plan && option == "--study-commit-seconds")
            out.part.commit_seconds = seconds();
        else if (check && option == "--needed")
            out.needed = true;
        else if (join && option == "--keep-replaced")
            out.keep_replaced = true;
        else if (print && option == "--from")
            out.from = id();
        else if (print && option == "--to")
            out.to = id();
        else if (print && option == "--output")
            out.output = value();
        else
            command_usage("unknown option for study " + out.action + ": " + option);
    }
    if (plan && !trials_given)
        command_usage("study plan requires --trials");
    return out;
}

inline detail::Json entry_names(const std::vector<FileEntry>& entries) {
    std::vector<std::string> names;
    for (const auto& entry : entries)
        names.push_back(entry.name);
    return names_json(names);
}

// study.json without its list of files, and what those take together.
inline detail::Json study_info(const Study& study) {
    auto out = study_facts(study);
    out.members["schema"] = detail::Json::string(kSchema);
    out.members["trials_by_status"] = study.trials_by_status;
    out.members["trials_out_of_room"] = decimal_json(study.out_of_room.trials);
    out.members["out_of_room_trial_ids"] = study.out_of_room.ids_json();
    if (!study.engine_warnings.empty())
        out.members["engine_warnings"] = study.engine_warnings.json(decimal_json);
    out.members["best"] = study.best;
    out.members["identity"] = study.identity;
    out.members["strategies"] = study.strategies;
    auto files = detail::object_json();
    for (const auto kind : {FileKind::kRows, FileKind::kTried, FileKind::kState}) {
        std::uint64_t many = 0;
        std::uint64_t rows = 0;
        std::uint64_t bytes = 0;
        for (const auto* entry : study.files())
            if (entry->kind == kind) {
                ++many;
                rows += entry->rows;
                bytes += entry->bytes;
            }
        auto item = detail::object_json();
        item.members["files"] = decimal_json(many);
        item.members["bytes"] = decimal_json(bytes);
        if (kind == FileKind::kRows)
            item.members["rows"] = decimal_json(rows);
        files.members[kind_word(kind)] = std::move(item);
    }
    out.members["files"] = std::move(files);
    return out;
}

inline detail::Json check_study(const CommandLine& options) {
    const auto study = read_study(options.folder);
    const auto files = check_files(options.folder, study, options.needed);
    auto out = study_facts(study);
    out.members["right"] = names_json(files.right);
    out.members["missing"] = names_json(files.missing);
    return out;
}

// Is told of every commit, after it.
using Tell = std::function<void(const Study& study, const FileChanges& changes)>;

// Makes every join that is due, each with a commit of its own. A part leaves out those that it
// can't make. Otherwise the first of them is refused.
inline void join_due(StudyWriter& writer, bool for_a_part, const Tell& tell) {
    for (bool any = true; any;) {
        any = false;
        auto next = *writer.study();
        // A joined file is smaller than its sources together. So after each join it is asked anew.
        for (const auto& join : for_a_part ? writer.possible_joins(next) : due_joins(next)) {
            auto joined = for_a_part
                ? writer.join_if_possible(next, join)
                : join_files(writer.folder(), next, join, writer.probe());
            if (!joined)
                continue;
            replace_files(next, std::move(*joined));
            const auto changes = writer.commit(std::move(next));
            tell(*writer.study(), changes);
            any = true;
            break;
        }
    }
}

inline detail::Json join_study(const CommandLine& options) {
    StudyWriter writer(options.folder, options.keep_replaced);
    if (!writer.study())
        file_missing(kStudyFile);
    const auto before = *writer.study();
    join_due(writer, false, [](const Study&, const FileChanges&) {});
    const auto changes = file_changes(&before, *writer.study());
    auto out = study_facts(*writer.study());
    out.members["files_added"] = entry_names(changes.added);
    out.members["files_replaced"] = entry_names(changes.replaced);
    return out;
}

// Hands every row of the study from one id to another to `take`, in the order of the ids.
template <class Take>
void each_row(const std::filesystem::path& folder, std::uint64_t from, std::uint64_t to,
              Take take) {
    with_study(folder, [&](const Study& study) {
        const RowTable table(study.layout.columns());
        for (const auto& entry : study.rows)
            if (entry.last_id >= from && entry.first_id <= to && !stands(folder / entry.name))
                file_missing(entry.name);
        RowBlock block(table);
        for (const auto& entry : study.rows) {
            if (entry.last_id < from)
                continue;
            if (entry.first_id > to)
                break;
            const auto file = open_rows(folder / entry.name, entry, table, study.id);
            for (const auto& place : file->blocks()) {
                const auto ids = file->ids(place);
                if (ids.back() < from || ids.front() > to)
                    continue;
                file->read(place, block);
                for (std::size_t row = 0; row < ids.size(); ++row)
                    if (ids[row] >= from && ids[row] <= to)
                        take(study.layout, block, row);
            }
            // If the next file has just been joined, the rows up to here aren't given twice.
            from = entry.last_id + 1;
        }
    });
}

// `line` makes the JSON line of a row: line(layout, block, row).
template <class Line>
int run_command(int argc, char** argv, Line line) {
    const auto options = parse_command(argc, argv);
    std::ofstream file;
    if (!options.output.empty()) {
        read_study(options.folder);  // without a study the output stays as it is
        if (is_own_file(options.folder, options.output))
            command_usage("--output must not name a file of the study itself: " +
                          options.output.string());
        file.open(options.output, std::ios::binary | std::ios::trunc);
        if (!file)
            throw TypedHpoError<std::runtime_error>(
                "hpo_output_io_failed", {}, "cannot create " + options.output.string());
    }
    std::ostream& out = options.output.empty() ? std::cout : file;
    const auto written = [&] {
        if (!out)
            throw TypedHpoError<std::runtime_error>("hpo_output_io_failed", {},
                                                    "failed writing the output of study " +
                                                        options.action);
    };
    if (options.action == "export") {
        each_row(options.folder, options.from, options.to,
                 [&](const TrialLayout& layout, const RowBlock& block, std::size_t row) {
                     out << line(layout, block, row) << '\n';
                     written();
                 });
    } else {
        const auto document = options.action == "info" ? study_info(read_study(options.folder))
            : options.action == "plan" ? study_plan(read_study(options.folder), options.part)
            : options.action == "check" ? check_study(options)
                                        : join_study(options);
        out << detail::dump_json(document) << '\n';
    }
    out.flush();
    written();
    return 0;
}

}  // namespace pineforge::hpo::study
