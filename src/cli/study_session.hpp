#pragma once

// A study that is made in parts: which trial comes next, when the sampler, the pruner and the
// patience learn from the finished ones, and the state that lets the next part go on as if there
// had been no stop. docs/study-folder.md describes the state.

#include <pineforge/hpo/error.hpp>
#include <pineforge/hpo/pruner.hpp>
#include <pineforge/hpo/sampler.hpp>
#include <pineforge/hpo/search_space.hpp>

#include "continuation.hpp"
#include "early_stop.hpp"
#include "search_summary.hpp"
#include "study_folder.hpp"
#include "study_rows.hpp"
#include "study_trials.hpp"
#include "study_tried.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pineforge::hpo::study {

// Goes up whenever a sampler or the pruner writes something else than before. Otherwise an older
// version would call the state damaged.
inline constexpr char kStateSchema[] = "pineforge-hpo-study-state/v1";

// ---- numbers as text ----

// Many numbers as one text with blanks between them, which is much shorter than a list.
inline std::string numbers_text(const std::vector<std::uint64_t>& numbers) {
    std::string out;
    for (const auto number : numbers)
        out += (out.empty() ? "" : " ") + std::to_string(number);
    return out;
}

template <class Take>
void each_word(const std::string& text, Take take) {
    for (std::size_t at = 0; at < text.size();) {
        const auto end = std::min(text.find(' ', at), text.size());
        take(text.substr(at, end - at));
        at = end + 1;
    }
}

inline std::vector<std::uint64_t> text_numbers(const std::string& text) {
    std::vector<std::uint64_t> out;
    each_word(text, [&](const std::string& word) { out.push_back(whole_number(word)); });
    return out;
}

using Reals = std::vector<std::optional<double>>;

// Doubles by their bits, a missing one as a dash.
inline std::string reals_text(const Reals& values) {
    std::string out;
    for (const auto& value : values)
        out += (out.empty() ? "" : " ") + (value ? std::to_string(bits_of(*value)) : "-");
    return out;
}

inline Reals text_reals(const std::string& text) {
    Reals out;
    each_word(text, [&](const std::string& word) {
        out.push_back(word == "-" ? std::nullopt
                                  : std::optional<double>(real_of(whole_number(word))));
    });
    return out;
}

// ---- rows that stand alone ----

// One of the best rows, or one that waits because a trial in front of it hasn't finished.
struct StoredRow {
    std::vector<std::uint64_t> numbers;  // of the columns without texts, one after another
    std::vector<std::optional<std::string>> texts;

    StoredRow() = default;
    StoredRow(const RowBlock& block, std::size_t row) {
        const auto& table = block.table();
        for (std::size_t column = 0; column < table.columns(); ++column) {
            if (table.type(column) != ColumnType::kText) {
                numbers.push_back(block.bits(column, row));
                continue;
            }
            const auto text = block.text(column, row);
            texts.push_back(text ? std::optional<std::string>(*text) : std::nullopt);
        }
    }

    void append_to(RowBlock& block) const {
        const auto& table = block.table();
        std::size_t number = 0;
        std::size_t text = 0;
        for (std::size_t column = 0; column < table.columns(); ++column) {
            if (table.type(column) != ColumnType::kText)
                block.add(column, numbers.at(number++));
            else if (const auto& found = texts.at(text++))
                block.add_text(column, std::string_view(*found));
            else
                block.add_text(column, std::nullopt);
        }
        if (number != numbers.size() || text != texts.size())
            throw std::invalid_argument("a row has other columns than the study");
    }

    detail::Json json() const {
        auto out = detail::object_json();
        out.members["numbers"] = detail::Json::string(numbers_text(numbers));
        auto list = detail::array_json();
        for (const auto& text : texts)
            list.items.push_back(text ? detail::Json::string(*text) : detail::Json{});
        out.members["texts"] = std::move(list);
        return out;
    }

    static StoredRow from_json(const detail::Json& document) {
        StoredRow out;
        out.numbers = text_numbers(detail::field(document, "numbers").text());
        for (const auto& text : detail::field(document, "texts").items)
            out.texts.push_back(text.kind == detail::Json::Kind::Null
                                    ? std::nullopt : std::optional<std::string>(text.text()));
        return out;
    }
};

// The best rows of a study, the best one first. None is missing between them: a row that is worse
// than one that was left out before is left out too. So a later part that asks for more rows gets
// them only as far as they are certain.
class BestRows final {
public:
    struct Place {
        double objective = 0.0;
        std::uint64_t id = 0;

        void write(detail::Json& out) const {
            out.members["id"] = decimal_json(id);
            out.members["objective"] = detail::Json::string(reals_text({objective}));
        }

        static Place read(const detail::Json& document) {
            return {text_reals(detail::field(document, "objective").text()).at(0).value(),
                    decimal_number(detail::field(document, "id"))};
        }
    };

    // Of two equal ones the older trial is better.
    struct Better {
        bool minimize = false;

        bool operator()(const Place& left, const Place& right) const noexcept {
            if (left.objective != right.objective)
                return minimize ? left.objective < right.objective
                                : left.objective > right.objective;
            return left.id < right.id;
        }
    };

    BestRows(std::uint64_t most, bool minimize) : most_(most), rows_(Better{minimize}) {}

    void add(const Place& place, const RowBlock& block, std::size_t row) {
        const auto better = rows_.key_comp();
        if (left_out_ && better(*left_out_, place))
            return;
        if (rows_.size() < most_) {
            rows_.emplace(place, StoredRow(block, row));
        } else if (rows_.empty() || better(std::prev(rows_.end())->first, place)) {
            left_out_ = place;
        } else {
            const auto last = std::prev(rows_.end());
            left_out_ = last->first;
            rows_.erase(last);
            rows_.emplace(place, StoredRow(block, row));
        }
    }

    const std::map<Place, StoredRow, Better>& rows() const noexcept { return rows_; }

    // The best trial that isn't among the rows, if one was left out.
    const std::optional<Place>& left_out() const noexcept { return left_out_; }
    // Only before the first row.
    void leave_out(const Place& place) { left_out_ = place; }

private:
    std::uint64_t most_;
    std::map<Place, StoredRow, Better> rows_;
    std::optional<Place> left_out_;
};

// ---- what a trial tells ----

// What the sampler, the stop rule and the pruner learn from a finished trial.
struct Outcome {
    bool failed = false;    // fail-fast ends the study with it
    bool feasible = false;  // the sampler learns its objective
    bool ranked = false;    // it can be the best one: it came to its end and is feasible
    std::optional<double> objective;
    Reals rung_scores;
    // Memory or disk space ran out. The study counts it when the trial finishes, so no state has it.
    bool out_of_room = false;
    std::string warnings;  // of the engine, counted in the same way

    std::optional<double> finite_objective() const {
        return objective && std::isfinite(*objective) ? objective : std::nullopt;
    }

    detail::Json json() const {
        using detail::Json;
        auto out = detail::object_json();
        out.members["failed"] = Json::boolean(failed);
        out.members["feasible"] = Json::boolean(feasible);
        out.members["ranked"] = Json::boolean(ranked);
        out.members["objective"] = Json::string(reals_text({objective}));
        out.members["rung_scores"] = Json::string(reals_text(rung_scores));
        return out;
    }

    static Outcome from_json(const detail::Json& document) {
        const auto flag = [&](const char* name) {
            return detail::field(document, name).value == "true";
        };
        Outcome out;
        out.failed = flag("failed");
        out.feasible = flag("feasible");
        out.ranked = flag("ranked");
        out.objective = text_reals(detail::field(document, "objective").text()).at(0);
        out.rung_scores = text_reals(detail::field(document, "rung_scores").text());
        return out;
    }
};

// ---- where the points come from ----

// A sampler with all that its next points depend on.
class Proposer {
public:
    virtual ~Proposer() = default;
    // The point of the next trial, or nothing if none is left. Then the study is at its end, and
    // no later part asks again.
    virtual std::optional<Candidate> next(std::uint64_t id) = 0;
    virtual void tell(std::uint64_t, const Outcome&) {}
    virtual detail::Json state() const = 0;
    // True if every further point is the one that would have come without the stop, bit for bit.
    virtual bool restore(const detail::Json& state) = 0;
};

// Every point is a function of the trial's id: the candidate list and Sobol. `build` names the
// numeric build, if the last bits of a point can depend on it.
class PointsById final : public Proposer {
public:
    using At = std::function<std::optional<Candidate>(std::uint64_t id)>;

    explicit PointsById(At at, std::string build = {})
        : at_(std::move(at)), build_(std::move(build)) {}

    std::optional<Candidate> next(std::uint64_t id) override { return at_(id); }
    detail::Json state() const override { return detail::Json::string(build_); }
    bool restore(const detail::Json& state) override { return state.text() == build_; }

private:
    At at_;
    std::string build_;
};

// All points in turn. `tried` may be null; otherwise the points of an older study are left out.
class GridPoints final : public Proposer {
public:
    GridPoints(const SearchSpace& space, std::shared_ptr<const TriedPoints> tried)
        : space_(space), tried_(std::move(tried)),
          points_(GridSampler(space).total_candidates()) {}

    std::optional<Candidate> next(std::uint64_t id) override {
        while (position_ < points_) {
            const auto point = position_++;
            if (!tried_ || !tried_->from_older_study(point))
                return space_.candidate_at(point, id);
        }
        return std::nullopt;
    }

    detail::Json state() const override { return decimal_json(position_); }
    bool restore(const detail::Json& state) override {
        position_ = decimal_number(state);
        return true;
    }

private:
    const SearchSpace& space_;
    std::shared_ptr<const TriedPoints> tried_;
    std::uint64_t points_;
    std::uint64_t position_ = 0;
};

// Points at random. One of its own can come twice, but none of an older study, if `tried` knows
// them. After 64 draws that were all known, a finite space gives its first point that isn't.
class RandomPoints final : public Proposer {
public:
    RandomPoints(const SearchSpace& space, std::uint64_t seed, const PointNumbers& numbers,
                 std::shared_ptr<const TriedPoints> tried)
        : space_(space), numbers_(numbers), tried_(std::move(tried)), sampler_(space, seed) {}

    std::optional<Candidate> next(std::uint64_t id) override {
        for (std::uint64_t attempt = 0;; ++attempt) {
            auto candidate = sampler_.next();
            if (known(*candidate)) {
                if (!numbers_.size() || attempt < 63)
                    continue;
                do {
                    if (first_free_ >= *numbers_.size())
                        return std::nullopt;
                    candidate = space_.candidate_at(first_free_++, id);
                } while (known(*candidate));
            }
            candidate->id = id;
            return candidate;
        }
    }

    detail::Json state() const override {
        auto out = detail::object_json();
        out.members["generator"] = detail::Json::string(sampler_.state());
        out.members["first_free"] = decimal_json(first_free_);
        return out;
    }

    bool restore(const detail::Json& state) override {
        sampler_.restore(detail::field(state, "generator").text());
        first_free_ = decimal_number(detail::field(state, "first_free"));
        return true;
    }

private:
    bool known(const Candidate& candidate) const {
        return tried_ && tried_->from_older_study(numbers_(candidate));
    }

    const SearchSpace& space_;
    const PointNumbers& numbers_;
    std::shared_ptr<const TriedPoints> tried_;
    RandomSampler sampler_;
    std::uint64_t first_free_ = 0;
};

// With a finite policy the sampler has to keep its points in the study's set, by reserve_in().
class TpePoints final : public Proposer {
public:
    explicit TpePoints(TpeSampler& sampler) : sampler_(sampler) {}

    std::optional<Candidate> next(std::uint64_t id) override {
        auto candidate = sampler_.ask();
        if (candidate && candidate->id != id)
            throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                                  "the TPE sampler counts other trials");
        return candidate;
    }

    void tell(std::uint64_t id, const Outcome& outcome) override {
        const auto objective = outcome.finite_objective();
        if (outcome.feasible && objective)
            sampler_.tell(id, *objective);
        else
            sampler_.abandon(id);
    }

    detail::Json state() const override { return detail::Json::string(sampler_.study_state()); }
    bool restore(const detail::Json& state) override {
        return sampler_.restore_study_state(state.text());
    }

private:
    TpeSampler& sampler_;
};

// ---- the course of a study ----

// How the trials follow each other. It is the same in all parts of a study.
struct Course {
    std::uint64_t batch = 1;
    std::uint64_t lag = 0;
    bool rolling = false;  // then the two above mean nothing
    bool minimize = false;
};

// What every part chooses for itself.
struct Part {
    std::uint64_t trials = 0;  // how many it makes
    std::uint64_t patience = 0;
    bool fail_fast = false;
    std::uint64_t best_rows = 0;  // how many the study keeps at least
    // A row as study.json shows it among the best ones.
    std::function<detail::Json(const RowBlock& block, std::size_t row)> show;
};

// The coordinator of one part. It hands trials out and takes the finished ones back, in any
// order, and only one thread may call it.
//
// With batches, a proposal knows the trials of all batches up to the last but `lag`, in the order
// of their ids. They are told in front of the first proposal of a batch and never at the end of a
// part. So the state after so many trials doesn't depend on where parts have ended.
//
// The state holds the trials that were proposed and haven't finished, with their points and cuts,
// and the results that nobody was told yet. The next part runs those trials first.
//
// If `flush` or `commit` throws, the part is over. The folder holds the study of the last commit.
class Session final {
public:
    using Cuts = std::shared_ptr<const Reals>;

    struct Work {
        Candidate candidate;
        Cuts cuts;
    };

    // The best rows that a study keeps, whatever its parts ask for.
    static constexpr std::uint64_t kBestRows = 100;

    // The study of `writer` has had its first commit. `tried` is null if neither the sampler nor
    // the count of different points needs it; otherwise nobody has opened it yet.
    Session(StudyWriter& writer, const PointNumbers& numbers, const Course& course, Part part,
            Proposer& proposer, Pruner& pruner, std::shared_ptr<TriedPoints> tried)
        : writer_(writer), numbers_(numbers), course_(course), part_(std::move(part)),
          proposer_(proposer), pruner_(pruner), tried_(std::move(tried)),
          next_(*writer.study()), table_(next_.layout.columns()), rows_(table_), one_(table_),
          next_new_(std::max(next_.first_id, next_.next_id)), next_row_(next_new_),
          best_(std::max(part_.best_rows, kBestRows), course_.minimize) {
        if (tried_)
            tried_->open(writer_.folder(), next_);
        if (next_.state)
            restore();
        else
            stop_.emplace(part_.patience, part_.fail_fast, course_.minimize);
        first_of_part_ = left_over_.empty() ? next_new_ : left_over_.front();
    }

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // ---- an older study ----

    // Takes a trial of an older study over. They come in the order of their ids and before the
    // first proposal. After the last one `flush` makes their points known to the sampler.
    template <class Trial>
    void take_over(const Trial& trial, const Outcome& outcome) {
        if (trial.trial_id >= next_.first_id || next_new_ != next_.first_id || !open_.empty())
            throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                                  "a trial of an older study comes too late");
        add_row(trial, outcome);
    }

    // ---- the trials ----

    // The next trial to run. Nothing comes if the part has all its trials, if the study has come
    // to its end, or as long as a running trial has to finish first.
    std::optional<Work> next() {
        if (handed_out_ == part_.trials)
            return std::nullopt;
        if (!left_over_.empty()) {
            const auto& open = open_.at(left_over_.front());
            left_over_.pop_front();
            ++handed_out_;
            return Work{open.candidate, open.cuts};
        }
        if (stopped_ || no_point_left_ || !tell_finished() || stopped_)
            return std::nullopt;
        if (next_new_ == std::numeric_limits<std::uint64_t>::max()) {
            no_id_left_ = true;
            return std::nullopt;
        }
        auto candidate = proposer_.next(next_new_);
        if (!candidate) {
            no_point_left_ = true;
            return std::nullopt;
        }
        const auto id = next_new_++;
        ++handed_out_;
        open_.emplace(id, Open{*candidate, cuts_, std::nullopt});
        unfinished_.insert(id);
        changed_ = true;
        return Work{std::move(*candidate), cuts_};
    }

    // A trial has finished.
    template <class Trial>
    void finish(const Trial& trial, Outcome outcome) {
        const auto id = trial.trial_id;
        const auto found = open_.find(id);
        if (found == open_.end() || found->second.outcome)
            throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                                  "a trial finishes that isn't running");
        if (id == next_row_) {
            add_row(trial, outcome);
            ++next_row_;
            // Rows that have waited for this one.
            for (auto row = waiting_.begin(); row != waiting_.end() && row->first == next_row_;
                 row = waiting_.erase(row), ++next_row_) {
                row->second.row.append_to(rows_.row());
                rows_.end_row();
                keep_point(new_points_, row->second.point);
            }
        } else {
            add_trial(next_.layout, trial, one_);
            count(trial, outcome, one_, 0);
            waiting_.emplace(id, Waiting{StoredRow(one_, 0), point_of(trial.candidate)});
            one_.clear();
        }
        auto& open = found->second;
        open.outcome = std::move(outcome);
        open.candidate.values.clear();
        open.cuts.reset();
        unfinished_.erase(id);
        if (course_.rolling)
            finish_order_.push_back(id);
        ++finished_here_;
        changed_ = true;
    }

    // ---- the folder ----

    // Writes the rows that are ready into a file. They belong to the study from the next commit
    // on.
    void flush() {
        if (rows_.rows() == 0)
            return;
        const auto first_id = rows_.first_id();
        const auto last_id = rows_.last_id();
        next_.rows.push_back(writer_.write_rows(next_, table_, rows_));
        if (tried_)
            tried_->add(writer_, next_, first_id, last_id, std::exchange(new_points_, {}));
        next_.next_id = last_id + 1;
    }

    // Commits all that has finished. The last commit of a part comes after `stops` was asked for
    // its result: a study that has stopped goes on in the next part.
    FileChanges commit(bool last = false) {
        flush();
        if (next_.next_id != next_row_)
            throw TypedHpoError<std::logic_error>("hpo_invariant", {},
                                                  "a commit would leave rows out");
        if (tried_)
            tried_->finish(writer_, next_);
        next_.trials = trials_;
        next_.trials_by_status = detail::object_json();
        for (const auto& [status, many] : by_status_)
            next_.trials_by_status.members[status] = decimal_json(many);
        next_.out_of_room = out_of_room_;
        next_.engine_warnings = engine_warnings_;
        next_.best = shown_best();
        notes_.members["search_summary"] = summary_.note(trials_);
        next_.state = writer_.write_state(next_.next_id, state_text(last));
        auto changes = writer_.commit(next_);
        changed_ = false;
        return changes;
    }

    // The study as the next commit will name it, for what the run itself has to change.
    Study& study() noexcept { return next_; }
    // Whether a trial was proposed, told or finished since the last commit.
    bool changed() const noexcept { return changed_; }
    // What the packed rows take that wait for a file.
    std::uint64_t waiting_bytes() const noexcept { return rows_.bytes(); }
    // What the run wants to find again in the next part.
    detail::Json& notes() noexcept { return notes_; }

    // ---- what has come out ----

    std::uint64_t trials() const noexcept { return trials_; }
    std::uint64_t trials_here() const noexcept { return finished_here_; }
    // The first trial that this part runs, or the first one that nobody has proposed.
    std::uint64_t first_id() const noexcept { return first_of_part_; }
    std::uint64_t next_id() const noexcept { return next_new_; }
    // The trials that an earlier part has proposed and that this one hasn't handed out yet.
    const std::deque<std::uint64_t>& left_over() const noexcept { return left_over_; }
    const std::map<std::string, std::uint64_t>& by_status() const noexcept { return by_status_; }
    const OutOfRoom& out_of_room() const noexcept { return out_of_room_; }
    const cli::EngineWarnings& engine_warnings() const noexcept { return engine_warnings_; }
    const cli::SearchSummary& summary() const noexcept { return summary_; }
    bool objective_coverage() const noexcept { return objective_coverage_; }
    const BestRows& best() const noexcept { return best_; }
    // From this trial on the points can be others than without a stop.
    const std::optional<std::uint64_t>& inexact_from() const noexcept { return inexact_from_; }
    void note_inexact(std::uint64_t from) {
        if (!inexact_from_ || from < *inexact_from_)
            inexact_from_ = from;
    }
    const std::optional<std::string>& prior_sobol_build() const { return prior_sobol_build_; }
    bool no_point_left() const noexcept { return no_point_left_; }
    bool no_id_left() const noexcept { return no_id_left_; }

    // How many different points the finished trials have. Only for a study that keeps them all.
    std::uint64_t different_points() const {
        auto more = new_points_;
        for (const auto& entry : waiting_)
            keep_point(more, entry.second.point);
        return tried_->different(more);
    }

    // What ends the study, seen from all trials that have finished, also from those that nobody
    // was told yet.
    detail::EarlyStopSnapshot stops() const { return look().first; }

private:
    // More rows than these don't wait for a trial that takes very long.
    static constexpr std::size_t kMostWaiting = 16384;
    static constexpr std::size_t kMostBestBytes = 128 * 1024;

    // A trial that was proposed and that the sampler wasn't told about.
    struct Open {
        Candidate candidate;  // without values once it has finished
        Cuts cuts;
        std::optional<Outcome> outcome;
    };

    struct Waiting {
        StoredRow row;
        std::optional<std::uint64_t> point;
    };

    std::optional<std::uint64_t> point_of(const Candidate& candidate) const {
        return tried_ ? std::optional<std::uint64_t>(numbers_(candidate)) : std::nullopt;
    }

    static void keep_point(std::vector<std::uint64_t>& points,
                           const std::optional<std::uint64_t>& point) {
        if (point)
            points.push_back(*point);
    }

    template <class Trial>
    void add_row(const Trial& trial, const Outcome& outcome) {
        auto& block = rows_.row();
        add_trial(next_.layout, trial, block);
        count(trial, outcome, block, block.rows() - 1);
        rows_.end_row();
        keep_point(new_points_, point_of(trial.candidate));
    }

    template <class Trial>
    void count(const Trial& trial, const Outcome& outcome, const RowBlock& block,
               std::size_t row) {
        ++trials_;
        ++by_status_[trial.status];
        if (outcome.out_of_room)
            out_of_room_.add(trial.trial_id);
        engine_warnings_.add(trial.trial_id, outcome.warnings);
        const bool scored = trial.status == "ok" || trial.status == "constraint_violation";
        objective_coverage_ = objective_coverage_ && scored;
        if (scored)
            summary_.observe(trial.candidate, outcome.objective, trial.total_trades);
        const auto objective = outcome.finite_objective();
        if (!outcome.ranked || !objective)
            return;
        best_.add({*objective, trial.trial_id}, block, row);
        if (!best_.rows().empty() && best_.rows().begin()->first.id == trial.trial_id) {
            summary_.best_closed = trial.closed_trades;
            engine_warnings_.name_best(outcome.warnings);
        }
    }

    // Tells all that the next proposal has to know, and takes its cuts. False if a running trial
    // has to finish first.
    bool tell_finished() {
        if (course_.rolling) {
            // A trial that takes very long must not let the state grow without an end.
            if (waiting_.size() >= kMostWaiting)
                return false;
            for (const auto id : std::exchange(finish_order_, {}))
                tell(id);
        } else if ((next_new_ - next_.first_id) % course_.batch == 0) {
            const auto batches = (next_new_ - next_.first_id) / course_.batch;
            const auto known = batches - std::min(batches, course_.lag);
            const auto end = next_.first_id + known * course_.batch;
            if (!unfinished_.empty() && *unfinished_.begin() < end)
                return false;
            while (!open_.empty() && open_.begin()->first < end)
                tell(open_.begin()->first);
        } else if (cuts_) {
            return true;
        }
        // In the middle of a batch that an earlier part began these are the same cuts again, since
        // the pruner has learned nothing in between.
        cuts_ = std::make_shared<const Reals>(pruner_.cuts());
        return true;
    }

    // The sampler, the stop rule and the pruner learn from a finished trial, in this order.
    void tell(std::uint64_t id) {
        const auto found = open_.find(id);
        const auto& outcome = *found->second.outcome;
        proposer_.tell(id, outcome);
        if (stop_->observe(id, outcome.failed, outcome.ranked, outcome.objective))
            stopped_ = true;
        pruner_.observe(outcome.rung_scores);
        open_.erase(found);
        changed_ = true;
    }

    // The stop as `stops` tells it, and the patience once it is told.
    std::pair<detail::EarlyStopSnapshot, detail::Patience> look() const {
        detail::EarlyStop rest(part_.patience, part_.fail_fast, course_.minimize,
                               stop_->patience());
        const auto observe = [&](std::uint64_t id, const Open& open) {
            rest.observe(id, open.outcome->failed, open.outcome->ranked, open.outcome->objective);
        };
        if (course_.rolling) {
            for (const auto id : finish_order_)
                observe(id, open_.at(id));
        } else {
            for (const auto& [id, open] : open_)
                if (open.outcome)
                    observe(id, open);
        }
        const auto found = rest.snapshot();
        const auto first = [](const std::optional<std::uint64_t>& before,
                              const std::optional<std::uint64_t>& now,
                              const std::optional<std::uint64_t>& later) {
            return before ? before : now ? now : later;
        };
        auto out = stop_->snapshot();
        out.trigger_trial_id =
            first(unreported_.trigger_trial_id, out.trigger_trial_id, found.trigger_trial_id);
        out.failed_trial_id =
            first(unreported_.failed_trial_id, out.failed_trial_id, found.failed_trial_id);
        if (found.drained_through_trial_id)
            out.drained_through_trial_id = found.drained_through_trial_id;
        auto patience = stop_->patience();
        if (out.trigger_trial_id)
            patience = {rest.patience().best, 0, next_new_};
        return {out, patience};
    }

    // ---- the state ----

    detail::Json shown_best() const {
        auto out = detail::array_json();
        if (!part_.show)
            return out;
        RowBlock block(table_);
        std::size_t bytes = 0;
        for (const auto& entry : best_.rows()) {
            block.clear();
            entry.second.append_to(block);
            auto shown = part_.show(block, 0);
            bytes += detail::dump_json(shown).size();
            if (!out.items.empty() && bytes > kMostBestBytes)
                break;
            out.items.push_back(std::move(shown));
        }
        return out;
    }

    static detail::Json maybe_id(const std::optional<std::uint64_t>& id) {
        return id ? decimal_json(*id) : detail::Json{};
    }

    static std::optional<std::uint64_t> json_maybe_id(const detail::Json& value) {
        return value.kind == detail::Json::Kind::Null
            ? std::nullopt : std::optional<std::uint64_t>(decimal_number(value));
    }

    // One member per line. `told` says that the user learns now why the study has stopped.
    std::string state_text(bool told) const {
        using detail::Json;
        std::string out = "{\"schema\":\"" + std::string(kStateSchema) + "\"";
        const auto add = [&](const char* name, const Json& value) {
            out += std::string(",\n\"") + name + "\":" + detail::dump_json(value);
        };
        add("study_id", Json::string(next_.id));
        add("next_id", decimal_json(next_new_));
        add("no_point_left", Json::boolean(no_point_left_));
        add("inexact_from", maybe_id(inexact_from_));
        add("sampler", proposer_.state());
        auto list = detail::array_json();
        for (const auto& rung : pruner_.state()) {
            auto item = detail::object_json();
            item.members["observations"] =
                Json::string(reals_text(Reals(rung.observations.begin(), rung.observations.end())));
            item.members["cursor"] = decimal_json(rung.cursor);
            list.items.push_back(std::move(item));
        }
        add("pruner", list);

        auto patience = stop_->patience();
        auto stop = stop_->snapshot();
        if (unreported_.trigger_trial_id)
            stop.trigger_trial_id = unreported_.trigger_trial_id;
        if (unreported_.failed_trial_id)
            stop.failed_trial_id = unreported_.failed_trial_id;
        if (told) {
            patience = look().second;
            stop = {};
        }
        auto item = detail::object_json();
        item.members["best"] = Json::string(reals_text({patience.best}));
        item.members["non_improving"] = decimal_json(patience.non_improving);
        item.members["counted_from"] = decimal_json(patience.counted_from);
        add("patience", item);
        item = detail::object_json();
        item.members["trigger_trial_id"] = maybe_id(stop.trigger_trial_id);
        item.members["failed_trial_id"] = maybe_id(stop.failed_trial_id);
        add("stop", item);

        list = detail::array_json();
        for (const auto& [id, open] : open_) {
            item = detail::object_json();
            item.members["id"] = decimal_json(id);
            if (open.outcome) {
                auto outcome = *open.outcome;
                // A later part ends with this failure only if nobody could be told of it.
                outcome.failed = outcome.failed && part_.fail_fast && !told;
                item.members["outcome"] = outcome.json();
            } else {
                std::vector<std::uint64_t> values;
                for (const auto& parameter : next_.layout.parameters)
                    values.push_back(parameter.cell(open.candidate.values.at(parameter.name)));
                item.members["values"] = Json::string(numbers_text(values));
                item.members["cuts"] = Json::string(reals_text(*open.cuts));
            }
            list.items.push_back(std::move(item));
        }
        add("open", list);
        add("finish_order", Json::string(numbers_text(finish_order_)));
        list = detail::array_json();
        for (const auto& entry : waiting_) {
            item = entry.second.row.json();
            item.members["id"] = decimal_json(entry.first);
            item.members["point"] = maybe_id(entry.second.point);
            list.items.push_back(std::move(item));
        }
        add("waiting_rows", list);
        list = detail::array_json();
        for (const auto& entry : best_.rows()) {
            item = entry.second.json();
            entry.first.write(item);
            list.items.push_back(std::move(item));
        }
        add("best_rows", list);
        item = detail::object_json();
        if (best_.left_out())
            best_.left_out()->write(item);
        add("best_left_out", item);
        add("objective_coverage", Json::boolean(objective_coverage_));
        add("notes", notes_);
        return out + "}\n";
    }

    void restore() {
        const auto& name = next_.state->name;
        const InputFile input(writer_.folder() / name);
        input.require(next_.state->bytes, next_.state->sha256);
        const auto document = parse_file(name, input.bytes(), kStateSchema);
        bool exact = false;
        try {
            read_state(document);
            const auto& state = detail::field(document, "sampler");
            exact = proposer_.restore(state);
            const auto* sampler = next_.identity.find("sampler");
            if (sampler && sampler->value == "sobol")
                prior_sobol_build_ = state.text();
        } catch (const std::exception& error) {
            file_damaged(name, error.what());
        }
        if (!exact)
            note_inexact(next_new_);
        if (!tried_)
            return;
        // These points were proposed, but their trials have no row in a file.
        std::vector<std::uint64_t> points;
        for (const auto& entry : open_)
            if (!entry.second.outcome)
                points.push_back(numbers_(entry.second.candidate));
        for (const auto& entry : waiting_)
            keep_point(points, entry.second.point);
        tried_->expect(points);
        for (const auto point : points)
            tried_->insert(point);
    }

    void read_state(const detail::Json& document) {
        using detail::field;
        if (field(document, "study_id").text() != next_.id)
            throw std::invalid_argument("it belongs to another study");
        next_new_ = decimal_number(field(document, "next_id"));
        next_row_ = next_.next_id;
        no_point_left_ = field(document, "no_point_left").value == "true";
        inexact_from_ = json_maybe_id(field(document, "inexact_from"));

        std::vector<Pruner::Rung> rungs;
        for (const auto& item : field(document, "pruner").items) {
            Pruner::Rung rung;
            for (const auto& value : text_reals(field(item, "observations").text()))
                rung.observations.push_back(value.value());
            rung.cursor = static_cast<std::size_t>(decimal_number(field(item, "cursor")));
            rungs.push_back(std::move(rung));
        }
        pruner_.restore(rungs);

        const auto& patience = field(document, "patience");
        stop_.emplace(part_.patience, part_.fail_fast, course_.minimize,
                      detail::Patience{text_reals(field(patience, "best").text()).at(0),
                                       decimal_number(field(patience, "non_improving")),
                                       decimal_number(field(patience, "counted_from"))});
        // An earlier part that was killed couldn't tell anybody why the study had stopped.
        const auto& stop = field(document, "stop");
        if (part_.patience != 0)
            unreported_.trigger_trial_id = json_maybe_id(field(stop, "trigger_trial_id"));
        if (part_.fail_fast)
            unreported_.failed_trial_id = json_maybe_id(field(stop, "failed_trial_id"));
        stopped_ = unreported_.trigger_trial_id || unreported_.failed_trial_id;

        for (const auto& item : field(document, "open").items) {
            const auto id = decimal_number(field(item, "id"));
            Open open;
            open.candidate.id = id;
            if (const auto* outcome = item.find("outcome")) {
                open.outcome = Outcome::from_json(*outcome);
            } else {
                const auto values = text_numbers(field(item, "values").text());
                const auto& parameters = next_.layout.parameters;
                if (values.size() != parameters.size())
                    throw std::invalid_argument("a trial has other parameters than the study");
                for (std::size_t place = 0; place < values.size(); ++place)
                    open.candidate.values.emplace(parameters[place].name,
                                                  parameters[place].value(values[place]));
                open.cuts = std::make_shared<const Reals>(text_reals(field(item, "cuts").text()));
                unfinished_.insert(id);
                left_over_.push_back(id);
            }
            open_.emplace(id, std::move(open));
        }
        finish_order_ = text_numbers(field(document, "finish_order").text());
        for (const auto id : finish_order_)
            if (!open_.at(id).outcome)
                throw std::invalid_argument("a finished trial has no result");

        RowBlock block(table_);
        for (const auto& item : field(document, "waiting_rows").items) {
            Waiting waiting{StoredRow::from_json(item), json_maybe_id(field(item, "point"))};
            block.clear();
            waiting.row.append_to(block);
            waiting_.emplace(decimal_number(field(item, "id")), std::move(waiting));
        }
        if (const auto& place = field(document, "best_left_out"); !place.members.empty())
            best_.leave_out(BestRows::Place::read(place));
        for (const auto& item : field(document, "best_rows").items) {
            block.clear();
            StoredRow::from_json(item).append_to(block);
            best_.add(BestRows::Place::read(item), block, 0);
        }
        objective_coverage_ = field(document, "objective_coverage").value == "true";
        notes_ = field(document, "notes");
        trials_ = next_.trials;
        summary_.restore(notes_.find("search_summary"), trials_);
        for (const auto& [status, many] : next_.trials_by_status.members)
            by_status_[status] = decimal_number(many);
        out_of_room_ = next_.out_of_room;
        engine_warnings_ = next_.engine_warnings;
    }

    StudyWriter& writer_;
    const PointNumbers& numbers_;
    const Course course_;
    const Part part_;
    Proposer& proposer_;
    Pruner& pruner_;
    const std::shared_ptr<TriedPoints> tried_;

    Study next_;
    const RowTable table_;
    RowBuffer rows_;
    RowBlock one_;                           // holds a row only while it is made
    std::vector<std::uint64_t> new_points_;  // of the rows in `rows_`
    std::map<std::uint64_t, Waiting> waiting_;

    std::uint64_t next_new_;  // the first trial that nobody has proposed
    std::uint64_t next_row_;  // the first trial without a row in a file or in `rows_`
    std::map<std::uint64_t, Open> open_;
    std::set<std::uint64_t> unfinished_;
    std::deque<std::uint64_t> left_over_;      // proposed by an earlier part, not handed out here
    std::vector<std::uint64_t> finish_order_;  // only when rolling: finished and not told
    Cuts cuts_;
    std::optional<detail::EarlyStop> stop_;
    detail::EarlyStopSnapshot unreported_;
    bool stopped_ = false;
    bool no_point_left_ = false;
    bool no_id_left_ = false;

    std::uint64_t handed_out_ = 0;
    std::uint64_t finished_here_ = 0;
    std::uint64_t first_of_part_ = 0;
    std::uint64_t trials_ = 0;
    std::map<std::string, std::uint64_t> by_status_;
    OutOfRoom out_of_room_;
    cli::EngineWarnings engine_warnings_;
    cli::SearchSummary summary_;
    bool objective_coverage_ = true;
    BestRows best_;
    std::optional<std::uint64_t> inexact_from_;
    std::optional<std::string> prior_sobol_build_;
    detail::Json notes_ = detail::object_json();
    bool changed_ = false;
};

}  // namespace pineforge::hpo::study
