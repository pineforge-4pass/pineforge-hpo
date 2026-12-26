#pragma once

// The rows of a study in its folder: the columns of the table `trials`, blocks of rows, and the
// files that are made of them. docs/study-folder.md describes the format. The engine's own header
// reads such a file, so what stands here is the writer and a thin layer over that reader.

#include <pineforge/hpo/error.hpp>
#include <pineforge/result_file.h>

#include "continuation.hpp"
#include "sha256.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace pineforge::hpo::study {

[[noreturn]] inline void file_missing(const std::string& name) {
    throw TypedHpoError<std::runtime_error>("hpo_study_file_missing", {},
                                            "a file of the study is missing: " + name);
}

// A file isn't byte for byte the one that study.json names.
class FileDamaged final : public TypedHpoError<std::runtime_error> {
public:
    FileDamaged(const std::string& name, const std::string& why)
        : TypedHpoError<std::runtime_error>("hpo_study_file_damaged", {},
                                            "a file of the study is damaged: " + name + ": " + why),
          name_(name) {}

    const std::string& name() const noexcept { return name_; }

private:
    std::string name_;
};

[[noreturn]] inline void file_damaged(const std::string& name, const std::string& why) {
    throw FileDamaged(name, why);
}

// `operation` is one of the words that the failure catalogue lists for this code.
[[noreturn]] inline void io_failed(const char* operation, const std::filesystem::path& path,
                                   int error) {
    if (error == ENOSPC || error == EDQUOT)
        throw TypedHpoError<std::runtime_error>(
            "hpo_study_disk_full", {}, "no room on the disk to write " + path.string());
    throw TypedHpoError<std::runtime_error>(
        "hpo_study_io_failed", {{"operation", operation}},
        std::string("cannot ") + operation + ' ' + path.string() + ": " +
            std::generic_category().message(error));
}

// What a test can watch, break and leave out. The program leaves all of it as it is here.
struct Probe {
    // Called in front of every step that changes the folder, and before a join opens a file.
    std::function<void(const char* step)> step;
    // Gives the errno that a write of so many bytes ends with, or 0 to let it happen.
    std::function<int(std::size_t bytes)> write;
    // Whether files are brought to the disk. It takes most of the time of a commit, and a test
    // that ends the process and not the computer can do without it.
    bool sync = true;

    void at(const char* name) const {
        if (step)
            step(name);
    }
};

inline void sync_file(int descriptor, const std::filesystem::path& path) {
#ifdef F_FULLFSYNC
    if (::fcntl(descriptor, F_FULLFSYNC) == 0)
        return;
#endif
    while (::fsync(descriptor) != 0)
        if (errno != EINTR)
            io_failed("sync", path, errno);
}

// Makes the names in a folder last. A file system that can't do that for a folder says so with
// one of three errors, and then there is nothing more to do.
inline void sync_folder(const std::filesystem::path& folder) {
    const int descriptor = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (descriptor < 0)
        io_failed("open", folder, errno);
    int error = 0;
    while (::fsync(descriptor) != 0) {
        error = errno;
        if (error != EINTR)
            break;
        error = 0;
    }
    ::close(descriptor);
    if (error != 0 && error != EINVAL && error != ENOTSUP && error != EBADF)
        io_failed("sync", folder, error);
}

// A new file under a temporary name, written from the beginning to the end. If it isn't finished,
// it is removed again.
class OutputFile final {
public:
    OutputFile(std::filesystem::path path, const Probe& probe)
        : path_(std::move(path)), probe_(probe) {
        probe_.at("create");
        descriptor_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        if (descriptor_ < 0)
            io_failed("create", path_, errno);
    }

    ~OutputFile() {
        if (descriptor_ < 0)
            return;
        ::close(descriptor_);
        ::unlink(path_.c_str());
    }

    OutputFile(const OutputFile&) = delete;
    OutputFile& operator=(const OutputFile&) = delete;

    void write(std::string_view bytes) {
        probe_.at("write");
        sum_.update(bytes.data(), bytes.size());
        bytes_ += bytes.size();
        while (!bytes.empty()) {
            const auto chunk = std::min(bytes.size(), std::size_t{64} * 1024 * 1024);
            if (const int refused = probe_.write ? probe_.write(chunk) : 0; refused != 0)
                io_failed("write", path_, refused);
            const auto count = ::write(descriptor_, bytes.data(), chunk);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                io_failed("write", path_, count < 0 ? errno : EIO);
            bytes.remove_prefix(static_cast<std::size_t>(count));
        }
    }

    void finish() {
        probe_.at("sync");
        if (probe_.sync)
            sync_file(descriptor_, path_);
        const int descriptor = std::exchange(descriptor_, -1);
        if (::close(descriptor) != 0 && errno != EINTR) {
            const int error = errno;
            ::unlink(path_.c_str());
            io_failed("write", path_, error);
        }
    }

    const std::filesystem::path& path() const noexcept { return path_; }
    std::uint64_t bytes() const noexcept { return bytes_; }
    std::string sha256() const { return sum_.hex_digest(); }

private:
    std::filesystem::path path_;
    const Probe& probe_;
    detail::Sha256 sum_;
    std::uint64_t bytes_ = 0;
    int descriptor_ = -1;
};

// A whole file in memory, mapped and not copied.
class InputFile final {
public:
    explicit InputFile(const std::filesystem::path& path) : name_(path.filename().string()) {
        const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (descriptor < 0) {
            if (errno == ENOENT)
                file_missing(name_);
            io_failed("open", path, errno);
        }
        struct stat status {};
        const bool known = ::fstat(descriptor, &status) == 0;
        const int error = errno;
        if (known && S_ISREG(status.st_mode) && status.st_size > 0) {
            size_ = static_cast<std::size_t>(status.st_size);
            void* data = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, descriptor, 0);
            const int refused = errno;
            ::close(descriptor);
            if (data == MAP_FAILED)
                io_failed("read", path, refused);
            data_ = data;
            return;
        }
        ::close(descriptor);
        if (!known)
            io_failed("read", path, error);
        if (!S_ISREG(status.st_mode))
            file_damaged(name_, "it isn't a file");
    }

    ~InputFile() {
        if (data_)
            ::munmap(data_, size_);
    }

    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;

    const std::string& name() const noexcept { return name_; }
    std::string_view bytes() const noexcept {
        return {data_ ? static_cast<const char*>(data_) : "", size_};
    }

    // Only small pieces here and there will be asked for. So the system shouldn't read what lies
    // around them.
    void expect_jumps() noexcept {
        around_ = 0;
        if (data_)
            ::madvise(data_, size_, MADV_RANDOM);
    }

    // Has the system bring a piece into memory and doesn't wait for it. So many pieces can come at
    // the same time. What the system leaves out comes when it is read.
    void fetch(std::size_t at, std::size_t bytes) const noexcept {
        if (!data_)
            return;
        const auto page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        const auto begin = (at - std::min(at, around_)) / page * page;
        const auto end = std::min(size_, at + bytes + around_);
        ::madvise(static_cast<char*>(data_) + begin, end - begin, MADV_WILLNEED);
    }

    // Refuses a file that isn't the one that study.json names.
    void require(std::uint64_t bytes, const std::string& sha256) const {
        if (size_ != bytes)
            file_damaged(name_, "it has " + std::to_string(size_) + " bytes instead of " +
                                    std::to_string(bytes));
        if (detail::sha256(this->bytes()) != sha256)
            file_damaged(name_, "its check sum isn't the one that study.json names");
    }

private:
    std::string name_;
    void* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t around_ = std::size_t{64} << 10;  // read on both sides of a piece, as Linux does
};

// ---- cells ----

enum class ColumnType : std::uint8_t { kInteger, kUnsigned, kBoolean, kReal, kText };

inline constexpr std::uint64_t kMissingReal = 0x7ff8000000000000ULL;

inline double real_of(std::uint64_t bits) {
    double value;
    static_assert(sizeof(value) == sizeof(bits), "a double has 64 bits");
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// The bits of a value. One that isn't finite is a missing one, as a trial's line writes `null`.
inline std::uint64_t bits_of(double value) {
    if (!std::isfinite(value))
        return kMissingReal;
    std::uint64_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

namespace encoding {

inline void put(std::string& out, std::uint64_t value, unsigned bytes) {
    for (unsigned index = 0; index < bytes; ++index)
        out.push_back(static_cast<char>((value >> (8 * index)) & 0xff));
}

inline std::uint64_t zigzag(std::uint64_t difference) {
    return (difference << 1) ^ (std::uint64_t{0} - (difference >> 63));
}

// Whole numbers in groups of 128, each group with as many bits as its largest one needs.
inline void pack(const std::vector<std::uint64_t>& numbers, std::string& out) {
    constexpr std::size_t kGroup = 128;
    for (std::size_t begin = 0; begin < numbers.size(); begin += kGroup) {
        const auto end = std::min(numbers.size(), begin + kGroup);
        std::uint64_t all = 0;
        for (auto index = begin; index < end; ++index)
            all |= numbers[index];
        unsigned width = 0;
        for (; all != 0; all >>= 1)
            ++width;
        out.push_back(static_cast<char>(width));
        if (width == 0)
            continue;
        std::uint64_t word = 0;
        unsigned filled = 0;
        for (auto index = begin; index < end; ++index) {
            word |= numbers[index] << filled;
            const unsigned room = 64 - filled;
            if (width < room) {
                filled += width;
                continue;
            }
            put(out, word, 8);
            word = width == room ? 0 : numbers[index] >> room;
            filled = width - room;
        }
        put(out, word, (filled + 7) / 8);
    }
}

inline std::uint64_t lowest(const std::vector<std::uint64_t>& values, bool with_sign) {
    auto low = values.front();
    for (const auto value : values)
        if (with_sign ? static_cast<std::int64_t>(value) < static_cast<std::int64_t>(low)
                      : value < low)
            low = value;
    return low;
}

// Whole numbers as distances from the lowest one, as steps, or plain: whichever is smallest.
inline std::string integers(const std::vector<std::uint64_t>& values, bool with_sign,
                            bool plain_allowed = true) {
    if (values.empty())
        return {};
    std::vector<std::uint64_t> numbers(values);
    auto base = lowest(values, with_sign);
    for (auto& number : numbers)
        number -= base;
    std::string best(1, '\1');
    put(best, base, 8);
    pack(numbers, best);

    numbers.clear();
    for (std::size_t index = 1; index < values.size(); ++index)
        numbers.push_back(values[index] - values[index - 1]);
    base = numbers.empty() ? 0 : lowest(numbers, true);
    for (auto& number : numbers)
        number -= base;
    std::string steps(1, '\2');
    put(steps, values.front(), 8);
    put(steps, base, 8);
    pack(numbers, steps);
    if (steps.size() < best.size())
        best = std::move(steps);

    if (plain_allowed && 1 + 8 * values.size() < best.size()) {
        best.assign(1, '\0');
        for (const auto value : values)
            put(best, value, 8);
    }
    return best;
}

// A double as a whole number divided by a power of ten, and what is then left over in its last
// bits. It fits if that is little.
struct Decimal {
    std::int64_t whole = 0;
    std::uint64_t rest = 0;
    bool fits = false;
};

inline Decimal decimal(std::uint64_t bits, double ten) {
    constexpr double kMostExact = 9007199254740991.0;
    const double scaled = real_of(bits) * ten;
    if (!(std::fabs(scaled) <= kMostExact))
        return {};
    const auto whole = static_cast<std::int64_t>(std::llround(scaled));
    const auto rest = zigzag(bits - bits_of(static_cast<double>(whole) / ten));
    return {whole, rest, rest < 256};
}

// Doubles as decimals if that is smaller, else plain. Either way every bit comes back.
inline std::string reals(const std::vector<std::uint64_t>& values) {
    constexpr double kTens[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
                                1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
    std::vector<std::uint64_t> there;
    std::vector<std::uint64_t> gone;
    there.reserve(values.size());
    for (const auto value : values)
        if (value != kMissingReal)
            there.push_back(value);
    const auto missing = values.size() - there.size();

    // A few values are enough to find the power of ten.
    constexpr std::size_t kSample = 64;
    const auto stride = std::max<std::size_t>(1, there.size() / kSample);
    unsigned digits = 0;
    std::size_t fewest = std::numeric_limits<std::size_t>::max();
    std::size_t looked_at = 0;
    for (unsigned candidate = 0; candidate < std::size(kTens) && fewest != 0; ++candidate) {
        std::size_t odd = 0;
        looked_at = 0;
        for (std::size_t index = 0; index < there.size(); index += stride, ++looked_at)
            odd += decimal(there[index], kTens[candidate]).fits ? 0 : 1;
        if (odd < fewest) {
            fewest = odd;
            digits = candidate;
        }
    }

    const auto plain_size = 1 + 8 * values.size();
    if (fewest * 2 <= looked_at) {
        std::string out(1, '\4');
        out.push_back(static_cast<char>(digits));
        put(out, missing, 4);
        if (missing != 0) {
            for (const auto value : values)
                gone.push_back(value == kMissingReal ? 1 : 0);
            pack(gone, out);
        }
        std::vector<std::uint64_t> whole;
        std::vector<std::uint64_t> rest;
        std::string odd;
        std::uint64_t odds = 0;
        whole.reserve(there.size());
        rest.reserve(there.size());
        for (std::size_t place = 0; place < there.size(); ++place) {
            const auto parts = decimal(there[place], kTens[digits]);
            if (parts.fits) {
                whole.push_back(static_cast<std::uint64_t>(parts.whole));
                rest.push_back(parts.rest);
                continue;
            }
            // It stands in full behind the others. Here its place is filled with its neighbour.
            whole.push_back(whole.empty() ? 0 : whole.back());
            rest.push_back(0);
            put(odd, place, 4);
            put(odd, there[place], 8);
            ++odds;
        }
        out += integers(whole, true, false);
        pack(rest, out);
        put(out, odds, 4);
        out += odd;
        if (out.size() < plain_size)
            return out;
    }
    std::string out(1, '\0');
    out.reserve(plain_size);
    for (const auto value : values)
        put(out, value, 8);
    return out;
}

inline std::string texts(const std::vector<std::uint64_t>& numbers,
                         const std::vector<std::string>& list) {
    std::string out(1, '\6');
    put(out, list.size(), 4);
    std::vector<std::uint64_t> sizes;
    sizes.reserve(list.size());
    for (const auto& text : list)
        sizes.push_back(text.size());
    out += integers(sizes, false);
    for (const auto& text : list)
        out += text;
    pack(numbers, out);
    return out;
}

// The bytes in front of the content of a block.
inline std::string block_head(const char* kind, std::uint64_t rows, std::uint64_t content,
                              const std::vector<std::uint32_t>& sizes = {}) {
    const auto head = 48 + 4 * static_cast<std::uint64_t>(sizes.size());
    std::string out("PFRESULT");
    put(out, 1, 2);
    put(out, 0, 2);
    put(out, head, 4);
    put(out, head + content, 8);
    put(out, rows, 8);
    std::string name(kind);
    name.resize(8, '\0');
    out += name;
    put(out, sizes.size(), 4);
    put(out, 0, 4);
    for (const auto size : sizes)
        put(out, size, 4);
    return out;
}

}  // namespace encoding

// ---- the table ----

// One entry in the head's list of columns. With `many` it stands for so many columns, which are
// called name0, name1 and so on.
struct ColumnEntry {
    std::string name;
    ColumnType type = ColumnType::kUnsigned;
    bool optional = false;
    std::optional<std::uint32_t> many = std::nullopt;
};

class RowTable final {
public:
    static constexpr std::size_t kMostColumns = 65536;

    explicit RowTable(const std::vector<ColumnEntry>& entries) : json_("[") {
        for (const auto& entry : entries) {
            const std::size_t many = entry.many.value_or(1);
            if (many == 0)
                continue;
            if (many > kMostColumns - types_.size())
                throw TypedHpoError<std::invalid_argument>(
                    "hpo_study_spec_invalid", {{"reason", "study"}},
                    "a trial of this study has more than 65,536 values, more than a row of a "
                    "study folder can hold; ask for fewer return blocks");
            types_.insert(types_.end(), many, entry.type);
            json_ += json_.size() > 1 ? ",[" : "[";
            json_ += detail::dump_json(detail::Json::string(entry.name)) + ",\"" +
                word(entry.type) + (entry.optional ? "?" : "") + "\",\"\"";
            if (entry.many)
                json_ += ',' + std::to_string(*entry.many);
            json_ += ']';
        }
        json_ += ']';
        // A block holds its values in memory while it is made or read: 32 MiB at most, and so
        // fewer rows than the format allows where a row is long.
        constexpr std::size_t kMostCells = 4 * 1024 * 1024;
        block_rows_ = std::min<std::size_t>(PF_RESULT_MOST_ROWS,
                                            std::max<std::size_t>(1, kMostCells / types_.size()));
    }

    std::size_t columns() const noexcept { return types_.size(); }
    ColumnType type(std::size_t column) const { return types_[column]; }
    // The rows of a full block.
    std::size_t block_rows() const noexcept { return block_rows_; }
    // The columns as the head of a file lists them.
    const std::string& json() const noexcept { return json_; }

private:
    static const char* word(ColumnType type) {
        switch (type) {
        case ColumnType::kInteger: return "i64";
        case ColumnType::kUnsigned: return "u64";
        case ColumnType::kBoolean: return "bool";
        case ColumnType::kReal: return "f64";
        case ColumnType::kText: return "str";
        }
        return "";
    }

    std::vector<ColumnType> types_;
    std::string json_;
    std::size_t block_rows_ = 0;
};

// Rows, column by column. A number stands as its 64 bits. A text stands as its place in the
// column's own list, counted from 1, and as 0 if it is missing.
class RowBlock final {
public:
    explicit RowBlock(const RowTable& table)
        : table_(&table), cells_(table.columns()), texts_(table.columns()) {}

    const RowTable& table() const noexcept { return *table_; }
    std::size_t rows() const noexcept { return cells_.front().size(); }
    bool full() const noexcept {
        return rows() >= table_->block_rows() || text_bytes_ >= kMostTextBytes;
    }

    // A row is added cell by cell, the columns from the first one to the last one.
    void add(std::size_t column, std::uint64_t bits) { cells_[column].push_back(bits); }
    void add_text(std::size_t column, std::optional<std::string_view> text) {
        if (!text) {
            cells_[column].push_back(0);
            return;
        }
        auto& texts = texts_[column];
        const auto [found, added] =
            texts.numbers.emplace(std::string(*text), texts.list.size() + 1);
        if (added) {
            texts.list.emplace_back(*text);
            text_bytes_ += text->size();
        }
        cells_[column].push_back(found->second);
    }

    // Adds a row of another block of the same table.
    void append(const RowBlock& from, std::size_t row) {
        for (std::size_t column = 0; column < cells_.size(); ++column)
            if (table_->type(column) == ColumnType::kText)
                add_text(column, from.text(column, row));
            else
                add(column, from.bits(column, row));
    }

    std::uint64_t bits(std::size_t column, std::size_t row) const { return cells_[column][row]; }
    std::optional<std::string_view> text(std::size_t column, std::size_t row) const {
        const auto number = cells_[column][row];
        if (number == 0)
            return std::nullopt;
        return texts_[column].list[number - 1];
    }
    const std::vector<std::uint64_t>& cells(std::size_t column) const { return cells_[column]; }

    // Fills a column at once, as a reader does.
    void set(std::size_t column, std::vector<std::uint64_t> cells,
             std::vector<std::string> texts = {}) {
        cells_[column] = std::move(cells);
        texts_[column].list = std::move(texts);
    }

    void clear() {
        for (auto& cells : cells_)
            cells.clear();
        for (auto& texts : texts_) {
            texts.list.clear();
            texts.numbers.clear();
        }
        text_bytes_ = 0;
    }

    // The block as it stands in a file.
    std::string encode() const {
        std::string content;
        std::vector<std::uint32_t> sizes;
        sizes.reserve(cells_.size());
        for (std::size_t column = 0; column < cells_.size(); ++column) {
            if (cells_[column].size() != rows())
                throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                                      "a row of the study has a missing cell");
            const auto type = table_->type(column);
            const auto bytes = type == ColumnType::kReal ? encoding::reals(cells_[column])
                : type == ColumnType::kText
                    ? encoding::texts(cells_[column], texts_[column].list)
                    : encoding::integers(cells_[column], type == ColumnType::kInteger);
            sizes.push_back(static_cast<std::uint32_t>(bytes.size()));
            content += bytes;
        }
        return encoding::block_head("trials", rows(), content.size(), sizes) + content;
    }

private:
    // A text can have some kilobytes. So a block ends early if it has very many of them.
    static constexpr std::size_t kMostTextBytes = 16 * 1024 * 1024;

    struct Texts {
        std::vector<std::string> list;
        std::unordered_map<std::string, std::uint64_t> numbers;
    };

    const RowTable* table_;
    std::vector<std::vector<std::uint64_t>> cells_;
    std::vector<Texts> texts_;
    std::size_t text_bytes_ = 0;
};

// ---- a row file ----

// What the head of a row file says about the study.
struct RowOrigin {
    std::string study_id;
    std::string identity_sha256;
    std::string engine;
};

// Writes a row file: first the head, then the blocks that are handed over, then the end.
class RowWriter final {
public:
    RowWriter(OutputFile& out, const RowTable& table, const RowOrigin& origin,
              std::uint64_t first_id, std::uint64_t last_id)
        : out_(out) {
        const auto text = [](const std::string& value) {
            return detail::dump_json(detail::Json::string(value));
        };
        const auto head = "{\"schema\":\"pineforge-result\",\"version\":1,\"run_id\":" +
            text(origin.study_id) + ",\"engine\":" + text(origin.engine) +
            ",\"tables\":{\"trials\":" + table.json() + "},\"origin\":{\"study\":{\"id\":" +
            text(origin.study_id) + ",\"identity_sha256\":" + text(origin.identity_sha256) +
            ",\"first_id\":\"" + std::to_string(first_id) + "\",\"last_id\":\"" +
            std::to_string(last_id) + "\"}}}";
        out_.write(encoding::block_head("head", 1, head.size()) + head);
    }

    void add(std::string_view block, std::uint64_t rows) {
        out_.write(block);
        rows_ += rows;
    }

    void finish() {
        std::string counts;
        encoding::put(counts, 0, 4);  // nothing follows
        encoding::put(counts, 1, 4);  // one table
        counts.append("trials\0\0", 8);
        encoding::put(counts, rows_, 8);
        out_.write(encoding::block_head("end", 1, counts.size() + 32) + counts);
        // The check sum covers every byte of the file in front of it.
        const auto digits = out_.sha256();
        std::string sum;
        for (std::size_t index = 0; index < digits.size(); index += 2)
            sum.push_back(
                static_cast<char>(std::stoi(digits.substr(index, 2), nullptr, 16)));
        out_.write(sum);
    }

private:
    OutputFile& out_;
    std::uint64_t rows_ = 0;
};

// A row file that has been checked from its first byte to its last one.
class RowFile final {
public:
    struct Block {
        pf_result_block_t place;
        std::uint64_t rows = 0;
    };

    RowFile(const std::filesystem::path& path, const RowTable& table,
            const std::string& study_id)
        : input_(path), table_(table), file_(std::make_unique<pf_result_file_t>()) {
        const auto bytes = input_.bytes();
        if (pf_result_open(file_.get(), bytes.data(), bytes.size()) != PF_RESULT_OK)
            file_damaged(input_.name(), std::string(file_->fault.what) + " (byte " +
                                            std::to_string(file_->fault.at) + ')');
        const std::string_view head(file_->head.data, file_->head.size);
        if (std::string_view(file_->run_id.data, file_->run_id.size) != study_id)
            file_damaged(input_.name(), "it belongs to another study");
        if (head.find("\"tables\":{\"trials\":" + table.json() + '}') == std::string_view::npos)
            file_damaged(input_.name(), "it has other columns than this study");
        columns_.resize(table.columns());
        for (std::size_t column = 0; column < columns_.size(); ++column)
            if (!pf_result_get_column(file_.get(), "trials", static_cast<std::uint32_t>(column),
                                      &columns_[column]))
                file_damaged(input_.name(), "a column is missing");
        pf_result_block_t block{};
        while (pf_result_next_rows(file_.get(), "trials", &block)) {
            blocks_.push_back({block, block.rows});
            rows_ += block.rows;
        }
        if (blocks_.empty())
            file_damaged(input_.name(), "it has no rows");
    }

    const InputFile& input() const noexcept { return input_; }
    std::uint64_t rows() const noexcept { return rows_; }
    const std::vector<Block>& blocks() const noexcept { return blocks_; }

    // A block as it stands in the file.
    std::string_view bytes(const Block& block) const {
        return input_.bytes().substr(static_cast<std::size_t>(block.place.at),
                                     static_cast<std::size_t>(block.place.length));
    }

    void read(const Block& block, RowBlock& out) const {
        out.clear();
        for (std::size_t column = 0; column < columns_.size(); ++column)
            read_column(block, column, out);
    }

    // Trial ids stand in the first column.
    std::vector<std::uint64_t> ids(const Block& block) const {
        std::vector<std::uint64_t> ids(static_cast<std::size_t>(block.rows));
        require(pf_result_read_u64(file_.get(), &block.place, &columns_.front(), ids.data()));
        return ids;
    }

private:
    void require(int read) const {
        if (!read)
            file_damaged(input_.name(), "a column can't be read");
    }

    void read_column(const Block& block, std::size_t column, RowBlock& out) const {
        const auto rows = static_cast<std::size_t>(block.rows);
        const auto* file = file_.get();
        const auto* place = &block.place;
        const auto* from = &columns_[column];
        std::vector<std::uint64_t> cells(rows);
        switch (table_.type(column)) {
        case ColumnType::kInteger: {
            std::vector<std::int64_t> values(rows);
            require(pf_result_read_i64(file, place, from, values.data()));
            for (std::size_t row = 0; row < rows; ++row)
                cells[row] = static_cast<std::uint64_t>(values[row]);
            break;
        }
        case ColumnType::kUnsigned:
        case ColumnType::kBoolean:
            require(pf_result_read_u64(file, place, from, cells.data()));
            break;
        case ColumnType::kReal: {
            std::vector<double> values(rows);
            require(pf_result_read_f64(file, place, from, values.data()));
            for (std::size_t row = 0; row < rows; ++row)
                cells[row] = bits_of(values[row]);
            break;
        }
        case ColumnType::kText: {
            std::vector<pf_result_text_t> texts(rows + 1);
            std::vector<std::uint32_t> numbers(rows);
            require(pf_result_read_text(file, place, from, texts.data(), numbers.data()));
            std::uint32_t most = 0;
            for (std::size_t row = 0; row < rows; ++row) {
                cells[row] = numbers[row];
                most = std::max(most, numbers[row]);
            }
            std::vector<std::string> list;
            for (std::uint32_t number = 1; number <= most; ++number)
                list.emplace_back(texts[number].data, texts[number].size);
            out.set(column, std::move(cells), std::move(list));
            return;
        }
        }
        out.set(column, std::move(cells));
    }

    InputFile input_;
    const RowTable& table_;
    std::unique_ptr<pf_result_file_t> file_;
    std::vector<pf_result_column_t> columns_;
    std::vector<Block> blocks_;
    std::uint64_t rows_ = 0;
};

// Goes over the rows of several files, one block after the other.
class RowCursor final {
public:
    RowCursor(std::vector<const RowFile*> files, const RowTable& table)
        : files_(std::move(files)), block_(table) {}

    // Makes sure that a row is there. Gives false behind the last one.
    bool more() {
        while (at_ == rows_) {
            if (file_ == files_.size())
                return false;
            const auto& blocks = files_[file_]->blocks();
            if (next_ == blocks.size()) {
                ++file_;
                next_ = 0;
                continue;
            }
            files_[file_]->read(blocks[next_++], block_);
            at_ = 0;
            rows_ = block_.rows();
        }
        return true;
    }

    const RowBlock& block() const noexcept { return block_; }
    std::size_t at() const noexcept { return at_; }
    std::size_t left() const noexcept { return rows_ - at_; }
    void skip(std::size_t rows) noexcept { at_ += rows; }

private:
    std::vector<const RowFile*> files_;
    RowBlock block_;
    std::size_t file_ = 0;
    std::size_t next_ = 0;
    std::size_t at_ = 0;
    std::size_t rows_ = 0;
};

// Whether two lists of files hold the same rows, however they are cut into blocks.
inline bool same_rows(RowCursor left, RowCursor right) {
    for (;;) {
        const bool there = left.more();
        if (there != right.more())
            return false;
        if (!there)
            return true;
        const auto rows = std::min(left.left(), right.left());
        const auto& table = left.block().table();
        for (std::size_t column = 0; column < table.columns(); ++column) {
            if (table.type(column) != ColumnType::kText) {
                const auto* first = left.block().cells(column).data() + left.at();
                if (!std::equal(first, first + rows,
                                right.block().cells(column).data() + right.at()))
                    return false;
                continue;
            }
            for (std::size_t row = 0; row < rows; ++row)
                if (left.block().text(column, left.at() + row) !=
                    right.block().text(column, right.at() + row))
                    return false;
        }
        left.skip(rows);
        right.skip(rows);
    }
}

// Rows that wait for a file take no more memory than this. Then they are written.
inline constexpr std::uint64_t kMostWaitingBytes = std::uint64_t{64} << 20;

// Rows that are finished and wait for the next commit. Full blocks are packed at once, so that
// they take little memory.
class RowBuffer final {
public:
    struct Packed {
        std::string bytes;
        std::uint64_t rows = 0;
    };

    explicit RowBuffer(const RowTable& table) : open_(table) {}

    // Where the cells of the next row go. `end_row` closes it.
    RowBlock& row() noexcept { return open_; }
    void end_row() {
        const auto id = open_.bits(0, open_.rows() - 1);
        if (rows_ == 0)
            first_id_ = id;
        else if (id <= last_id_)
            throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                                  "the rows of a study have to stand in order");
        last_id_ = id;
        ++rows_;
        if (open_.full())
            pack();
    }

    std::uint64_t rows() const noexcept { return rows_; }
    std::uint64_t first_id() const noexcept { return first_id_; }
    std::uint64_t last_id() const noexcept { return last_id_; }
    // What the packed blocks take. The rows of the open one aren't counted.
    std::uint64_t bytes() const noexcept { return bytes_; }

    // Everything, packed. The buffer is empty afterwards.
    std::vector<Packed> take() {
        if (open_.rows() != 0)
            pack();
        rows_ = 0;
        bytes_ = 0;
        return std::exchange(packed_, {});
    }

private:
    void pack() {
        Packed block{open_.encode(), open_.rows()};
        bytes_ += block.bytes.size();
        packed_.push_back(std::move(block));
        open_.clear();
    }

    RowBlock open_;
    std::vector<Packed> packed_;
    std::uint64_t rows_ = 0;
    std::uint64_t bytes_ = 0;
    std::uint64_t first_id_ = 0;
    std::uint64_t last_id_ = 0;
};

}  // namespace pineforge::hpo::study
