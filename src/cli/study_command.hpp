#pragma once

// The command `study`: what stands in a study's folder, what its next part needs, whether it is
// whole, its row files joined, its rows as JSON lines.

#include <pineforge/hpo/error.hpp>

#include "continuation.hpp"
#include "engine_warnings.hpp"
#include "output_kind.hpp"
#include "say.hpp"
#include "study_folder.hpp"
#include "study_plan.hpp"
#include "study_rows.hpp"
#include "study_trials.hpp"
#include "work_file.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace pineforge::hpo::study {

struct CommandLine {
    std::string action;
    std::filesystem::path folder;
    bool needed = false;
    bool keep_replaced = false;
    bool overwrite = false;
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
        else if (print && option == "--overwrite")
            out.overwrite = true;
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

inline std::filesystem::path export_target(const CommandLine& options) {
    auto path = options.output;
    struct stat destination {};
    const bool exists = ::stat(path.c_str(), &destination) == 0;
    for (unsigned links = 0; links <= 40; ++links) {
        if (is_own_file(options.folder, path))
            command_usage("--output must not name a file of the study itself: " +
                          options.output.string());
        if (exists && !S_ISREG(destination.st_mode))
            return path;
        struct stat entry {};
        if (::lstat(path.c_str(), &entry) != 0) {
            if (errno == ENOENT && !exists)
                return path;
            break;
        }
        if (!S_ISLNK(entry.st_mode)) {
            if (exists && destination.st_dev == entry.st_dev && destination.st_ino == entry.st_ino)
                return path;
            break;
        }
        std::error_code error;
        const auto target = std::filesystem::read_symlink(path, error);
        if (error)
            break;
        path = path.parent_path() / target;
    }
    throw TypedHpoError<>("hpo_output_io_failed", {},
                          "cannot resolve the output of study export: " + options.output.string());
}

class ExportFile final {
public:
    explicit ExportFile(const CommandLine& options)
        : options_(options), path_(export_target(options)), name_(path_.filename()),
          directory_(open_directory(path_.parent_path())) {
        if (directory_.get() < 0 || name_.empty())
            fail("cannot open the output directory for");
        struct sigaction ignore {};
        ignore.sa_handler = SIG_IGN;
        if (sigemptyset(&ignore.sa_mask) != 0 || ::sigaction(SIGXFSZ, &ignore, &previous_) != 0)
            fail("cannot handle the file size limit for");
    }

    ExportFile(const ExportFile&) = delete;
    ExportFile& operator=(const ExportFile&) = delete;

    ~ExportFile() {
        discard();
        ::sigaction(SIGXFSZ, &previous_, nullptr);
    }

    template <class Rows>
    void publish(Rows rows) {
        try {
            if (open_stream_or_temporary()) {
                rows([&](const std::string& row) { write(row); });
                finish();
                return;
            }
        } catch (const NoRoom&) {
            discard();
        }
        struct rlimit limit {};
        if (::getrlimit(RLIMIT_FSIZE, &limit) != 0)
            fail("cannot check the file size limit for");
        auto remaining = limit.rlim_cur;
        rows([&](const std::string& row) {
            if (row.size() >= remaining)
                fail("the file size limit is too small for");
            remaining -= row.size() + 1;
        });
        rows([&](const std::string& row) {
            if (!stream_)
                open_in_place();
            write(row);
        });
        if (!stream_)
            open_in_place();
        finish();
    }

private:
    struct NoRoom {};

    static int open_directory(const std::filesystem::path& parent) {
#if defined(O_PATH)
        constexpr int access = O_PATH;
#elif defined(O_SEARCH)
        constexpr int access = O_SEARCH;
#else
        constexpr int access = O_RDONLY;
#endif
        return ::open(parent.empty() ? "." : parent.c_str(), access | O_DIRECTORY | O_CLOEXEC);
    }

    void discard() noexcept {
        if (stream_)
            std::fclose(std::exchange(stream_, nullptr));
        if (owns_temporary())
            ::unlinkat(directory_.get(), temporary_.c_str(), 0);
        temporary_.clear();
    }

    static bool no_room(int error) {
        return error == ENOSPC || error == EDQUOT;
    }

    bool open_stream_or_temporary() {
        const int directory = directory_.get();
        replacing_ = ::fstatat(directory, name_.c_str(), &before_, AT_SYMLINK_NOFOLLOW) == 0;
        if (!replacing_ && errno != ENOENT)
            fail("cannot inspect");
        if (replacing_ && !S_ISREG(before_.st_mode)) {
            if (S_ISLNK(before_.st_mode) &&
                ::fstatat(directory, name_.c_str(), &before_, 0) != 0)
                fail("cannot follow the output link:");
            if (S_ISREG(before_.st_mode) || S_ISDIR(before_.st_mode))
                fail("cannot export to a changed link or directory:");
            attach(::openat(directory, name_.c_str(), O_WRONLY | O_CLOEXEC));
            if (!same_file(before_, created_) || S_ISREG(created_.st_mode))
                fail("the output changed during study export:");
            return true;
        }
        if (replacing_) {
            const int flags = O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
            detail::OpenFile writable(::openat(directory, name_.c_str(), flags));
            if (writable.get() < 0 || !(before_.st_mode & 0222))
                fail("cannot write");
            if (before_.st_nlink > 1)
                return false;
        }
        auto temporary = ".export-" + new_study_id();
        const int flags = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC;
        const auto mode = replacing_ ? 0600 : 0666;
        const int descriptor = ::openat(directory, temporary.c_str(), flags, mode);
        if (descriptor < 0) {
            if (replacing_ && (errno == EACCES || errno == EPERM || errno == EROFS ||
                               no_room(errno)))
                return false;
            fail("cannot create a temporary file for");
        }
        temporary_ = std::move(temporary);
        attach(descriptor);
        return true;
    }

    void open_in_place() {
        const int flags = O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        attach(::openat(directory_.get(), name_.c_str(), flags));
        if (!unchanged(created_) || export_target(options_) != path_)
            fail("the output changed during study export:");
        cli::say("writing " + path_.string() +
                 " in place; if the export stops early, the file may be incomplete");
        if (::ftruncate(::fileno(stream_), 0) != 0)
            fail("cannot set the length of");
    }

    [[noreturn]] void write_failed(int error) const {
        if (replacing_ && !temporary_.empty() && no_room(error))
            throw NoRoom{};
        fail("failed writing the output of study export:");
    }

    void write(const std::string& row) {
        errno = 0;
        if (std::fwrite(row.data(), 1, row.size(), stream_) != row.size() ||
            std::ferror(stream_) || std::fputc('\n', stream_) == EOF)
            write_failed(errno);
    }

    void finish() {
        errno = 0;
        if (std::fflush(stream_) != 0 || std::ferror(stream_))
            write_failed(errno);
        if (!temporary_.empty() && replacing_) {
            const int descriptor = ::fileno(stream_);
            if ((before_.st_uid != created_.st_uid || before_.st_gid != created_.st_gid) &&
                ::fchown(descriptor, before_.st_uid, before_.st_gid) != 0 &&
                errno != EPERM && errno != EACCES && errno != EINVAL && errno != ENOTSUP &&
                errno != EOPNOTSUPP && errno != ENOSYS)
                fail("cannot keep the owner and group of");
            if (::fchmod(descriptor, before_.st_mode & 0777) != 0)
                fail("cannot keep the permissions of");
        }
        if (std::fclose(std::exchange(stream_, nullptr)) != 0)
            write_failed(errno);
        if (temporary_.empty())
            return;
        const int directory = directory_.get();
        if (export_target(options_) != path_)
            fail("the output changed during study export:");
        if (!owns_temporary())
            fail("the temporary file changed during study export:");
        struct stat now {};
        if (!replacing_) {
            if (::linkat(directory, temporary_.c_str(), directory, name_.c_str(), 0) == 0)
                return;
            const int error = errno;
            if (error != ENOTSUP && error != EOPNOTSUPP && error != EPERM && error != ENOSYS)
                fail("cannot create");
            if (::fstatat(directory, name_.c_str(), &now, AT_SYMLINK_NOFOLLOW) == 0 ||
                errno != ENOENT)
                fail("cannot create");
        } else if (::fstatat(directory, name_.c_str(), &now, AT_SYMLINK_NOFOLLOW) != 0 ||
                   !unchanged(now)) {
            fail("the output changed during study export:");
        }
        if (::renameat(directory, temporary_.c_str(), directory, name_.c_str()) != 0) {
            if (replacing_ && no_room(errno))
                throw NoRoom{};
            fail("cannot publish the output of study export:");
        }
        temporary_.clear();
    }

    bool unchanged(const struct stat& now) const {
        return same_file(now, before_) && now.st_mode == before_.st_mode &&
            now.st_nlink == before_.st_nlink && now.st_uid == before_.st_uid &&
            now.st_gid == before_.st_gid;
    }

    [[noreturn]] void fail(const char* message) const {
        throw TypedHpoError<>("hpo_output_io_failed", {},
                              std::string(message) + " " + path_.string());
    }

    static bool same_file(const struct stat& left, const struct stat& right) {
        return left.st_dev == right.st_dev && left.st_ino == right.st_ino;
    }

    bool owns_temporary() const noexcept {
        struct stat now {};
        return !temporary_.empty() && S_ISREG(created_.st_mode) &&
            ::fstatat(directory_.get(), temporary_.c_str(), &now, AT_SYMLINK_NOFOLLOW) == 0 &&
            same_file(now, created_);
    }

    void attach(int descriptor) {
        if (descriptor < 0)
            fail("cannot open");
        if (::fstat(descriptor, &created_) == 0)
            stream_ = ::fdopen(descriptor, "wb");
        if (!stream_) {
            ::close(descriptor);
            fail("cannot open");
        }
    }

    const CommandLine& options_;
    std::filesystem::path path_;
    std::filesystem::path name_;
    detail::OpenFile directory_;
    struct sigaction previous_ {};
    struct stat before_ {};
    struct stat created_ {};
    bool replacing_ = false;
    std::string temporary_;
    std::FILE* stream_ = nullptr;
};

// `line` makes the JSON line of a row: line(layout, block, row).
template <class Line>
int run_command(int argc, char** argv, Line line) {
    const auto options = parse_command(argc, argv);
    std::ostream& out = std::cout;
    const auto written = [&] {
        if (!out)
            throw TypedHpoError<std::runtime_error>("hpo_output_io_failed", {},
                                                    "failed writing the output of study " +
                                                        options.action);
    };
    if (options.action == "export") {
        if (!options.output.empty()) {
            export_target(options);  // Study inputs stay protected even with --overwrite.
            detail::check_output_kind(options.output, detail::OutputKind::trials, options.overwrite);
        }
        const auto next = options.output.empty() ? std::numeric_limits<std::uint64_t>::max()
                                                 : read_study(options.folder).next_id;
        const auto rows = [&](auto take) {
            if (next == 0)
                return;
            const auto last = options.output.empty() ? options.to : std::min(options.to, next - 1);
            each_row(options.folder, options.from, last,
                     [&](const TrialLayout& layout, const RowBlock& block, std::size_t row) {
                         take(line(layout, block, row));
                     });
        };
        if (!options.output.empty()) {
            ExportFile(options).publish(rows);
            return 0;
        }
        rows([&](const std::string& text) {
            out << text << '\n';
            written();
        });
    } else {
        const auto document = options.action == "info" ? study_info(read_study(options.folder))
            : options.action == "plan" ? study_plan(read_study(options.folder), options.part)
            : options.action == "check" ? check_study(options)
                                        : join_study(options);
        auto text = detail::dump_json(document);
        if (options.action == "info") {
            if (const auto* warnings = document.find("engine_warnings")) {
                auto advice = detail::array_json();
                cli::add_read_first(*warnings, advice);
                if (!advice.items.empty())
                    text.insert(1, "\"read_first\":" + detail::dump_json(advice) + ",");
            }
        }
        out << text << '\n';
    }
    out.flush();
    written();
    return 0;
}

}  // namespace pineforge::hpo::study
