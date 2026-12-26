#include "walk_folder.hpp"

#include <pineforge/hpo/error.hpp>

#include "../core/sha256.hpp"
#include "folder_lock.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace pineforge::hpo::cli {
namespace {

// By this name the next command finds what a killed one has left, and takes it away. So it has to be
// one that nobody else gives to a file in the folder.
constexpr const char* kPrivatePrefix = ".pineforge-walk-forward-planner-";

[[noreturn]] void io_failure(const std::string& what, int error) {
    throw TypedHpoError<std::runtime_error>(
        "hpo_output_io_failed", {},
        "cannot " + what + (error != 0 ? std::string(": ") + std::strerror(error) : ""));
}

// Brings a folder's list of files onto the disk. Not every file system can, so no answer counts.
void sync_folder(const std::filesystem::path& folder) {
    const int descriptor = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (descriptor < 0)
        return;
    ::fsync(descriptor);
    ::close(descriptor);
}

// The first name in a folder that is neither hidden nor one of `own`; empty without one.
std::string visible_entry(const std::filesystem::path& folder,
                          std::initializer_list<std::string_view> own = {}) {
    std::error_code error;
    std::filesystem::directory_iterator entries(folder, error);
    for (; !error && entries != std::filesystem::directory_iterator(); entries.increment(error)) {
        const std::string name = entries->path().filename().string();
        if (name.front() != '.' && std::find(own.begin(), own.end(), name) == own.end())
            return name;
    }
    if (error)
        io_failure("list the folder " + folder.string(), error.value());
    return "";
}

}  // namespace

void replace_file(const std::filesystem::path& file,
                  const std::function<void(std::ostream&)>& write) {
    const auto temporary = file.parent_path() / ("." + file.filename().string() + ".new");
    errno = 0;
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (out)
        write(out);
    out.close();
    if (!out)
        io_failure("write " + file.string(), errno);
    const int descriptor = ::open(temporary.c_str(), O_RDONLY | O_CLOEXEC);
    const bool on_disk = descriptor >= 0 && ::fsync(descriptor) == 0;
    const int error = errno;
    if (descriptor >= 0)
        ::close(descriptor);
    if (!on_disk)
        io_failure("write " + file.string(), error);
    if (::rename(temporary.c_str(), file.c_str()) != 0)
        io_failure("replace " + file.string(), errno);
    sync_folder(file.parent_path());
}

std::string file_sha256(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    detail::Sha256 digest;
    std::array<char, 65536> buffer{};
    while (input.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) ||
           input.gcount() != 0)
        digest.update(buffer.data(), static_cast<std::size_t>(input.gcount()));
    if (!input.eof())
        throw TypedHpoError<std::runtime_error>("hpo_input_file_invalid", {},
                                                "cannot read " + file.string());
    return digest.hex_digest();
}

bool make_folder(const std::filesystem::path& folder) {
    if (::mkdir(folder.c_str(), 0777) == 0)
        return true;
    if (errno != EEXIST)
        io_failure("make the folder " + folder.string(), errno);
    return false;
}

void remove_window(const std::filesystem::path& folder) {
    if (!std::filesystem::exists(folder))
        return;
    const std::string other = visible_entry(folder, {"study.json", "trials.jsonl", "test.json"});
    if (!other.empty())
        throw TypedHpoError<std::invalid_argument>(
            "hpo_cli_usage", {},
            folder.string() + " holds `" + other +
                "`, which is no file of a walk-forward; move it away");
    std::error_code error;
    std::filesystem::remove_all(folder, error);
    if (error)
        io_failure("remove the folder " + folder.string(), error.value());
}

void copy_into(const std::filesystem::path& file, const std::filesystem::path& folder) {
    std::error_code error;
    std::filesystem::copy_file(file, folder / file.filename(), error);
    if (error && error != std::errc::no_such_file_or_directory)
        io_failure("copy " + file.string(), error.value());
}

namespace {

// Whether this open folder is still the one with that name.
bool still_named(int descriptor, const std::filesystem::path& folder) {
    struct stat open {};
    struct stat named {};
    return ::fstat(descriptor, &open) == 0 && ::stat(folder.c_str(), &named) == 0 &&
           open.st_dev == named.st_dev && open.st_ino == named.st_ino;
}

}  // namespace

WalkFolder::WalkFolder(const std::filesystem::path& path)
    : path_(std::filesystem::absolute(path).lexically_normal()), made_(make_folder(path_)) {
    descriptor_ = ::open(path_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (descriptor_ < 0)
        io_failure("open the folder " + path_.string(), errno);
    std::string refusal;
    // Where a file system has no locks, two commands in one folder go unnoticed. A command that had
    // the folder until now can have taken it away, and a third one can have made it anew.
    if (detail::lock_folder(descriptor_) == EWOULDBLOCK || !still_named(descriptor_, path_)) {
        refusal = "is in use by another walk-forward";
    } else if (!std::filesystem::exists(document())) {
        const std::string other = visible_entry(path_);
        if (!other.empty())
            refusal = "holds `" + other + "` and no walk-forward; give a new or an empty folder";
    }
    if (!refusal.empty()) {
        ::close(descriptor_);
        throw TypedHpoError<std::invalid_argument>(
            "hpo_cli_usage", {}, "--output-dir " + path.string() + " " + refusal);
    }
}

WalkFolder::~WalkFolder() {
    if (made_)
        ::rmdir(path_.c_str());  // does nothing to a folder with files
    ::close(descriptor_);
}

PrivateFolder::PrivateFolder(const std::filesystem::path& parent) {
    std::string name = (parent / (std::string(kPrivatePrefix) + "XXXXXX")).string();
    if (::mkdtemp(name.data()) == nullptr)
        io_failure("make a folder in " + parent.string(), errno);
    path_ = name;
}

void PrivateFolder::remove() const noexcept {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
}

void remove_private_folders(const std::filesystem::path& parent) {
    std::error_code error;
    std::filesystem::directory_iterator entries(parent, error);
    for (; !error && entries != std::filesystem::directory_iterator(); entries.increment(error)) {
        std::error_code ignored;
        if (entries->path().filename().string().rfind(kPrivatePrefix, 0) == 0)
            std::filesystem::remove_all(entries->path(), ignored);
    }
}

RowFile::RowFile(const std::filesystem::path& file)
    : file_(file),
      descriptor_(::open(file.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0666)),
      reader_(file, std::ios::binary) {
    if (descriptor_ < 0)
        failure("open");
}

RowFile::~RowFile() { ::close(descriptor_); }

void RowFile::read(std::size_t count, const std::function<void(const std::string&)>& row) {
    std::string line;
    for (std::size_t index = 0; index < count; ++index) {
        // The last line of a broken file can lack its end.
        if (!std::getline(reader_, line) || reader_.eof())
            throw TypedHpoError<std::runtime_error>(
                "hpo_input_file_invalid", {},
                file_.string() + " has fewer rows than its finished windows wrote; "
                "the walk-forward has to start again in another folder");
        read_bytes_ += line.size() + 1;
        row(line);
    }
}

void RowFile::cut() {
    reader_.close();
    const auto end = static_cast<off_t>(read_bytes_);
    if (::ftruncate(descriptor_, end) != 0 || ::lseek(descriptor_, end, SEEK_SET) != end)
        failure("cut");
}

void RowFile::add(const std::string& row) {
    unwritten_ += row;
    unwritten_ += '\n';
    if (unwritten_.size() >= std::size_t{1} << 20)
        flush();
}

void RowFile::sync() {
    flush();
    if (::fsync(descriptor_) != 0)
        failure("write");
}

void RowFile::flush() {
    const char* bytes = unwritten_.data();
    std::size_t left = unwritten_.size();
    while (left != 0) {
        const auto count = ::write(descriptor_, bytes, left);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            failure("write");
        bytes += count;
        left -= static_cast<std::size_t>(count);
    }
    unwritten_.clear();
}

void RowFile::failure(const std::string& what) const {
    io_failure(what + " " + file_.string(), errno);
}

}  // namespace pineforge::hpo::cli
