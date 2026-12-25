#pragma once

#include <pineforge/hpo/error.hpp>

#include "sha256.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pineforge::hpo::detail {

// An open file that closes itself.
class OpenFile final {
public:
    explicit OpenFile(int descriptor) noexcept : descriptor_(descriptor) {}
    OpenFile(OpenFile&& other) noexcept : descriptor_(std::exchange(other.descriptor_, -1)) {}
    OpenFile(const OpenFile&) = delete;
    OpenFile& operator=(const OpenFile&) = delete;
    ~OpenFile() { close(); }

    int get() const noexcept { return descriptor_; }
    void close() noexcept {
        const auto descriptor = std::exchange(descriptor_, -1);
        if (descriptor >= 0)
            ::close(descriptor);
    }

    // Every byte at its place, or false.
    bool write(const char* data, std::size_t size, std::uint64_t offset) const noexcept {
        return each_part(size, offset, [&](std::size_t done, std::size_t part, off_t place) {
            return ::pwrite(descriptor_, data + done, part, place);
        });
    }
    bool read(char* data, std::size_t size, std::uint64_t offset) const noexcept {
        return each_part(size, offset, [&](std::size_t done, std::size_t part, off_t place) {
            return ::pread(descriptor_, data + done, part, place);
        });
    }

private:
    template <typename Move>
    static bool each_part(std::size_t size, std::uint64_t offset, Move move) noexcept {
        for (std::size_t done = 0; done != size;) {
            const auto count = move(done, std::min<std::size_t>(size - done, 16384),
                                    static_cast<off_t>(offset + done));
            if (count > 0)
                done += static_cast<std::size_t>(count);
            else if (count == 0 || errno != EINTR)
                return false;
        }
        return true;
    }

    int descriptor_;
};

// A work file could not do its part. That says nothing about the input whose text it was to keep.
class WorkFileError final : public TypedHpoError<> {
public:
    explicit WorkFileError(const std::string& message)
        : TypedHpoError<>("hpo_output_io_failed", {}, message) {}
    // Of a call that has failed: its errno, what it was to do, and where.
    WorkFileError(int reason, const std::string& what, const std::filesystem::path& directory)
        : WorkFileError(what + " in " + directory.string() + ": " +
                        std::generic_category().message(reason)) {}
};

// Where a run puts what it must not keep in memory: beside its result, in TMPDIR, or in /tmp.
inline std::filesystem::path work_directory(const std::filesystem::path& output) {
    if (!output.empty()) {
        auto directory = output.parent_path();
        if (directory.empty())
            directory = ".";
        struct stat status {};
        if (::stat(directory.c_str(), &status) == 0 && S_ISDIR(status.st_mode) &&
            ::access(directory.c_str(), W_OK) == 0)
            return directory;
    }
    const auto* temporary_directory = std::getenv("TMPDIR");
    // A non-empty TMPDIR is an explicit choice. Refuse a missing/unwritable directory
    // instead of hiding that misconfiguration by retrying elsewhere.
    return temporary_directory && *temporary_directory ? temporary_directory : "/tmp";
}

// A file without a name, which is gone when the process ends, however that happens. `pattern` is
// its name until then (see mkstemp), `purpose` names it in a message.
inline OpenFile open_work_file(const std::filesystem::path& directory, const char* pattern,
                               const std::string& purpose) {
    auto name = (directory / pattern).string();
    OpenFile file(::mkstemp(name.data()));
    if (file.get() < 0)
        throw WorkFileError{errno, "cannot create " + purpose, directory};
    if (::unlink(name.c_str()) != 0)
        throw WorkFileError{errno, "cannot unlink " + purpose, directory};
    return file;
}

// Gives back the pages of a mapped file.
struct UnmapBytes {
    std::size_t size = 0;
    void operator()(const char* bytes) const noexcept { ::munmap(const_cast<char*>(bytes), size); }
};

// The bytes of an input file, read once and kept until the search has ended: what happens to the
// file after that changes nothing. A long one waits in a work file that is mapped, not in memory;
// where there is no room for one, it stays in memory up to another bound.
class KeptBytes final {
public:
    static constexpr std::uint64_t kMemoryBytes = 32 * 1024 * 1024;
    static constexpr std::uint64_t kMemoryWithoutFile = 256 * 1024 * 1024;
    static constexpr std::size_t kPassedBytes = 4 * 1024 * 1024;

    // `read` fills a buffer and says with how much, 0 at the end; `expected` is the file's size,
    // which can grow meanwhile. `output`, `pattern` and `purpose` are those of the work file.
    template <typename Read>
    KeptBytes(Read read, std::uint64_t expected, const std::filesystem::path& output,
              const char* pattern, const std::string& purpose) {
        const auto directory = work_directory(output);
        std::optional<OpenFile> file;
        std::optional<WorkFileError> failure;
        std::vector<char> buffer(64 * 1024);
        std::size_t size = 0;
        Sha256 digest;
        const auto write = [&](std::string_view bytes, std::uint64_t place) {
            if (!file->write(bytes.data(), bytes.size(), place))
                throw WorkFileError{errno, "cannot write " + purpose, directory};
        };
        // From here on the text stays in memory, with what the file holds of it.
        const auto go_on_in_memory = [&](const WorkFileError& error) {
            const auto most = std::max<std::uint64_t>(expected, size);
            if (most > kMemoryWithoutFile)
                throw error;
            failure.emplace(error);
            memory_.reserve(static_cast<std::size_t>(most));
            if (memory_.size() != size) {
                memory_.resize(size);
                if (!file->read(memory_.data(), size, 0))
                    throw error;
            }
            file.reset();
        };
        if (expected <= kMemoryBytes)
            memory_.reserve(static_cast<std::size_t>(expected));
        while (const std::size_t count = read(buffer.data(), buffer.size())) {
            const std::string_view part(buffer.data(), count);
            digest.update(part.data(), part.size());
            if (!failure && std::max<std::uint64_t>(expected, size + count) > kMemoryBytes) {
                try {
                    if (!file) {
                        file.emplace(open_work_file(directory, pattern, purpose));
                        write(memory_, 0);
                        std::string().swap(memory_);
                    }
                    write(part, size);
                } catch (const WorkFileError& error) {
                    go_on_in_memory(error);
                }
            }
            if (!file) {
                if (failure && size + count > kMemoryWithoutFile)
                    throw *failure;
                memory_.append(part);
            }
            size += count;
        }
        sha256_ = digest.hex_digest();
        if (file) {
            auto* const bytes = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file->get(), 0);
            if (bytes == MAP_FAILED)
                go_on_in_memory(WorkFileError{errno, "cannot map " + purpose, directory});
            else
                mapping_ = {static_cast<const char*>(bytes), UnmapBytes{size}};
        }
    }
    KeptBytes(KeptBytes&& other) noexcept
        : memory_(std::move(other.memory_)), mapping_(std::move(other.mapping_)),
          sha256_(std::move(other.sha256_)) {}

    std::string_view view() const noexcept {
        return mapping_ ? std::string_view(mapping_.get(), mapping_.get_deleter().size)
                        : std::string_view(memory_);
    }
    const std::string& sha256() const noexcept { return sha256_; }

    // A reader says how much it has gone through. After every 4 MiB the pages of a long text leave
    // the process; they come back from the work file when somebody reads them again.
    void passed(std::size_t bytes) const noexcept {
        if (!mapping_ || (passed_ += bytes) < kPassedBytes)
            return;
        passed_ = 0;
        ::madvise(const_cast<char*>(mapping_.get()), mapping_.get_deleter().size, MADV_DONTNEED);
    }

private:
    std::string memory_;
    std::unique_ptr<const char, UnmapBytes> mapping_;
    std::string sha256_;
    mutable std::atomic<std::size_t> passed_{0};
};

}  // namespace pineforge::hpo::detail
