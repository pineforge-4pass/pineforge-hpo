#pragma once

// The points that the trials of a study have tried: those that its sampler may not propose again
// and those that are only counted. Their files belong to the study's folder.

#include <pineforge/hpo/sampler.hpp>
#include <pineforge/hpo/search_space.hpp>

#include "continuation.hpp"
#include "study_folder.hpp"
#include "study_points.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pineforge::hpo::study {

// Gives each point of a search space a number: its place in a finite space, otherwise a sum of its
// values. Two points of a space without an end have the same sum about once in 2^64 pairs.
class PointNumbers final {
public:
    explicit PointNumbers(const SearchSpace& space)
        : PointNumbers(space, space.finite_cardinality()) {}
    // A space with more points than 64 bits can count is treated as one without an end.
    PointNumbers(const SearchSpace& space, std::optional<std::uint64_t> size)
        : space_(space), size_(size) {}

    std::uint64_t operator()(const Candidate& candidate) const {
        return size_ ? space_.candidate_ordinal(candidate)
                     : short_sum(detail::candidate_key(candidate));
    }

    // How many points the space has, or nothing if it has no end.
    const std::optional<std::uint64_t>& size() const noexcept { return size_; }

private:
    const SearchSpace& space_;
    std::optional<std::uint64_t> size_;
};

// The points of one range of trials, in files and ready to be asked for: one file of bits, or
// any number of runs. No point stands in two runs.
class PointSet final {
public:
    explicit PointSet(const std::optional<std::uint64_t>& space) {
        if (space && *space <= kMostPointsAsBits)
            space_ = space;
    }

    // Adds a file that study.json names.
    void open(const std::filesystem::path& folder, const FileEntry& entry) {
        if (entry.bits() != space_.has_value())
            file_damaged(entry.name, "it isn't of the kind that this search space has");
        if (space_) {
            bits_.emplace(*space_);
            read_bits(folder / entry.name, entry, *bits_);
            first_id_ = entry.first_id;
            return;
        }
        add_run(folder / entry.name, entry);
    }

    bool contains(std::uint64_t point) const {
        if (space_)
            return bits_ && bits_->contains(point);
        return std::any_of(runs_.begin(), runs_.end(),
                           [&](const auto& run) { return run->contains(point); });
    }

    // These points will be asked for next. What that reads comes from all runs at the same time.
    // So it takes no longer with many runs than with one.
    void expect(const std::vector<std::uint64_t>& points) const {
        for (const auto& run : runs_)
            for (const auto point : points)
                run->fetch_page(point);
        for (const auto& run : runs_)
            for (const auto point : points)
                run->fetch_block(point);
    }

    std::uint64_t size() const noexcept { return bits_ ? bits_->size() : in_runs_; }

    // How many different points this set and another one have together.
    std::uint64_t size_with(const PointSet& other) const {
        if (!bits_ || !other.bits_)
            return size() + other.size();
        auto both = *bits_;
        both.add(other.bits_->bytes(), "");
        return both.size();
    }

    // Adds the points of the trials from first_id to last_id, none of which it has. Runs are
    // written here, under a temporary name; for bits there is nothing to name yet.
    std::optional<FileEntry> add(const StudyWriter& writer, std::uint64_t first_id,
                                 std::uint64_t last_id, std::vector<std::uint64_t> points) {
        if (space_) {
            if (!bits_) {
                bits_.emplace(*space_);
                first_id_ = first_id;
            }
            for (const auto point : points)
                bits_->insert(point);
            new_last_id_ = last_id;
            return std::nullopt;
        }
        std::sort(points.begin(), points.end());
        points.erase(std::unique(points.begin(), points.end()), points.end());
        auto entry = write(writer, first_id, last_id, points.size(), [&](OutputFile& out) {
            PointWriter run(out);
            for (const auto point : points)
                run.add(point);
            run.finish();
        });
        add_run(writer.folder() / (entry.name + kTemporary), entry);
        return entry;
    }

    // The file with all bits, if there are new ones. It takes the place of the last one.
    std::optional<FileEntry> write_bits(const StudyWriter& writer) {
        if (!new_last_id_)
            return std::nullopt;
        auto entry = write(writer, first_id_, *new_last_id_, bits_->size(),
                           [&](OutputFile& out) { out.write(bits_->bytes()); });
        new_last_id_.reset();
        return entry;
    }

    // One joined run stands for those from one place up to another one.
    void replace(const std::filesystem::path& folder, std::size_t begin, std::size_t end,
                 const FileEntry& joined) {
        runs_[begin] =
            std::make_unique<PointRun>(folder / joined.name, joined.rows, joined.name, true);
        runs_.erase(runs_.begin() + static_cast<std::ptrdiff_t>(begin + 1),
                    runs_.begin() + static_cast<std::ptrdiff_t>(end));
    }

private:
    void add_run(const std::filesystem::path& path, const FileEntry& entry) {
        runs_.push_back(std::make_unique<PointRun>(path, entry.rows, entry.name, true));
        in_runs_ += entry.rows;
    }

    template <class Fill>
    FileEntry write(const StudyWriter& writer, std::uint64_t first_id, std::uint64_t last_id,
                    std::uint64_t points, Fill fill) const {
        FileEntry entry;
        entry.kind = FileKind::kTried;
        entry.first_id = first_id;
        entry.last_id = last_id;
        entry.rows = points;
        entry.name = tried_name(first_id, last_id, space_.has_value());
        OutputFile out(writer.folder() / (entry.name + kTemporary), writer.probe());
        fill(out);
        out.finish();
        entry.bytes = out.bytes();
        entry.sha256 = out.sha256();
        return entry;
    }

    std::optional<std::uint64_t> space_;  // only if it is small enough for bits
    std::optional<PointBits> bits_;
    std::uint64_t first_id_ = 0;                // these two only for bits
    std::optional<std::uint64_t> new_last_id_;  // only if the last file doesn't have all of them
    std::vector<std::unique_ptr<PointRun>> runs_;
    std::uint64_t in_runs_ = 0;
};

// What a study knows of the points that it tried. A sampler that doesn't repeat a point asks it
// and tells it every point that it proposes.
class TriedPoints final : public ReservedPoints {
public:
    // Without `own` only the points of an older study are kept. That is enough for a sampler that
    // can't or may repeat its own ones.
    TriedPoints(const std::optional<std::uint64_t>& space, bool own)
        : own_wanted_(own), old_(space), own_(space) {}

    // Opens the files that study.json names. Of a run only the end is read here.
    void open(const std::filesystem::path& folder, const Study& study) {
        for (const auto& entry : study.tried)
            (entry.first_id < study.first_id ? old_ : own_).open(folder, entry);
        // Points and rows are written together, so the last file of both ends at the same trial.
        const auto end = own_wanted_ ? study.next_id : std::min(study.next_id, study.first_id);
        if (!study.rows.empty() && end != 0 &&
            (study.tried.empty() || study.tried.back().last_id != end - 1))
            file_damaged(kStudyFile, "it doesn't name the tried points of all trials");
    }

    // Whether the study took this point over from an older one.
    bool from_older_study(std::uint64_t point) const { return old_.contains(point); }

    bool contains(std::uint64_t point) const override {
        return without_row_.count(point) != 0 || with_row(point);
    }

    void expect(const std::vector<std::uint64_t>& points) const override {
        own_.expect(points);
        old_.expect(points);
    }

    bool insert(std::uint64_t point) override {
        return !with_row(point) && without_row_.insert(point).second;
    }

    std::uint64_t size() const noexcept override {
        return old_.size() + own_.size() + without_row_.size();
    }

    // How many different points the trials have whose rows stand in files, together with `more`.
    std::uint64_t different(const std::vector<std::uint64_t>& more) const {
        std::unordered_set<std::uint64_t> others;
        for (const auto point : more)
            if (!with_row(point))
                others.insert(point);
        return own_.size_with(old_) + others.size();
    }

    // The rows of the trials from first_id to last_id were written into a file, so their points
    // go into one too. `next` is the study that the next commit makes; it names runs at once.
    void add(const StudyWriter& writer, Study& next, std::uint64_t first_id,
             std::uint64_t last_id, std::vector<std::uint64_t> points) {
        const bool own = first_id >= next.first_id;
        if (own && !own_wanted_)
            return;
        for (const auto point : points)
            without_row_.erase(point);
        points.erase(std::remove_if(points.begin(), points.end(),
                                    [&](std::uint64_t point) { return with_row(point); }),
                     points.end());
        auto entry = (own ? own_ : old_).add(writer, first_id, last_id, std::move(points));
        if (entry)
            next.tried.push_back(std::move(*entry));
    }

    // Has to be called in front of every commit: writes the new bits, and `next` names them.
    void finish(const StudyWriter& writer, Study& next) {
        for (auto* set : {&old_, &own_}) {
            auto entry = set->write_bits(writer);
            if (!entry)
                continue;
            const auto before = std::find_if(
                next.tried.begin(), next.tried.end(),
                [&](const auto& file) { return file.first_id == entry->first_id; });
            if (before == next.tried.end())
                next.tried.push_back(std::move(*entry));
            else
                *before = std::move(*entry);
        }
    }

    // A joined file stands for others. Its range counts in the study before the join.
    void replace(const std::filesystem::path& folder, const Study& before, const JoinRange& range,
                 const FileEntry& joined) {
        const auto old = static_cast<std::size_t>(
            std::count_if(before.tried.begin(), before.tried.end(),
                          [&](const auto& entry) { return entry.first_id < before.first_id; }));
        if (range.begin < old)
            old_.replace(folder, range.begin, range.end, joined);
        else
            own_.replace(folder, range.begin - old, range.end - old, joined);
    }

private:
    bool with_row(std::uint64_t point) const {
        return own_.contains(point) || old_.contains(point);
    }

    bool own_wanted_;
    PointSet old_;
    PointSet own_;
    // Points of trials whose row stands in no file yet.
    std::unordered_set<std::uint64_t> without_row_;
};

}  // namespace pineforge::hpo::study
