#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ostream>
#include <string>

namespace pineforge::hpo::cli {

// Writes a file anew under another name, brings it onto the disk and renames it, so a reader and a
// break find the old file or the new one, never half of one.
void replace_file(const std::filesystem::path& file,
                  const std::function<void(std::ostream&)>& write);

// The SHA-256 of a file's bytes.
std::string file_sha256(const std::filesystem::path& file);

// Makes a folder; one that stands already stays as it is. Says whether it was made.
bool make_folder(const std::filesystem::path& folder);
// Takes a window's folder away. Refuses when it holds a file that no window writes.
void remove_window(const std::filesystem::path& folder);
// Copies a file into another folder under its own name; without the file nothing happens.
void copy_into(const std::filesystem::path& file, const std::filesystem::path& folder);

// The folder that a walk-forward writes into, held by one command at a time.
class WalkFolder {
public:
    // Makes the folder when it is missing. Refuses one that holds other files.
    explicit WalkFolder(const std::filesystem::path& path);
    // Takes a folder away again that it has made and nobody has written into.
    ~WalkFolder();
    WalkFolder(const WalkFolder&) = delete;
    WalkFolder& operator=(const WalkFolder&) = delete;

    const std::filesystem::path& path() const noexcept { return path_; }
    // walk-forward.json, which stands from the first moment of a walk-forward on.
    std::filesystem::path document() const { return path_ / "walk-forward.json"; }
    // The open file that holds the folder for this command.
    int lock() const noexcept { return descriptor_; }

private:
    std::filesystem::path path_;
    bool made_ = false;
    int descriptor_ = -1;
};

// A folder that only this user can enter; it goes with the object.
class PrivateFolder {
public:
    explicit PrivateFolder(const std::filesystem::path& parent);
    ~PrivateFolder() { remove(); }
    PrivateFolder(const PrivateFolder&) = delete;
    PrivateFolder& operator=(const PrivateFolder&) = delete;

    const std::filesystem::path& path() const noexcept { return path_; }
    void remove() const noexcept;

private:
    std::filesystem::path path_;
};

// Removes what a killed command left behind of its private folders.
void remove_private_folders(const std::filesystem::path& parent);

// A file with one JSON object per line that only grows. The rows that count are read first; the
// ones behind them, left over from a window that was not finished, are cut away.
class RowFile {
public:
    explicit RowFile(const std::filesystem::path& file);
    ~RowFile();
    RowFile(const RowFile&) = delete;
    RowFile& operator=(const RowFile&) = delete;

    // Hands over the next `count` rows. Throws when the file has fewer.
    void read(std::size_t count, const std::function<void(const std::string&)>& row);
    // Ends the reading; new rows follow the last one that was read.
    void cut();
    void add(const std::string& row);
    // Brings the rows onto the disk.
    void sync();

private:
    void flush();
    [[noreturn]] void failure(const std::string& what) const;

    std::filesystem::path file_;
    int descriptor_ = -1;
    std::ifstream reader_;
    std::uint64_t read_bytes_ = 0;
    std::string unwritten_;
};

}  // namespace pineforge::hpo::cli
