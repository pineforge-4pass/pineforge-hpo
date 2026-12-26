#pragma once

// Points of a search space as files of a study's folder: one bit for each point of a small space,
// sorted numbers for a larger one. docs/study-folder.md describes both formats.

#include <pineforge/hpo/error.hpp>

#include "sha256.hpp"
#include "study_rows.hpp"

#include <algorithm>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pineforge::hpo::study {

// A space with at most so many points is kept as bits: 12.5 MB at most.
inline constexpr std::uint64_t kMostPointsAsBits = 100'000'000;

// ---- bits ----

// One bit for each point of a space. Point n is bit n % 8 of byte n / 8, the lowest bit first.
class PointBits final {
public:
    explicit PointBits(std::uint64_t space)
        : space_(space), bytes_(static_cast<std::size_t>((space + 7) / 8), '\0') {}

    bool contains(std::uint64_t point) const {
        return (static_cast<unsigned char>(bytes_[place(point)]) >> (point % 8) & 1) != 0;
    }

    // False if the point was there already.
    bool insert(std::uint64_t point) {
        if (contains(point))
            return false;
        auto& byte = bytes_[place(point)];
        byte = static_cast<char>(static_cast<unsigned char>(byte) | 1U << (point % 8));
        ++size_;
        return true;
    }

    // Adds what a file holds. `name` is only for a refusal.
    void add(std::string_view bytes, const std::string& name) {
        if (bytes.size() != bytes_.size())
            file_damaged(name, "it holds the points of another search space");
        size_ = 0;
        for (std::size_t at = 0; at < bytes_.size(); at += 8) {
            const auto many = std::min<std::size_t>(8, bytes_.size() - at);
            std::uint64_t mine = 0;
            std::uint64_t other = 0;
            std::memcpy(&mine, bytes_.data() + at, many);
            std::memcpy(&other, bytes.data() + at, many);
            mine |= other;
            std::memcpy(bytes_.data() + at, &mine, many);
            size_ += std::bitset<64>(mine).count();
        }
        if (space_ % 8 != 0 && static_cast<unsigned char>(bytes_.back()) >> (space_ % 8) != 0)
            file_damaged(name, "it holds a point that the search space doesn't have");
    }

    std::uint64_t size() const noexcept { return size_; }
    const std::string& bytes() const noexcept { return bytes_; }

private:
    std::size_t place(std::uint64_t point) const {
        if (point >= space_)
            throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                                  "a point lies outside of its search space");
        return static_cast<std::size_t>(point / 8);
    }

    std::uint64_t space_;
    std::string bytes_;
    std::uint64_t size_ = 0;
};

// ---- sorted numbers ----

// A run is a file of 64-bit numbers, little-endian. First the points, in ascending order. Then
// for every 512 of them a pair: the first one, and the sum of the 512. Then for every 256 pairs a
// pair of the same kind. At last three numbers: the mark, how many points there are, and the sum
// of everything behind the first pairs. A sum is the first eight bytes of the SHA-256, read as one
// number with the highest byte first.
//
// So a run can be opened and asked without reading it: only the last part is read at once, and
// each piece is checked when a question leads there for the first time.
inline constexpr std::uint64_t kPointsPerBlock = 512;
inline constexpr std::uint64_t kBlocksPerPage = 256;
inline constexpr char kRunMark[] = "PFHPTS1\n";
// Around each piece that is asked for the system reads some more of the file. That soon has a small
// run in memory as a whole. In a run of at least this size it would be mostly in vain.
inline constexpr std::size_t kLargeRun = std::size_t{16} << 20;

inline std::uint64_t short_sum(std::string_view bytes) {
    return std::stoull(detail::sha256(bytes).substr(0, 16), nullptr, 16);
}

// How many pieces of a certain length so many things fill, the last one perhaps not wholly.
inline std::uint64_t pieces(std::uint64_t things, std::uint64_t length) {
    return things / length + (things % length != 0 ? 1 : 0);
}

inline std::uint64_t run_bytes(std::uint64_t points) {
    const auto blocks = pieces(points, kPointsPerBlock);
    return 8 * (points + 2 * blocks + 2 * pieces(blocks, kBlocksPerPage) + 3);
}

class PointWriter final {
public:
    explicit PointWriter(OutputFile& out) : out_(out) {}

    // The points have to come in ascending order, each once.
    void add(std::uint64_t point) {
        if (size_ != 0 && point <= last_)
            throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                                  "the points of a run have to stand in order");
        encoding::put(ready_, point, 8);
        last_ = point;
        ++size_;
        if (ready_.size() - block_ == 8 * kPointsPerBlock)
            close_block();
    }

    void finish() {
        if (ready_.size() != block_)
            close_block();
        const std::string_view pairs(pairs_);
        std::string end;
        for (std::size_t at = 0; at < pairs.size(); at += 16 * kBlocksPerPage) {
            const auto page = pairs.substr(at, 16 * kBlocksPerPage);
            end += page.substr(0, 8);
            encoding::put(end, short_sum(page), 8);
        }
        end += kRunMark;
        encoding::put(end, size_, 8);
        encoding::put(end, short_sum(end), 8);
        out_.write(ready_ + pairs_ + end);
        ready_.clear();
        block_ = 0;
    }

    std::uint64_t size() const noexcept { return size_; }

private:
    void close_block() {
        const auto block = std::string_view(ready_).substr(block_);
        pairs_ += block.substr(0, 8);
        encoding::put(pairs_, short_sum(block), 8);
        block_ = ready_.size();
        if (ready_.size() < (std::size_t{1} << 20))
            return;
        out_.write(ready_);
        ready_.clear();
        block_ = 0;
    }

    OutputFile& out_;
    std::string ready_;      // points that aren't written yet
    std::size_t block_ = 0;  // where the open block begins in them
    std::string pairs_;
    std::uint64_t size_ = 0;
    std::uint64_t last_ = 0;
};

// A run that is mapped. Asking marks what is checked, so only one thread may ask.
class PointRun final {
public:
    // `points` is the number that study.json names. A refusal calls the file `name`, which can
    // still have a temporary one. With `asked` questions will lead here and there into the run;
    // otherwise it is read from end to end.
    PointRun(const std::filesystem::path& path, std::uint64_t points, std::string name,
             bool asked = false)
        : input_(path), name_(std::move(name)), size_(points),
          blocks_(pieces(points, kPointsPerBlock)), pages_(pieces(blocks_, kBlocksPerPage)),
          right_blocks_(blocks_), right_pages_(pages_) {
        const auto bytes = input_.bytes();
        if (bytes.size() != run_bytes(points))
            file_damaged(name_, "its size doesn't fit its number of points");
        if (asked && bytes.size() >= kLargeRun)
            input_.expect_jumps();
        fetch(page_pairs(), 2 * pages_ + 3);
        const auto end = bytes.size() - 24;
        if (bytes.substr(end, 8) != kRunMark || word(end / 8 + 1) != points ||
            word(end / 8 + 2) != short_sum(bytes.substr(8 * page_pairs(), 16 * pages_ + 16)))
            file_damaged(name_, "its end is wrong");
    }

    std::uint64_t size() const noexcept { return size_; }

    // The point at a place in the ascending order.
    std::uint64_t at(std::uint64_t place) const {
        check_block(place / kPointsPerBlock);
        return word(place);
    }

    bool contains(std::uint64_t point) const {
        const auto block = block_of(point);
        if (!block)
            return false;
        check_block(*block);
        const auto begin = *block * kPointsPerBlock;
        const auto found = up_to(begin, std::min(kPointsPerBlock, size_ - begin), 1, point);
        return found != 0 && word(begin + found - 1) == point;
    }

    // A question reads a page, which is 256 pairs, and then a block of points. These two have the
    // system bring the one and the other without waiting, so many questions can wait together.
    void fetch_page(std::uint64_t point) const {
        const auto page = page_of(point);
        if (!page || right_pages_[static_cast<std::size_t>(*page)])
            return;
        const auto first = *page * kBlocksPerPage;
        fetch(size_ + 2 * first, 2 * std::min(kBlocksPerPage, blocks_ - first));
    }

    void fetch_block(std::uint64_t point) const {
        const auto block = block_of(point);
        if (!block || right_blocks_[static_cast<std::size_t>(*block)])
            return;
        const auto first = *block * kPointsPerBlock;
        fetch(first, std::min(kPointsPerBlock, size_ - first));
    }

    // Reads the whole file.
    void check(std::uint64_t bytes, const std::string& sha256) const {
        input_.require(bytes, sha256);
        for (std::uint64_t place = 1; place < size_; ++place)
            if (word(place - 1) >= word(place))
                file_damaged(name_, "its points don't stand in order");
    }

private:
    // Where the pairs of the second kind begin, counted in numbers.
    std::uint64_t page_pairs() const noexcept { return size_ + 2 * blocks_; }

    std::uint64_t word(std::uint64_t place) const {
        const auto bytes = input_.bytes().substr(static_cast<std::size_t>(8 * place), 8);
        std::uint64_t value = 0;
        for (std::size_t byte = 8; byte-- > 0;)
            value = value << 8 | static_cast<unsigned char>(bytes[byte]);
        return value;
    }

    // How many of `many` ascending numbers, one every `step` places from `first` on, are at most
    // as large as `point`.
    std::uint64_t up_to(std::uint64_t first, std::uint64_t many, std::uint64_t step,
                        std::uint64_t point) const {
        std::uint64_t low = 0;
        auto high = many;
        while (low < high) {
            const auto middle = low + (high - low) / 2;
            if (word(first + middle * step) <= point)
                low = middle + 1;
            else
                high = middle;
        }
        return low;
    }

    // The only page and the only block in which a point can stand. Nothing if it is smaller than
    // all points of the run.
    std::optional<std::uint64_t> page_of(std::uint64_t point) const {
        const auto pages = up_to(page_pairs(), pages_, 2, point);
        if (pages == 0)
            return std::nullopt;
        return pages - 1;
    }

    std::optional<std::uint64_t> block_of(std::uint64_t point) const {
        const auto page = page_of(point);
        if (!page)
            return std::nullopt;
        check_page(*page);
        const auto first = *page * kBlocksPerPage;
        const auto blocks =
            up_to(size_ + 2 * first, std::min(kBlocksPerPage, blocks_ - first), 2, point);
        if (blocks == 0)
            file_damaged(name_, "its lists don't fit each other");
        return first + blocks - 1;
    }

    void fetch(std::uint64_t first, std::uint64_t words) const {
        input_.fetch(static_cast<std::size_t>(8 * first), static_cast<std::size_t>(8 * words));
    }

    void check_piece(std::uint64_t first, std::uint64_t words, std::uint64_t pair) const {
        const auto piece = input_.bytes().substr(static_cast<std::size_t>(8 * first),
                                                 static_cast<std::size_t>(8 * words));
        if (word(pair) != word(first) || word(pair + 1) != short_sum(piece))
            file_damaged(name_, "the sum of a piece is wrong");
    }

    void check_page(std::uint64_t page) const {
        if (right_pages_[static_cast<std::size_t>(page)])
            return;
        const auto first = page * kBlocksPerPage;
        check_piece(size_ + 2 * first, 2 * std::min(kBlocksPerPage, blocks_ - first),
                    page_pairs() + 2 * page);
        right_pages_[static_cast<std::size_t>(page)] = true;
    }

    void check_block(std::uint64_t block) const {
        if (right_blocks_[static_cast<std::size_t>(block)])
            return;
        check_page(block / kBlocksPerPage);
        const auto first = block * kPointsPerBlock;
        check_piece(first, std::min(kPointsPerBlock, size_ - first), size_ + 2 * block);
        right_blocks_[static_cast<std::size_t>(block)] = true;
    }

    InputFile input_;
    std::string name_;
    std::uint64_t size_;
    std::uint64_t blocks_;
    std::uint64_t pages_;
    mutable std::vector<bool> right_blocks_;
    mutable std::vector<bool> right_pages_;
};

// The points of several runs, in ascending order.
class PointMerge final {
public:
    explicit PointMerge(const std::vector<const PointRun*>& runs) {
        for (const auto* run : runs)
            if (run->size() != 0)
                next_.push({run->at(0), 0, run});
    }

    std::optional<std::uint64_t> next() {
        if (next_.empty())
            return std::nullopt;
        auto first = next_.top();
        next_.pop();
        const auto point = first.point;
        if (++first.place < first.run->size()) {
            first.point = first.run->at(first.place);
            next_.push(first);
        }
        return point;
    }

private:
    struct Place {
        std::uint64_t point;
        std::uint64_t place;
        const PointRun* run;

        bool operator<(const Place& other) const noexcept { return point > other.point; }
    };

    std::priority_queue<Place> next_;  // the smallest point is on top
};

}  // namespace pineforge::hpo::study
