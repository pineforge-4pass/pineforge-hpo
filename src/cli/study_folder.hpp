#pragma once

// A study's folder: study.json, the files that it names, how a commit changes them and how
// neighbouring files become one. docs/study-folder.md describes the format.

#include <pineforge/hpo/error.hpp>

#include "continuation.hpp"
#include "engine_warnings.hpp"
#include "folder_lock.hpp"
#include "say.hpp"
#include "study_points.hpp"
#include "study_rows.hpp"
#include "study_trials.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace pineforge::hpo::study {

inline constexpr char kSchema[] = "pineforge-hpo-study/v1";
inline constexpr char kStudyFile[] = "study.json";
// Stands behind the name of a file until it is complete and on the disk.
inline constexpr char kTemporary[] = ".tmp";

// ---- names ----

enum class FileKind : std::uint8_t { kRows, kTried, kState };

inline const char* kind_word(FileKind kind) {
    return kind == FileKind::kRows ? "rows" : kind == FileKind::kTried ? "tried" : "state";
}

inline std::string rows_name(std::uint64_t first_id, std::uint64_t last_id) {
    return "rows-" + std::to_string(first_id) + '-' + std::to_string(last_id) + ".pfr";
}

// The points that these trials have tried, as bits or as sorted numbers.
inline std::string tried_name(std::uint64_t first_id, std::uint64_t last_id, bool bits) {
    return "tried-" + std::to_string(first_id) + '-' + std::to_string(last_id) +
        (bits ? ".bits" : ".points");
}

// Two states at the same trial need two names, since a file that stands is never changed.
inline std::string state_name(std::uint64_t next_id, std::uint64_t number) {
    return "state-" + std::to_string(next_id) +
        (number > 1 ? '-' + std::to_string(number) : std::string()) + ".json";
}

// What one of these names says: first and last id, or next id and number.
struct OwnName {
    FileKind kind = FileKind::kRows;
    std::uint64_t first = 0;
    std::uint64_t second = 0;
    bool bits = false;
};

inline std::optional<OwnName> own_name(const std::string& name) {
    std::string_view rest(name);
    const auto take = [&](std::string_view word) {
        if (rest.substr(0, word.size()) != word)
            return false;
        rest.remove_prefix(word.size());
        return true;
    };
    const auto number = [&] {
        std::uint64_t value = 0;
        while (!rest.empty() && rest.front() >= '0' && rest.front() <= '9') {
            value = value * 10 + static_cast<std::uint64_t>(rest.front() - '0');
            rest.remove_prefix(1);
        }
        return value;
    };
    OwnName own;
    if (take("rows-")) {
        own.first = number();
        take("-");
        own.second = number();
        // Written again it has to be the same name: no zeros in front, nothing too large.
        if (own.first <= own.second && rows_name(own.first, own.second) == name)
            return own;
    } else if (take("tried-")) {
        own.kind = FileKind::kTried;
        own.first = number();
        take("-");
        own.second = number();
        own.bits = rest == ".bits";
        if (own.first <= own.second && tried_name(own.first, own.second, own.bits) == name)
            return own;
    } else if (take("state-")) {
        own.kind = FileKind::kState;
        own.first = number();
        own.second = take("-") ? number() : 1;
        if (own.second != 0 && state_name(own.first, own.second) == name)
            return own;
    }
    return std::nullopt;
}

// Reads one of the JSON files. One with another schema isn't damaged: a later version wrote it.
inline detail::Json parse_file(const std::string& name, std::string_view text,
                               const char* schema) {
    detail::Json document;
    std::string found;
    try {
        // No limit for the size: a study of any length can be continued.
        document = detail::parse_json(text, std::numeric_limits<std::size_t>::max());
        found = detail::field(document, "schema").text();
    } catch (const std::exception& error) {
        file_damaged(name, error.what());
    }
    if (found != schema)
        throw TypedHpoError<std::runtime_error>(
            "hpo_study_format_unsupported", {},
            "this version can't read " + name + ", which has the format " + found);
    return document;
}

// ---- study.json ----

struct FileEntry {
    std::string name;
    FileKind kind = FileKind::kRows;
    std::uint64_t first_id = 0;  // these three not for a state
    std::uint64_t last_id = 0;
    std::uint64_t rows = 0;  // or different points
    std::uint64_t bytes = 0;
    std::string sha256;

    // Only for tried points.
    bool bits() const {
        const auto own = own_name(name);
        return own && own->bits;
    }

    detail::Json json() const {
        using detail::Json;
        const bool of_trials = kind != FileKind::kState;
        auto out = detail::object_json();
        out.members["name"] = Json::string(name);
        out.members["kind"] = Json::string(kind_word(kind));
        out.members["first_id"] = of_trials ? decimal_json(first_id) : Json{};
        out.members["last_id"] = of_trials ? decimal_json(last_id) : Json{};
        out.members["rows"] = of_trials ? decimal_json(rows) : Json{};
        out.members["bytes"] = decimal_json(bytes);
        out.members["sha256"] = Json::string(sha256);
        return out;
    }

    static FileEntry from_json(const detail::Json& document) {
        using detail::field;
        FileEntry out;
        out.name = field(document, "name").text();
        const auto own = own_name(out.name);
        if (!own || field(document, "kind").text() != kind_word(own->kind))
            throw std::invalid_argument("a file with a strange name: " + out.name);
        out.kind = own->kind;
        if (out.kind != FileKind::kState) {
            out.first_id = decimal_number(field(document, "first_id"));
            out.last_id = decimal_number(field(document, "last_id"));
            out.rows = decimal_number(field(document, "rows"));
            // Trials that only repeat a point add none.
            const bool none = out.rows == 0;
            if (out.first_id != own->first || out.last_id != own->second ||
                (none ? out.kind == FileKind::kRows : out.rows - 1 > out.last_id - out.first_id))
                throw std::invalid_argument("wrong ids or rows for " + out.name);
        }
        out.bytes = decimal_number(field(document, "bytes"));
        out.sha256 = field(document, "sha256").text();
        return out;
    }
};

// Trials that ended because memory or disk space ran out: how many, and the lowest ids of them, in
// whatever order the trials finish.
struct OutOfRoom {
    static constexpr std::size_t kMostIds = 100;

    std::uint64_t trials = 0;
    std::vector<std::uint64_t> ids;

    void add(std::uint64_t id) {
        ++trials;
        ids.insert(std::upper_bound(ids.begin(), ids.end(), id), id);
        if (ids.size() > kMostIds)
            ids.pop_back();
    }

    detail::Json ids_json() const {
        auto out = detail::array_json();
        for (const auto id : ids)
            out.items.push_back(decimal_json(id));
        return out;
    }
};

// What study.json says.
struct Study {
    std::string id;
    // The first trial that was made in this folder. Those below it were taken over from an
    // older study.
    std::uint64_t first_id = 0;
    // The first trial without a row. Every row below it stands in a row file.
    std::uint64_t next_id = 0;
    // Finished trials. With a gap in front of them their rows wait in the state.
    std::uint64_t trials = 0;
    detail::Json trials_by_status = detail::object_json();
    // Those of them that ended because memory or disk space ran out. Better settings can be among
    // them, so every part names them again.
    OutOfRoom out_of_room;
    // What the engine warns of in the trials that were made in this folder.
    cli::EngineWarnings engine_warnings;
    detail::Json best = detail::array_json();
    // What has to stay the same, so that the next part continues this study.
    detail::Json identity = detail::object_json();
    TrialLayout layout;
    // From which trial on which strategy and which version of the optimizer counted. The last one
    // is today's.
    detail::Json strategies = detail::array_json();
    std::vector<FileEntry> rows;   // in the order of their ids
    std::vector<FileEntry> tried;  // so too; none if the sampler doesn't need them
    std::optional<FileEntry> state;

    std::vector<const FileEntry*> files() const {
        std::vector<const FileEntry*> out;
        for (const auto* list : {&rows, &tried})
            for (const auto& entry : *list)
                out.push_back(&entry);
        if (state)
            out.push_back(&*state);
        return out;
    }

    // What the head of each row file says about the study.
    RowOrigin origin() const {
        return {id, detail::sha256(detail::dump_json(identity)),
                strategies.items.empty()
                    ? std::string()
                    : detail::field(strategies.items.back(), "engine").text()};
    }

    // The file, byte for byte. Its last line holds the sum of all lines in front of it.
    std::string text() const {
        using detail::dump_json;
        std::string out = "{\"schema\":\"" + std::string(kSchema) + "\"";
        const auto add = [&](const char* name, const detail::Json& value) {
            out += std::string(",\n\"") + name + "\":" + dump_json(value);
        };
        add("study_id", detail::Json::string(id));
        add("first_id", decimal_json(first_id));
        add("next_id", decimal_json(next_id));
        add("trials", decimal_json(trials));
        add("trials_by_status", trials_by_status);
        add("trials_out_of_room", decimal_json(out_of_room.trials));
        add("out_of_room_trial_ids", out_of_room.ids_json());
        if (!engine_warnings.empty())
            add("engine_warnings", engine_warnings.json(decimal_json));
        add("best", best);
        add("identity", identity);
        add("identity_sha256", detail::Json::string(origin().identity_sha256));
        add("table", layout.json());
        add("strategies", strategies);
        out += ",\n\"files\":[";
        const char* between = "\n";
        for (const auto* entry : files()) {
            out += between + dump_json(entry->json());
            between = ",\n";
        }
        out += "],\n";
        return out + sum_line(out);
    }

    static Study parse(std::string_view text) {
        const auto document = parse_file(kStudyFile, text, kSchema);
        try {
            return from_json(document, text);
        } catch (const std::exception& error) {
            file_damaged(kStudyFile, error.what());
        }
    }

private:
    static std::string sum_line(std::string_view lines) {
        return "\"sha256\":\"" + detail::sha256(lines) + "\"}\n";
    }

    static Study from_json(const detail::Json& document, std::string_view text) {
        using detail::field;
        const auto end = text.rfind("\n\"sha256\":");
        if (end == std::string_view::npos ||
            text.substr(end + 1) != sum_line(text.substr(0, end + 1)))
            throw std::invalid_argument("its check sum is wrong");
        Study out;
        out.id = field(document, "study_id").text();
        out.first_id = decimal_number(field(document, "first_id"));
        out.next_id = decimal_number(field(document, "next_id"));
        out.trials = decimal_number(field(document, "trials"));
        out.trials_by_status = field(document, "trials_by_status");
        out.out_of_room.trials = decimal_number(field(document, "trials_out_of_room"));
        for (const auto& trial : field(document, "out_of_room_trial_ids").items)
            out.out_of_room.ids.push_back(decimal_number(trial));
        if (const auto* warnings = document.find("engine_warnings"))
            out.engine_warnings = cli::EngineWarnings::from_json(*warnings, decimal_number);
        out.best = field(document, "best");
        out.identity = field(document, "identity");
        out.layout = TrialLayout::from_json(field(document, "table"));
        out.strategies = field(document, "strategies");
        for (const auto& item : field(document, "files").items) {
            auto entry = FileEntry::from_json(item);
            if (entry.kind == FileKind::kState) {
                if (out.state)
                    throw std::invalid_argument("two states");
                out.state = std::move(entry);
                continue;
            }
            auto& list = entry.kind == FileKind::kRows ? out.rows : out.tried;
            if ((!list.empty() && entry.first_id <= list.back().last_id) ||
                entry.last_id >= out.next_id)
                throw std::invalid_argument("files that don't follow each other");
            list.push_back(std::move(entry));
        }
        return out;
    }
};

inline std::string new_study_id() {
    std::random_device random;
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (int part = 0; part < 4; ++part)
        out << std::setw(8) << (random() & 0xffffffffU);
    return out.str();
}

inline Study read_study(const std::filesystem::path& folder) {
    const InputFile input(folder / kStudyFile);
    return Study::parse(input.bytes());
}

inline bool stands(const std::filesystem::path& path) {
    std::error_code error;
    return std::filesystem::exists(path, error);
}

// Calls `work` with the study. Another program may join files of the same folder meanwhile. So
// if a file has gone and study.json is a new one, `work` is called again with that.
template <class Work>
void with_study(const std::filesystem::path& folder, Work work) {
    auto study = read_study(folder);
    for (;;) {
        try {
            work(study);
            return;
        } catch (const HpoError& error) {
            if (error.code() != "hpo_study_file_missing")
                throw;
            auto now = read_study(folder);
            if (now.text() == study.text())
                throw;
            study = std::move(now);
        }
    }
}

// ---- files of a study ----

// Opens a row file and refuses it if it isn't exactly the one that study.json names.
inline std::unique_ptr<RowFile> open_rows(const std::filesystem::path& path,
                                          const FileEntry& entry, const RowTable& table,
                                          const std::string& study_id) {
    auto file = std::make_unique<RowFile>(path, table, study_id);
    file->input().require(entry.bytes, entry.sha256);
    std::optional<std::uint64_t> last;
    for (const auto& block : file->blocks())
        for (const auto id : file->ids(block)) {
            if (last ? id <= *last : id != entry.first_id)
                file_damaged(entry.name, "its trials don't follow each other");
            last = id;
        }
    if (last != entry.last_id || file->rows() != entry.rows)
        file_damaged(entry.name, "it has other trials than study.json says");
    return file;
}

// Adds the points of a bitmap to `bits`, if the file is exactly the one that study.json names.
inline void read_bits(const std::filesystem::path& path, const FileEntry& entry, PointBits& bits) {
    const InputFile input(path);
    input.require(entry.bytes, entry.sha256);
    const auto before = bits.size();
    bits.add(input.bytes(), entry.name);
    if (before == 0 && bits.size() != entry.rows)
        file_damaged(entry.name, "it has another number of points than study.json says");
}

// Reads a file of tried points from end to end.
inline void check_points(const std::filesystem::path& path, const FileEntry& entry) {
    if (!entry.bits()) {
        PointRun(path, entry.rows, entry.name).check(entry.bytes, entry.sha256);
        return;
    }
    PointBits bits(8 * entry.bytes);
    read_bits(path, entry, bits);
}

// ---- joining ----

// Files belong to classes by their size. Sixteen neighbours of one class become one file. So a
// study has few files, however many parts it was made in, and a row is written only a few times.
// A file of the last class is never joined again.
inline constexpr std::uint64_t kClassBegins[] = {std::uint64_t{64} << 10, std::uint64_t{1} << 20,
                                                 std::uint64_t{16} << 20, std::uint64_t{192} << 20};
inline constexpr std::size_t kLastJoinedClass = std::size(kClassBegins) - 1;
inline constexpr std::size_t kNeighbours = 16;
// The last step waits for so many bytes. A joined file is smaller than its sources together, since
// it has one head for all of them, and it has to be large enough for the last class. Otherwise
// every small file behind it would be a reason to write all of it again.
inline constexpr std::uint64_t kLastJoin =
    kClassBegins[kLastJoinedClass] + (std::uint64_t{16} << 20);

// Files from one place in their list up to another one, and their size.
struct JoinRange {
    std::size_t begin = 0;
    std::size_t end = 0;
    std::uint64_t bytes = 0;
};

// The first join that is due among these files, as places in `files`.
inline std::optional<std::pair<std::size_t, std::size_t>> next_join(
    const std::vector<JoinRange>& files) {
    for (std::size_t level = 0; level <= kLastJoinedClass; ++level) {
        // Larger files separate the neighbours. Smaller ones between them are taken along.
        std::size_t begin = 0;
        std::size_t many = 0;
        std::uint64_t bytes = 0;
        for (std::size_t place = 0; place < files.size(); ++place) {
            const auto size = files[place].bytes;
            const auto own = static_cast<std::size_t>(
                std::upper_bound(std::begin(kClassBegins), std::end(kClassBegins), size) -
                std::begin(kClassBegins));
            if (own > level) {
                begin = place + 1;
                many = 0;
                bytes = 0;
                continue;
            }
            many += own == level ? 1 : 0;
            bytes += size;
            // The last step doesn't wait for sixteen, but for the size at which a file is final.
            if (level < kLastJoinedClass ? many == kNeighbours : bytes >= kLastJoin)
                return std::make_pair(begin, place + 1);
        }
    }
    return std::nullopt;
}

// The joins that are due among the entries from one place up to another one. If a joined file
// would at once be joined again, it is one join. A file in `apart` is never joined.
inline std::vector<JoinRange> due_joins(const std::vector<FileEntry>& entries, std::size_t begin,
                                        std::size_t end,
                                        const std::unordered_set<std::string>& apart = {}) {
    constexpr auto kFinal = std::numeric_limits<std::uint64_t>::max();
    std::vector<JoinRange> files;
    for (auto place = begin; place < end; ++place) {
        const auto& entry = entries[place];
        files.push_back({place, place + 1, apart.count(entry.name) != 0 ? kFinal : entry.bytes});
    }
    while (const auto join = next_join(files)) {
        auto& first = files[join->first];
        for (auto place = join->first + 1; place < join->second; ++place) {
            first.end = files[place].end;
            first.bytes += files[place].bytes;
        }
        files.erase(files.begin() + static_cast<std::ptrdiff_t>(join->first + 1),
                    files.begin() + static_cast<std::ptrdiff_t>(join->second));
    }
    files.erase(std::remove_if(files.begin(), files.end(),
                               [](const JoinRange& file) { return file.end - file.begin == 1; }),
                files.end());
    return files;
}

// A join of row files or of files with tried points.
struct Join {
    FileKind kind = FileKind::kRows;
    JoinRange range;
};

// All joins that are due in a study. The points of an older study aren't joined with its own ones,
// since some samplers have to tell them apart.
inline std::vector<Join> due_joins(const Study& study,
                                   const std::unordered_set<std::string>& apart = {}) {
    std::vector<Join> out;
    const auto add = [&](FileKind kind, const std::vector<FileEntry>& entries, std::size_t begin,
                         std::size_t end) {
        for (const auto& range : due_joins(entries, begin, end, apart))
            out.push_back({kind, range});
    };
    const auto own = static_cast<std::size_t>(
        std::find_if(study.tried.begin(), study.tried.end(),
                     [&](const auto& entry) { return entry.first_id >= study.first_id; }) -
        study.tried.begin());
    add(FileKind::kRows, study.rows, 0, study.rows.size());
    add(FileKind::kTried, study.tried, 0, own);
    add(FileKind::kTried, study.tried, own, study.tried.size());
    return out;
}

// Refuses a join that the disk has no room for. So it doesn't take the last room away from the
// trials that run beside it. A joined file is smaller than its sources together.
inline void require_room(const std::filesystem::path& path, std::uint64_t bytes) {
    std::error_code error;
    const auto disk = std::filesystem::space(path.parent_path(), error);
    if (!error && disk.capacity != 0 && disk.available < bytes)
        io_failed("write", path, ENOSPC);
}

// Writes the row files of a range as one under its temporary name, reads that back and compares
// every row. The next commit gives it its name.
inline FileEntry join_rows(const std::filesystem::path& folder, const Study& study,
                           const JoinRange& range, const Probe& probe) {
    const RowTable table(study.layout.columns());
    std::vector<std::unique_ptr<RowFile>> sources;
    std::vector<const RowFile*> before;
    FileEntry entry;
    for (auto place = range.begin; place < range.end; ++place) {
        const auto& source = study.rows[place];
        probe.at("open");
        sources.push_back(open_rows(folder / source.name, source, table, study.id));
        before.push_back(sources.back().get());
        entry.rows += source.rows;
    }
    entry.first_id = study.rows[range.begin].first_id;
    entry.last_id = study.rows[range.end - 1].last_id;
    entry.name = rows_name(entry.first_id, entry.last_id);
    const auto path = folder / (entry.name + kTemporary);
    require_room(path, range.bytes);
    {
        OutputFile out(path, probe);
        RowWriter writer(out, table, study.origin(), entry.first_id, entry.last_id);
        RowBlock open(table);
        RowBlock read(table);
        const auto close = [&] {
            if (open.rows() != 0)
                writer.add(open.encode(), open.rows());
            open.clear();
        };
        for (const auto& source : sources)
            for (const auto& block : source->blocks()) {
                if (block.rows >= table.block_rows()) {
                    close();
                    writer.add(source->bytes(block), block.rows);
                    continue;
                }
                source->read(block, read);
                for (std::size_t row = 0; row < read.rows(); ++row) {
                    open.append(read, row);
                    if (open.full())
                        close();
                }
            }
        close();
        writer.finish();
        out.finish();
        entry.bytes = out.bytes();
        entry.sha256 = out.sha256();
    }
    try {
        const auto joined = open_rows(path, entry, table, study.id);
        if (!same_rows(RowCursor(before, table), RowCursor({joined.get()}, table)))
            file_damaged(entry.name, "it has other rows than the files that it was made of");
    } catch (...) {
        ::unlink(path.c_str());
        throw;
    }
    return entry;
}

// The same for files with sorted points.
inline FileEntry join_points(const std::filesystem::path& folder, const Study& study,
                             const JoinRange& range, const Probe& probe) {
    std::vector<std::unique_ptr<PointRun>> sources;
    std::vector<const PointRun*> before;
    FileEntry entry;
    entry.kind = FileKind::kTried;
    for (auto place = range.begin; place < range.end; ++place) {
        const auto& source = study.tried[place];
        probe.at("open");
        sources.push_back(
            std::make_unique<PointRun>(folder / source.name, source.rows, source.name));
        before.push_back(sources.back().get());
        entry.rows += source.rows;
    }
    entry.first_id = study.tried[range.begin].first_id;
    entry.last_id = study.tried[range.end - 1].last_id;
    entry.name = tried_name(entry.first_id, entry.last_id, false);
    const auto path = folder / (entry.name + kTemporary);
    require_room(path, range.bytes);
    {
        OutputFile out(path, probe);
        PointWriter writer(out);
        PointMerge points(before);
        while (const auto point = points.next())
            writer.add(*point);
        writer.finish();
        out.finish();
        entry.bytes = out.bytes();
        entry.sha256 = out.sha256();
    }
    try {
        const PointRun joined(path, entry.rows, entry.name);
        joined.check(entry.bytes, entry.sha256);
        PointMerge points(before);
        for (std::uint64_t place = 0; place < joined.size(); ++place)
            if (points.next() != joined.at(place))
                file_damaged(entry.name, "it has other points than the files that it was made of");
    } catch (...) {
        ::unlink(path.c_str());
        throw;
    }
    return entry;
}

inline FileEntry join_files(const std::filesystem::path& folder, const Study& study,
                            const Join& join, const Probe& probe) {
    return join.kind == FileKind::kRows ? join_rows(folder, study, join.range, probe)
                                        : join_points(folder, study, join.range, probe);
}

// Puts a joined file into the place of those that it was made of.
inline void replace_files(Study& study, FileEntry joined) {
    auto& entries = joined.kind == FileKind::kRows ? study.rows : study.tried;
    const auto begin = std::find_if(entries.begin(), entries.end(), [&](const auto& entry) {
        return entry.first_id == joined.first_id;
    });
    const auto last = std::find_if(begin, entries.end(), [&](const auto& entry) {
        return entry.last_id == joined.last_id;
    });
    if (last == entries.end())
        throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                              "a joined file doesn't fit its study");
    *begin = std::move(joined);
    entries.erase(begin + 1, last + 1);
}

// ---- changing a folder ----

// Which files a study has now and hadn't before, and the other way round.
struct FileChanges {
    std::vector<FileEntry> added;
    std::vector<FileEntry> replaced;
};

inline FileChanges file_changes(const Study* before, const Study& after) {
    const auto names = [](const std::vector<const FileEntry*>& files) {
        std::unordered_set<std::string> out;
        for (const auto* entry : files)
            out.insert(entry->name);
        return out;
    };
    const auto old_files = before ? before->files() : std::vector<const FileEntry*>{};
    const auto new_files = after.files();
    const auto old_names = names(old_files);
    const auto new_names = names(new_files);
    FileChanges out;
    for (const auto* entry : new_files)
        if (old_names.count(entry->name) == 0)
            out.added.push_back(*entry);
    for (const auto* entry : old_files)
        if (new_names.count(entry->name) == 0)
            out.replaced.push_back(*entry);
    return out;
}

// Only one program at a time may change a folder. The lock goes away with the process, however
// it ends.
class FolderLock final {
public:
    explicit FolderLock(const std::filesystem::path& folder)
        : descriptor_(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
        if (descriptor_ < 0)
            io_failed("open", folder, errno);
        const int error = detail::lock_folder(descriptor_);
        if (error == 0)
            return;
        ::close(descriptor_);
        if (error == EWOULDBLOCK)
            throw TypedHpoError<std::runtime_error>(
                "hpo_study_locked", {},
                "another program is at work in the study folder " + folder.string());
        io_failed("lock", folder, error);
    }

    ~FolderLock() { ::close(descriptor_); }

    // The open file that has the lock.
    int descriptor() const noexcept { return descriptor_; }

    FolderLock(const FolderLock&) = delete;
    FolderLock& operator=(const FolderLock&) = delete;

private:
    int descriptor_;
};

// Makes the folder of a new study if it isn't there yet.
inline void make_folder(const std::filesystem::path& folder) {
    if (::mkdir(folder.c_str(), 0777) == 0) {
        const auto parent = folder.parent_path();
        sync_folder(parent.empty() ? std::filesystem::path(".") : parent);
    } else if (errno != EEXIST) {
        io_failed("create", folder, errno);
    }
}

// Whether writing to `path` would take one of the study's own files: by its name, which the study
// can also give later, or by a link.
inline bool is_own_file(const std::filesystem::path& folder, const std::filesystem::path& path) {
    const auto own = [](std::string name) {
        const std::string_view ending(kTemporary);
        if (name.size() > ending.size() &&
            name.compare(name.size() - ending.size(), ending.size(), ending) == 0)
            name.resize(name.size() - ending.size());
        return name == kStudyFile || own_name(name).has_value();
    };
    std::error_code error;
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    if (std::filesystem::equivalent(parent, folder, error) && own(path.filename().string()))
        return true;
    std::filesystem::directory_iterator item(folder, error);
    for (; !error && item != std::filesystem::directory_iterator(); item.increment(error)) {
        std::error_code no_such_file;
        if (own(item->path().filename().string()) &&
            std::filesystem::equivalent(item->path(), path, no_such_file))
            return true;
    }
    return false;
}

// The one program that changes a folder. New files are written under temporary names. A commit
// gives them their names and then replaces study.json. Whenever the process ends, the folder
// holds the study of the last commit, whole.
class StudyWriter final {
public:
    StudyWriter(std::filesystem::path folder, bool keep_replaced, Probe probe = {})
        : folder_(std::move(folder)), keep_replaced_(keep_replaced), probe_(std::move(probe)),
          lock_(folder_) {
        if (stands(folder_ / kStudyFile))
            study_ = read_study(folder_);
        find_leftovers();
    }

    const std::filesystem::path& folder() const noexcept { return folder_; }
    const Probe& probe() const noexcept { return probe_; }
    // The open file that holds the folder for this program.
    int lock() const noexcept { return lock_.descriptor(); }
    // As study.json has it now. Nothing in a new folder.
    const std::optional<Study>& study() const noexcept { return study_; }

    // Everything that waits in `rows`, as a new row file. The buffer is empty afterwards.
    FileEntry write_rows(const Study& study, const RowTable& table, RowBuffer& rows) const {
        FileEntry entry;
        entry.first_id = rows.first_id();
        entry.last_id = rows.last_id();
        entry.rows = rows.rows();
        entry.name = rows_name(entry.first_id, entry.last_id);
        OutputFile out(folder_ / (entry.name + kTemporary), probe_);
        RowWriter writer(out, table, study.origin(), entry.first_id, entry.last_id);
        for (const auto& block : rows.take())
            writer.add(block.bytes, block.rows);
        writer.finish();
        out.finish();
        entry.bytes = out.bytes();
        entry.sha256 = out.sha256();
        return entry;
    }

    FileEntry write_state(std::uint64_t next_id, std::string_view text) const {
        std::uint64_t number = 1;
        if (study_ && study_->state)
            if (const auto now = own_name(study_->state->name); now && now->first == next_id)
                number = now->second + 1;
        FileEntry entry;
        entry.kind = FileKind::kState;
        entry.name = state_name(next_id, number);
        OutputFile out(folder_ / (entry.name + kTemporary), probe_);
        out.write(text);
        out.finish();
        entry.bytes = out.bytes();
        entry.sha256 = out.sha256();
        return entry;
    }

    // The joins that are due, without those that this part has had to leave out.
    std::vector<Join> possible_joins(const Study& study) const {
        auto out = due_joins(study, damaged_);
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [&](const Join& join) { return join.range.bytes >= too_large_; }),
                  out.end());
        return out;
    }

    // Makes a join for a part, which can do without it. Nothing if one of its files isn't there:
    // somebody can keep the files elsewhere, and take them away also while they are read, and a
    // later plan names them again. Nothing either if one is damaged or if the disk has no room.
    // The part says that once and doesn't try again.
    std::optional<FileEntry> join_if_possible(const Study& study, const Join& join) {
        const auto& entries = join.kind == FileKind::kRows ? study.rows : study.tried;
        const auto any = [&](const auto& fits) {
            for (auto place = join.range.begin; place < join.range.end; ++place)
                if (fits(entries[place].name))
                    return true;
            return false;
        };
        const auto say = [](const std::string& why) {
            cli::say(why + "; the part goes on and leaves this join out");
        };
        if (any([&](const std::string& name) { return !stands(folder_ / name); }))
            return std::nullopt;
        try {
            return join_files(folder_, study, join, probe_);
        } catch (const FileDamaged& error) {
            say(error.what());
            // The files on both sides of a damaged one can still be joined.
            if (any([&](const std::string& name) { return name == error.name(); }))
                damaged_.insert(error.name());
            else
                too_large_ = std::min(too_large_, join.range.bytes);
        } catch (const HpoError& error) {
            if (error.code() == "hpo_study_file_missing")
                return std::nullopt;
            if (error.code() != "hpo_study_disk_full")
                throw;
            if (!std::exchange(no_room_told_, true))
                say(error.what());
            too_large_ = std::min(too_large_, join.range.bytes);
        }
        return std::nullopt;
    }

    // Makes `next` the study of this folder. Its files that study.json doesn't name yet stand
    // under temporary names.
    FileChanges commit(Study next) {
        auto changes = file_changes(study_ ? &*study_ : nullptr, next);
        // So a folder with files and without study.json has lost it, and isn't a new one.
        if (!study_ && !changes.added.empty())
            throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                                  "the first commit of a study has no files");
        for (const auto& entry : changes.added)
            give_name(entry.name);
        if (!changes.added.empty())
            sync_names();
        OutputFile out(folder_ / (std::string(kStudyFile) + kTemporary), probe_);
        out.write(next.text());
        out.finish();
        give_name(kStudyFile);
        sync_names();
        study_ = std::move(next);

        // Nobody needs these any more. One that can't be removed now is a leftover later.
        auto names = std::exchange(leftovers_, {});
        if (!keep_replaced_)
            for (const auto& entry : changes.replaced)
                names.push_back(entry.name);
        std::unordered_set<std::string> named;
        if (!names.empty())
            for (const auto* entry : study_->files())
                named.insert(entry->name);
        for (const auto& name : names) {
            if (named.count(name) != 0)
                continue;
            probe_.at("remove");
            ::unlink((folder_ / name).c_str());
        }
        return changes;
    }

private:
    void give_name(const std::string& name) const {
        probe_.at("rename");
        if (::rename((folder_ / (name + kTemporary)).c_str(), (folder_ / name).c_str()) != 0)
            io_failed("rename", folder_ / name, errno);
    }

    void sync_names() const {
        probe_.at("sync folder");
        if (probe_.sync)
            sync_folder(folder_);
    }

    // Files with names of ours that study.json doesn't name: a part was stopped between two
    // steps. With `keep_replaced` those of older trials stay, since they were replaced.
    void find_leftovers() {
        std::unordered_set<std::string> named;
        if (study_)
            for (const auto* entry : study_->files())
                named.insert(entry->name);
        std::error_code error;
        std::filesystem::directory_iterator item(folder_, error);
        for (; !error && item != std::filesystem::directory_iterator(); item.increment(error)) {
            const auto name = item->path().filename().string();
            const std::string_view ending(kTemporary);
            if (name.size() > ending.size() &&
                name.compare(name.size() - ending.size(), ending.size(), ending) == 0) {
                const auto wanted = name.substr(0, name.size() - ending.size());
                if (wanted != kStudyFile && !own_name(wanted))
                    continue;
                // No study names a half written file, and on a full disk the next commit can need
                // its room.
                probe_.at("remove");
                if (::unlink(item->path().c_str()) != 0)
                    leftovers_.push_back(name);
                continue;
            }
            const auto own = own_name(name);
            if (!own || named.count(name) != 0)
                continue;
            if (!study_)
                file_missing(kStudyFile);
            const bool replaced = own->kind == FileKind::kState
                ? own->first <= study_->next_id
                : own->second < study_->next_id;
            if (!keep_replaced_ || !replaced)
                leftovers_.push_back(name);
        }
        if (error)
            io_failed("read", folder_, error.value());
    }

    std::filesystem::path folder_;
    bool keep_replaced_;
    Probe probe_;
    FolderLock lock_;
    std::optional<Study> study_;
    std::vector<std::string> leftovers_;
    // What this part doesn't join: these files, and files of so many bytes together.
    std::unordered_set<std::string> damaged_;
    std::uint64_t too_large_ = std::numeric_limits<std::uint64_t>::max();
    bool no_room_told_ = false;
};

// ---- checking ----

// What the next part has to have at hand beside study.json.
inline std::vector<const FileEntry*> needed_files(const Study& study) {
    std::vector<const FileEntry*> out;
    if (study.state)
        out.push_back(&*study.state);
    for (const auto& entry : study.tried)
        out.push_back(&entry);
    for (const auto& join : due_joins(study))
        if (join.kind == FileKind::kRows)
            for (auto place = join.range.begin; place < join.range.end; ++place)
                out.push_back(&study.rows[place]);
    return out;
}

// The row files that study.json names and the folder hasn't. A part can do without them.
inline std::vector<std::string> missing_rows(const std::filesystem::path& folder,
                                             const Study& study) {
    std::vector<std::string> out;
    for (const auto& entry : study.rows)
        if (!stands(folder / entry.name))
            out.push_back(entry.name);
    return out;
}

struct CheckedFiles {
    std::vector<std::string> right;
    std::vector<std::string> missing;
};

// Those of these files that study.json names now.
inline std::vector<std::string> still_named(const std::filesystem::path& folder,
                                            const std::vector<std::string>& names) {
    const auto study = read_study(folder);
    std::unordered_set<std::string> named;
    for (const auto* entry : study.files())
        named.insert(entry->name);
    std::vector<std::string> out;
    std::copy_if(names.begin(), names.end(), std::back_inserter(out),
                 [&](const std::string& name) { return named.count(name) != 0; });
    return out;
}

// Reads the files from end to end and refuses the first one that is damaged. One that isn't
// there is refused too if the next part needs it. A part can be at work meanwhile and replace
// files. What study.json doesn't name any more by then is left out, and not looked for again:
// so the check comes to its end however fast the study goes on.
inline CheckedFiles check_files(const std::filesystem::path& folder, const Study& study,
                                bool needed_only) {
    const RowTable table(study.layout.columns());
    const auto check = [&](const FileEntry& entry) {
        const auto path = folder / entry.name;
        if (entry.kind == FileKind::kRows)
            open_rows(path, entry, table, study.id);
        else if (entry.kind == FileKind::kTried)
            check_points(path, entry);
        else
            InputFile(path).require(entry.bytes, entry.sha256);
    };
    CheckedFiles out;
    std::vector<std::string> gone;
    for (const auto* entry : needed_only ? needed_files(study) : study.files()) {
        try {
            check(*entry);
            out.right.push_back(entry->name);
        } catch (const HpoError& error) {
            if (error.code() != "hpo_study_file_missing" ||
                (needed_only && !still_named(folder, {entry->name}).empty()))
                throw;
            gone.push_back(entry->name);
        }
    }
    if (!needed_only && !gone.empty())
        out.missing = still_named(folder, gone);
    return out;
}

}  // namespace pineforge::hpo::study
