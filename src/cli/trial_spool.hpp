#pragma once

#include "work_file.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>

namespace pineforge::hpo::detail {

// Completion appends hold RunState's mutex. The ordered stream never owns this spool. After
// workers drain (or the watchdog freezes completion), seal() validates both anonymous files
// before publication; copying uses only a fixed-size buffer.
class TrialSpool final {
public:
    TrialSpool(const std::filesystem::path& output, std::uint64_t first_trial_id)
        : directory_(work_directory(output)),
          data_(open_work_file(directory_, ".pineforge-hpo-trials-data-XXXXXX",
                               "terminal trial spool")),
          index_(open_work_file(directory_, ".pineforge-hpo-trials-index-XXXXXX",
                                "terminal trial spool")),
          first_trial_id_(first_trial_id) {}

    void append(std::uint64_t trial_id, const std::string& line) {
        if (failed_ || sealed_ || line.size() < 2 || line.back() != '\n' ||
            line.size() > kMaxFileBytes - bytes_)
            fail("invalid terminal trial spool write");
        if (trial_id < first_trial_id_)
            fail("terminal trial spool ID is outside the index range");
        const auto rel = trial_id - first_trial_id_;
        if (rel >= kMaxSlots)
            fail("terminal trial spool ID is outside the index range");
        const auto slot_offset = rel * kSlotBytes;
        if (slot_offset < index_bytes_) {
            Slot previous{};
            read_exact(index_, reinterpret_cast<char*>(previous.data()), kSlotBytes, slot_offset);
            if (previous[0] != 0 || previous[1] != 0)
                fail("duplicate terminal trial spool ID");
        }
        write_exact(data_, line.data(), line.size(), bytes_);
        const Slot slot{bytes_, static_cast<std::uint64_t>(line.size())};
        write_exact(index_, reinterpret_cast<const char*>(slot.data()), kSlotBytes, slot_offset);
        max_rel_ = std::max(max_rel_, rel);
        index_bytes_ = std::max(index_bytes_, slot_offset + kSlotBytes);
        bytes_ += line.size();
        ++rows_;
    }

    void seal(std::uint64_t terminal_trials) {
        if (failed_)
            throw WorkFileError(first_failure_);
        if (rows_ != terminal_trials || data_.get() < 0 || index_.get() < 0)
            fail("terminal trial spool is incomplete");
        if (!sealed_) {
            check_size(data_.get(), bytes_);
            check_size(index_.get(), index_bytes_);
            copy_rows(nullptr);
            sealed_ = true;
        }
    }

    std::uint64_t array_bytes() const {
        const auto commas = rows_ == 0 ? 0 : rows_ - 1;
        if (commas > std::numeric_limits<std::uint64_t>::max() - bytes_ ||
            rows_ > (std::numeric_limits<std::uint64_t>::max() - bytes_ - commas) / 4)
            fail("terminal trial array is too large");
        // NDJSON already includes each LF; the array adds four spaces/row and N-1 commas.
        return bytes_ + rows_ * 4 + commas;
    }

    void copy_array(std::ostream& output) const {
        if (failed_ || !sealed_ || data_.get() < 0 || index_.get() < 0)
            fail("terminal trial spool is not sealed");
        copy_rows(&output);
    }

    void close() noexcept {
        // Both anonymous files have been fully read before publication. A close error here
        // cannot lose result bytes and must not turn a published result into another document.
        data_.close();
        index_.close();
    }

private:
    static constexpr std::uint64_t kSlotBytes = 16;
    static constexpr std::uint64_t kMaxFileBytes =
        static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
    static constexpr std::uint64_t kMaxSlots = kMaxFileBytes / kSlotBytes;
    static constexpr std::size_t kBufferBytes = 16384;
    using Slot = std::array<std::uint64_t, 2>;
    static_assert(sizeof(Slot) == kSlotBytes, "trial spool slots must be exactly 16 bytes");

    [[noreturn]] void fail(const char* message) const {
        if (!failed_) {
            failed_ = true;
            first_failure_ = message;
        }
        throw WorkFileError(first_failure_);
    }

    void check_size(int descriptor, std::uint64_t bytes) const {
        struct stat status {};
        if (::fstat(descriptor, &status) != 0 || status.st_size < 0 ||
            static_cast<std::uint64_t>(status.st_size) != bytes)
            fail("cannot finalize terminal trial spool size");
    }

    void write_exact(const OpenFile& file, const char* data, std::size_t size,
                     std::uint64_t offset) {
        if (!file.write(data, size, offset))
            fail("failed writing terminal trial spool");
    }

    void read_exact(const OpenFile& file, char* data, std::size_t size,
                    std::uint64_t offset) const {
        if (!file.read(data, size, offset))
            fail("failed reading terminal trial spool");
    }

    // A null destination is the seal-time read check, before any result header is written.
    void copy_rows(std::ostream* output) const {
        std::array<char, kBufferBytes> buffer{};
        std::uint64_t copied_bytes = 0;
        std::uint64_t copied_rows = 0;
        for (std::uint64_t rel = 0; rows_ != 0 && rel <= max_rel_; ++rel) {
            Slot slot{};
            read_exact(index_, reinterpret_cast<char*>(slot.data()), kSlotBytes, rel * kSlotBytes);
            if (slot[1] == 0) {
                if (slot[0] != 0)
                    fail("invalid empty terminal trial spool slot");
                continue;
            }
            if (slot[0] > bytes_ || slot[1] > bytes_ - slot[0] || slot[1] < 2 ||
                slot[1] > bytes_ - copied_bytes || copied_rows >= rows_)
                fail("invalid terminal trial spool row bounds");
            if (output)
                *output << "    ";
            auto offset = slot[0];
            auto remaining = slot[1];
            while (remaining != 0) {
                const auto count = static_cast<std::size_t>(
                    std::min<std::uint64_t>(remaining, buffer.size()));
                read_exact(data_, buffer.data(), count, offset);
                const bool last = remaining == count;
                if (last && buffer[count - 1] != '\n')
                    fail("terminal trial spool row is incomplete");
                if (output)
                    output->write(buffer.data(), count - (last ? 1 : 0));
                offset += count;
                remaining -= count;
            }
            copied_bytes += slot[1];
            ++copied_rows;
            // Destination failures belong to write_result_file/publish_result. Keep validating
            // the spool; the caller checks the destination stream after copying and flushing.
            if (output)
                *output << (copied_rows < rows_ ? ",\n" : "\n");
        }
        if (copied_rows != rows_ || copied_bytes != bytes_)
            fail("terminal trial spool changed or is incomplete");
    }

    const std::filesystem::path directory_;
    OpenFile data_;
    OpenFile index_;
    const std::uint64_t first_trial_id_;
    std::uint64_t max_rel_ = 0;
    std::uint64_t bytes_ = 0;
    std::uint64_t index_bytes_ = 0;
    std::uint64_t rows_ = 0;
    mutable bool failed_ = false;
    // Every fail() argument is a string literal; retaining the first needs no allocation.
    mutable const char* first_failure_ = nullptr;
    bool sealed_ = false;
};

// A result in the order in which it is written. Both lists of trials can be long: the study's own
// come from the spool, those of a parent one by one. The rest remains small for the ordinary
// batches/random path; full rolling replay logs retain their separate, existing storage contract.
struct ResultDocument {
    std::string before_trials;
    const TrialSpool* trials = nullptr;
    std::string before_parents;
    std::uint64_t parents = 0;
    std::function<std::string(std::uint64_t)> parent_row;
    std::string end;

    std::uint64_t size() const {
        auto total = before_trials.size() + (trials ? trials->array_bytes() : 0) +
                     before_parents.size() + end.size();
        for (std::uint64_t row = 0; row < parents; ++row)
            total += (row != 0) + parent_row(row).size();
        return total;
    }

    void write(std::ostream& output) const {
        output << before_trials;
        if (trials)
            trials->copy_array(output);
        output << before_parents;
        for (std::uint64_t row = 0; row < parents; ++row)
            output << (row ? "," : "") << parent_row(row);
        output << end;
    }
};

}  // namespace pineforge::hpo::detail
