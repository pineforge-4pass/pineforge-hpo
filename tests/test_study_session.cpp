// A study that is made in parts against the same study in one part. There is no strategy: what a
// trial gives follows from its point and its cuts. Everything else is the program's own code, and
// the study stands in a real folder.

#define main pineforge_hpo_native_entry
#include "../src/cli/main.cpp"
#undef main
#include "../src/cli/study_session.hpp"

#include <iterator>
#include <random>
#include <set>

#include <sys/wait.h>

namespace {

namespace cli = pineforge::hpo::cli;
namespace detail = pineforge::hpo::detail;
namespace study = pineforge::hpo::study;
using Path = std::filesystem::path;

constexpr auto kLastNumber = std::numeric_limits<std::uint64_t>::max();

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

std::string read(const Path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

Path fresh(const Path& folder) {
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    return folder;
}

// ---- studies ----

// 120 points.
pfh::SearchSpace small_space() {
    return pfh::SearchSpace(std::vector<pfh::Dimension>{
        pfh::IntegerDimension("length", 1, 12), pfh::RealDimension("factor", 0.0, 1.0, 0.25),
        pfh::BooleanDimension("both_sides")});
}

// 2,500,000,000 points, so many that they are kept as sorted numbers.
pfh::SearchSpace large_space() {
    return pfh::SearchSpace(std::vector<pfh::Dimension>{
        pfh::IntegerDimension("length", 1, 50000), pfh::IntegerDimension("bars", 1, 50000)});
}

pfh::SearchSpace endless_space() {
    return pfh::SearchSpace(std::vector<pfh::Dimension>{
        pfh::IntegerDimension("length", 1, 300), pfh::RealDimension("factor", -1.0, 2.0),
        pfh::RealDimension("share", 1e-3, 10.0, std::nullopt, true),
        pfh::CategoricalDimension("exit", {std::string("fast"), std::string("slow")})});
}

enum class Sampler { kGrid, kById, kRandom, kTpe, kInexact };

struct Setup {
    std::string name;
    Sampler sampler = Sampler::kGrid;
    pfh::SearchSpace space;
    study::Course course;
    pfh::PrunerKind pruner = pfh::PrunerKind::None;
    std::uint64_t old_trials = 0;  // of an older study
    bool twice = true;             // whether TPE may repeat a point
    std::uint64_t first_id = 0;    // only without an older study
};

study::Study new_study(const Setup& setup) {
    study::Study out;
    out.id = "0123456789abcdef0123456789abcdef";
    out.first_id = setup.old_trials != 0 ? setup.old_trials : setup.first_id;
    out.next_id = setup.first_id;
    out.identity.members["setup"] = detail::Json::string(setup.name);
    out.layout.parameters = study::layout_parameters(setup.space);
    out.layout.constraints = 1;
    out.layout.metrics = {{"net_profit", true}};
    if (setup.pruner != pfh::PrunerKind::None)
        out.layout.rungs = 2;
    out.layout.tpe = setup.sampler == Sampler::kTpe;
    out.layout.row_space = cli::RowSpace::kHash;
    out.layout.space_hash = std::string(64, 'b');
    auto strategy = detail::object_json();
    strategy.members["from_id"] = study::decimal_json(out.first_id);
    strategy.members["engine"] = detail::Json::string("2.0.0");
    out.strategies.items.push_back(std::move(strategy));
    return out;
}

// ---- trials ----

struct Finished {
    cli::TrialRecord trial;
    study::Outcome outcome;
};

Finished run(const study::TrialLayout& layout, const pfh::Pruner& pruner,
             const pfh::Candidate& candidate, const study::Reals& cuts) {
    Finished out;
    auto& trial = out.trial;
    trial.row_space = layout.row_space;
    trial.space_hash = layout.space_hash;
    trial.tpe_enabled = layout.tpe;
    trial.tpe_history_switch = layout.tpe_history_switch;
    trial.trial_id = candidate.id;
    trial.candidate = candidate;

    const auto chance = study::short_sum(detail::candidate_key(candidate));
    double score = static_cast<double>(chance % 1000) / 1000.0;
    for (const auto& [name, value] : candidate.values) {
        if (const auto* real = std::get_if<double>(&value))
            score -= std::abs(*real - 0.4);
        else if (const auto* whole = std::get_if<std::int64_t>(&value))
            score -= std::abs(static_cast<double>(*whole) - 7.0) / 50.0;
    }
    trial.status = "ok";
    trial.pruning_enabled = layout.rungs.has_value();
    for (std::uint32_t rung = 0; rung < layout.rungs.value_or(0) && trial.status == "ok"; ++rung) {
        const auto part = static_cast<double>(chance >> (8 * rung + 8) & 0xff) / 100.0;
        trial.rung_scores.push_back(score * (rung + 1) - part);
        if (pruner.prune(*trial.rung_scores.back(), cuts.at(rung))) {
            trial.status = "pruned";
            trial.pruning_cut = cuts[rung];
        }
    }
    // Now and then a trial ends in another way, once also after its objective was known.
    if (trial.status == "ok" && chance % 13 == 5) {
        trial.status = "engine_error";
        trial.error = "the strategy ended";
        trial.failure.origin = "engine";
        if (chance % 2 == 0)
            trial.failure.code = "out_of_memory";
    } else if (trial.status == "ok") {
        trial.objective = score;
        trial.feasible = chance % 13 != 7;
        trial.status = chance % 13 == 7 ? "constraint_violation"
            : chance % 13 == 9          ? "trial_error"
                                        : "ok";
    }
    trial.constraint_values = {trial.objective};
    trial.metrics["net_profit"] = trial.objective.value_or(0.0);

    out.outcome.failed = cli::failed_trial(trial);
    out.outcome.feasible = trial.feasible;
    out.outcome.ranked = trial.status == "ok" && trial.feasible;
    out.outcome.objective = trial.objective;
    out.outcome.rung_scores = trial.rung_scores;
    out.outcome.out_of_room = cli::ended_for_room(trial.failure);
    return out;
}

// The trials of an older study. Two of them repeat the point of another one.
std::vector<Finished> old_trials(const Setup& setup, const study::TrialLayout& layout,
                                 const pfh::Pruner& pruner) {
    pfh::RandomSampler random(setup.space, 5);
    const auto points = setup.space.finite_cardinality();
    std::vector<Finished> out;
    for (std::uint64_t id = 0; id < setup.old_trials; ++id) {
        const auto place = id == 9 || id == 19 ? id - 1 : id;
        auto candidate = points ? setup.space.candidate_at(place * 7 % *points) : *random.next();
        candidate.id = id;
        out.push_back(run(layout, pruner, candidate, study::Reals(2)));
    }
    return out;
}

// ---- one part ----

// A sampler whose state was written by another numeric build.
class Inexact final : public study::Proposer {
public:
    explicit Inexact(const pfh::SearchSpace& space) : space_(space) {}

    std::optional<pfh::Candidate> next(std::uint64_t id) override {
        return space_.candidate_at(id % 120, id);
    }
    detail::Json state() const override { return {}; }
    bool restore(const detail::Json&) override { return false; }

private:
    const pfh::SearchSpace& space_;
};

struct Wish {
    std::uint64_t trials = 0;
    std::size_t workers = 1;
    std::uint64_t commit_every = 1000000;  // finished trials
    std::uint64_t patience = 0;
    bool fail_fast = false;
    std::uint64_t best_rows = 0;
};

// These tests end a process and never the computer. So nothing has to reach the disk.
study::Probe quick(study::Probe probe) {
    probe.sync = false;
    return probe;
}

class Maker final {
public:
    Maker(const Setup& setup, const Path& folder, const Wish& wish, study::Probe probe = {})
        : setup_(setup), wish_(wish), writer_(folder, false, quick(std::move(probe))),
          numbers_(setup.space),
          pruner_(setup.pruner, {0.25, 0.5}, 3, setup.course.minimize) {
        if (!writer_.study())
            writer_.commit(new_study(setup));
        make_proposer();
        study::Part part;
        part.trials = wish.trials;
        part.patience = wish.patience;
        part.fail_fast = wish.fail_fast;
        part.best_rows = wish.best_rows;
        session_.emplace(writer_, numbers_, setup.course, part, *proposer_, pruner_, tried_);
        if (setup.old_trials != 0 && !writer_.study()->state)
            take_over();
    }

    study::Session& session() { return *session_; }
    const study::TrialLayout& layout() const { return writer_.study()->layout; }
    bool keeps_all_points() const { return all_points_; }

    // Runs one trial that the session has handed out.
    void finish(const study::Session::Work& work) {
        const auto done = run(layout(), pruner_, work.candidate, *work.cuts);
        session_->finish(done.trial, done.outcome);
    }

    // Runs the part. Several trials run at a time, and they finish in an order of their own.
    void work() {
        std::mt19937_64 order(writer_.study()->trials * 1000 + wish_.trials);
        std::vector<study::Session::Work> running;
        for (;;) {
            while (running.size() < wish_.workers) {
                auto next = session_->next();
                if (!next)
                    break;
                running.push_back(std::move(*next));
            }
            if (running.empty())
                return;
            const auto place = static_cast<std::ptrdiff_t>(order() % running.size());
            finish(running[static_cast<std::size_t>(place)]);
            running.erase(running.begin() + place);
            if (session_->trials_here() % wish_.commit_every == 0)
                commit(false);
        }
    }

    // Commits, joins what is due and commits that too.
    void commit(bool last) {
        study::commit_part(*session_, writer_, tried_.get(), last, true,
                           [](const study::Study&, const study::FileChanges&) {});
    }

private:
    void make_proposer() {
        const auto& space = setup_.space;
        const auto& points = numbers_.size();
        const bool old = setup_.old_trials != 0;
        const bool countable = points && *points <= study::kMostPointsAsBits;
        const auto keep = [&](bool all) {
            all_points_ = all;
            if (all || old)
                tried_ = std::make_shared<study::TriedPoints>(points, all);
        };
        switch (setup_.sampler) {
        case Sampler::kGrid:
            keep(false);
            proposer_ = std::make_unique<study::GridPoints>(space, tried_);
            break;
        case Sampler::kById:
            keep(countable);
            proposer_ = std::make_unique<study::PointsById>(
                [&space, points](std::uint64_t id) -> std::optional<pfh::Candidate> {
                    return space.candidate_at(id % *points * 7 % *points, id);
                });
            break;
        case Sampler::kRandom:
            keep(countable);
            proposer_ = std::make_unique<study::RandomPoints>(
                space, pfh::continuation_seed(17, setup_.old_trials), numbers_, tried_);
            break;
        case Sampler::kTpe: {
            keep(countable || !setup_.twice);
            pfh::TpeSamplerConfig config;
            config.history_switch = 24;
            config.bad_reservoir_size = 8;
            config.max_threads = 1;
            tpe_ = std::make_unique<pfh::TpeSampler>(
                space, 17,
                setup_.course.minimize ? pfh::ObjectiveDirection::Minimize
                                       : pfh::ObjectiveDirection::Maximize,
                0, config,
                setup_.twice ? pfh::CandidatePolicy::SamplerDefault
                             : pfh::CandidatePolicy::WithoutReplacement);
            if (!setup_.twice)
                tpe_->reserve_in(tried_);
            proposer_ = std::make_unique<study::TpePoints>(*tpe_);
            break;
        }
        case Sampler::kInexact:
            proposer_ = std::make_unique<Inexact>(space);
            break;
        }
    }

    void take_over() {
        std::vector<pfh::WarmStartObservation> observations;
        for (const auto& old : old_trials(setup_, layout(), pruner_)) {
            session_->take_over(old.trial, old.outcome);
            observations.push_back(
                {old.trial.candidate,
                 old.outcome.feasible ? old.outcome.finite_objective() : std::nullopt});
            if (observations.size() % 25 == 0)
                session_->flush();
        }
        session_->flush();
        if (tpe_)
            tpe_->warm_start(observations);
    }

    const Setup& setup_;
    const Wish wish_;
    study::StudyWriter writer_;
    study::PointNumbers numbers_;
    pfh::Pruner pruner_;
    bool all_points_ = false;
    std::shared_ptr<study::TriedPoints> tried_;
    std::unique_ptr<pfh::TpeSampler> tpe_;
    std::unique_ptr<study::Proposer> proposer_;
    std::optional<study::Session> session_;
};

// What a part tells its user.
struct Told {
    std::uint64_t trials = 0;
    std::uint64_t first_id = 0;
    detail::EarlyStopSnapshot stops;
    bool no_point_left = false;
    bool no_id_left = false;
    std::optional<std::uint64_t> inexact_from;
};

Told make(const Setup& setup, const Path& folder, const Wish& wish, study::Probe probe = {}) {
    Maker maker(setup, folder, wish, std::move(probe));
    maker.work();
    const auto& session = maker.session();
    Told out;
    out.trials = session.trials_here();
    out.first_id = session.first_id();
    out.stops = session.stops();
    out.no_point_left = session.no_point_left();
    out.no_id_left = session.no_id_left();
    out.inexact_from = session.inexact_from();
    maker.commit(true);
    return out;
}

// Works in a process of its own, which is killed in front of step number `last` of its commits,
// if it makes so many.
template <class Work>
void killed_at(std::uint64_t last, Work work) {
    const auto child = ::fork();
    require(child >= 0, "cannot start a process");
    if (child == 0) {
        std::uint64_t steps = 0;
        study::Probe probe;
        probe.step = [&](const char*) {
            if (++steps == last)
                ::kill(::getpid(), SIGKILL);
        };
        try {
            work(probe);
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            ::_exit(1);
        }
        ::_exit(0);
    }
    int status = 0;
    require(::waitpid(child, &status, 0) == child, "cannot wait for a process");
    require(WIFEXITED(status) ? WEXITSTATUS(status) == 0 : WTERMSIG(status) == SIGKILL,
            "a part that is going to be killed fails");
}

// ---- what stands in the folder ----

std::string line(const study::TrialLayout& layout, const study::RowBlock& block, std::size_t row) {
    return cli::render_trial(study::trial_at<cli::TrialRecord>(layout, block, row)) + '\n';
}

// All rows as the run prints them, and the state without its name.
struct Content {
    std::string rows;
    std::string state;
};

Content content(const Path& folder) {
    const auto found = study::read_study(folder);
    require(study::check_files(folder, found, false).missing.empty(), "a file is missing");
    Content out;
    study::each_row(folder, 0, kLastNumber,
                    [&](const auto& layout, const auto& block, std::size_t row) {
                        out.rows += line(layout, block, row);
                    });
    out.state = read(folder / found.state->name);
    return out;
}

// How many trials this study has made itself. The older one is taken over with the first state.
std::uint64_t own_trials(const Setup& setup, const Path& folder) {
    if (!std::filesystem::exists(folder / "study.json"))
        return 0;
    const auto found = study::read_study(folder);
    return found.state ? found.trials - setup.old_trials : 0;
}

constexpr std::uint64_t kTrials = 130;

// Makes the rest of a study in parts of these lengths, over and over.
void make_rest(const Setup& setup, const Path& folder, std::uint64_t trials,
               const std::vector<std::uint64_t>& parts) {
    for (std::size_t part = 0;; ++part) {
        const auto done = own_trials(setup, folder);
        const auto wanted = std::min(trials - done, parts[part % parts.size()]);
        if (wanted == 0)
            return;
        const auto told = make(setup, folder, {wanted, 1 + part % 4, 11});
        require(own_trials(setup, folder) == done + told.trials, "a part counts other trials");
        if (told.trials < wanted) {
            require(told.no_point_left, "a part has fewer trials than it was asked for");
            return;
        }
    }
}

// Starts a study that is killed at some moment, and makes the rest.
void make_with_a_kill(const Setup& setup, const Path& folder, std::uint64_t last) {
    killed_at(last, [&](const study::Probe& probe) {
        make(setup, folder, {kTrials, 3, 5}, probe);
    });
    make_rest(setup, folder, kTrials, {41, 2});
}

std::vector<cli::TrialRecord> all_trials(const Path& folder) {
    std::vector<cli::TrialRecord> out;
    study::each_row(folder, 0, kLastNumber,
                    [&](const auto& layout, const auto& block, std::size_t row) {
                        out.push_back(study::trial_at<cli::TrialRecord>(layout, block, row));
                    });
    return out;
}

// The trials that can be the best one, in their order from the best one on.
std::vector<std::string> ranked(const std::vector<cli::TrialRecord>& trials, bool minimize) {
    std::map<study::BestRows::Place, std::string, study::BestRows::Better> places(
        study::BestRows::Better{minimize});
    for (const auto& trial : trials)
        if (trial.status == "ok" && trial.feasible)
            places.emplace(study::BestRows::Place{*trial.objective, trial.trial_id},
                           cli::render_trial(trial) + '\n');
    std::vector<std::string> out;
    for (const auto& place : places)
        out.push_back(place.second);
    return out;
}

std::vector<std::string> best_rows(Maker& maker) {
    const study::RowTable table(maker.layout().columns());
    study::RowBlock block(table);
    std::vector<std::string> out;
    for (const auto& entry : maker.session().best().rows()) {
        block.clear();
        entry.second.append_to(block);
        out.push_back(line(maker.layout(), block, 0));
    }
    return out;
}

// The totals that the state carries are those of all rows.
void totals_are_those_of_the_rows(const Setup& setup, const Path& folder) {
    Maker maker(setup, folder, {});
    const auto& session = maker.session();
    const auto trials = all_trials(folder);
    bool coverage = true;
    std::map<std::string, std::uint64_t> by_status;
    std::set<std::string> points;
    std::vector<std::uint64_t> lacked_room;
    for (const auto& trial : trials) {
        ++by_status[trial.status];
        if (cli::ended_for_room(trial.failure))
            lacked_room.push_back(trial.trial_id);
        coverage = coverage && (trial.status == "ok" || trial.status == "constraint_violation");
        points.insert(detail::candidate_key(trial.candidate));
    }
    require(session.trials() == trials.size() && session.by_status() == by_status &&
                session.objective_coverage() == coverage,
            setup.name + ": the counts aren't those of the rows");
    const auto without_room = session.out_of_room();
    require(without_room.trials == lacked_room.size(),
            setup.name + ": another number of trials without room");
    lacked_room.resize(std::min(lacked_room.size(), study::OutOfRoom::kMostIds));
    require(without_room.ids == lacked_room, setup.name + ": other trials without room");
    if (maker.keeps_all_points())
        require(session.different_points() == points.size(),
                setup.name + ": another number of different points");
    auto best = ranked(trials, setup.course.minimize);
    best.resize(std::min<std::size_t>(study::Session::kBestRows, best.size()));
    require(best_rows(maker) == best, setup.name + ": the best rows are others");
}

// ---- the tests ----

// However a study is cut into parts, and wherever it is killed: the same trials with the same
// results in the same order, and the same state, byte for byte.
void parts_make_the_same_study(const Path& root) {
    using pfh::PrunerKind;
    const std::vector<Setup> setups{
        {"grid", Sampler::kGrid, small_space(), {4, 0}, PrunerKind::Median},
        {"grid after an older study", Sampler::kGrid, small_space(), {3, 1}, PrunerKind::None, 40},
        {"points by id", Sampler::kById, small_space(), {4, 1}, PrunerKind::Halving},
        {"random", Sampler::kRandom, endless_space(), {5, 1, false, true}, PrunerKind::Halving},
        {"random after an older study without an end", Sampler::kRandom, endless_space(), {4, 0},
         PrunerKind::None, 40},
        {"random with few points left", Sampler::kRandom, small_space(), {2, 0}, PrunerKind::None,
         118},
        {"tpe one by one", Sampler::kTpe, endless_space(), {1, 0}},
        {"tpe in batches", Sampler::kTpe, endless_space(), {4, 1, false, true},
         PrunerKind::Median},
        {"tpe in a small space", Sampler::kTpe, small_space(), {2, 1}},
        {"tpe after an older study", Sampler::kTpe, endless_space(), {4, 0}, PrunerKind::None, 40},
        {"tpe without a point twice", Sampler::kTpe, small_space(), {4, 1}, PrunerKind::None, 0,
         false},
        {"tpe without a point twice in a large space", Sampler::kTpe, large_space(), {3, 0},
         PrunerKind::Halving, 0, false},
        {"tpe without a point of an older study", Sampler::kTpe, large_space(), {4, 1},
         PrunerKind::None, 40, false}};
    std::mt19937_64 random(20261223);
    for (const auto& setup : setups) {
        const auto parts = [&](std::uint64_t trials, const std::vector<std::uint64_t>& lengths) {
            const auto folder = fresh(root / "parts");
            make_rest(setup, folder, trials, lengths);
            return content(folder);
        };
        const auto compare = [&](const Content& whole, const Content& other,
                                 const std::string& how) {
            require(whole.rows == other.rows, setup.name + ", " + how + ": other trials");
            require(whole.state == other.state, setup.name + ", " + how + ": another state");
        };
        const auto whole = parts(kTrials, {kTrials});
        compare(whole, parts(kTrials, {3, 7}), "parts of 3 and 7");
        compare(whole, parts(kTrials, {64, 1, 40}), "parts of 64, 1 and 40");
        compare(parts(30, {30}), parts(30, {1}), "parts of one trial");
        // Four trials at a time finish in an order of their own, from the first one on.
        for (const std::uint64_t first : {7, 23, 41, 64}) {
            const auto shuffled = fresh(root / "shuffled");
            make(setup, shuffled, {first, 4, 11});
            make_rest(setup, shuffled, kTrials, {41, 2});
            compare(whole, content(shuffled), "four at a time, first " + std::to_string(first));
        }
        const auto folder = root / "killed";
        for (int kill = 0; kill < 4; ++kill) {
            const auto last = 1 + random() % 450;
            make_with_a_kill(setup, fresh(folder), last);
            compare(whole, content(folder), "a kill in front of step " + std::to_string(last));
        }
        totals_are_those_of_the_rows(setup, folder);
    }
}

// When rolling, the order in which trials finish decides what comes next. So two studies differ,
// but none loses a trial or makes one twice, wherever it is killed.
void rolling_loses_nothing(const Path& root) {
    const std::vector<Setup> setups{
        {"random, rolling", Sampler::kRandom, small_space(), {1, 0, true}},
        {"tpe, rolling", Sampler::kTpe, large_space(), {1, 0, true}, pfh::PrunerKind::None, 0,
         false}};
    std::mt19937_64 random(20261224);
    for (const auto& setup : setups)
        for (int kill = 0; kill < 5; ++kill) {
            const auto folder = fresh(root / "rolling");
            make_with_a_kill(setup, folder, 1 + random() % 450);
            std::uint64_t next_id = 0;
            std::set<std::string> points;
            const auto layout = study::read_study(folder).layout;
            const pfh::Pruner pruner(pfh::PrunerKind::None, {}, 2, false);
            for (const auto& trial : all_trials(folder)) {
                require(trial.trial_id == next_id++, setup.name + ": a trial is lost or twice");
                require(cli::render_trial(run(layout, pruner, trial.candidate, {}).trial) ==
                            cli::render_trial(trial),
                        setup.name + ": a trial has the results of another one");
                points.insert(detail::candidate_key(trial.candidate));
            }
            require(next_id == kTrials, setup.name + ": trials are missing at the end");
            require(setup.twice || points.size() == kTrials, setup.name + ": a point comes twice");
            totals_are_those_of_the_rows(setup, folder);
        }
}

// The patience is counted over all parts. A stop is reported once, also if the part that found it
// was killed, and then the study goes on.
void a_stop_is_reported_once(const Path& root) {
    const Setup setup{"stops", Sampler::kById, small_space(), {1, 0}};
    // A part whose user is told nothing. If it ends with its last trial, not even the sampler
    // has learned of that one.
    const auto killed_part = [&](const Path& folder, const Wish& wish) {
        Maker maker(setup, folder, wish);
        maker.work();
        maker.commit(false);
    };

    const Wish patient{1000, 1, 1000, 25};
    const auto whole = fresh(root / "whole");
    const auto stop = make(setup, whole, patient).stops.trigger_trial_id;
    require(stop && *stop >= 25 && *stop < 200, "the patience isn't used up");
    const auto goes_on = [&](const Path& folder) {
        const auto later = make(setup, folder, {10, 1, 1000, 25});
        require(later.trials == 10 && !later.stops.trigger_trial_id && later.first_id == *stop + 1,
                "after a stop the study doesn't go on");
    };

    const auto parts = fresh(root / "parts");
    std::optional<std::uint64_t> found;
    while (!found)
        found = make(setup, parts, {7, 1, 1000, 25}).stops.trigger_trial_id;
    require(found == stop && content(parts).rows == content(whole).rows,
            "in parts the patience is used up by another trial");
    goes_on(whole);
    goes_on(parts);
    for (const auto trials : {patient.trials, *stop + 1}) {
        const auto killed = fresh(root / "killed");
        killed_part(killed, {trials, 1, 1000, 25});
        const auto told = make(setup, killed, patient);
        require(told.trials == 0 && told.stops.trigger_trial_id == stop,
                "a stop isn't reported after a kill");
        goes_on(killed);
    }

    // The same for the first failed trial of every part.
    const auto all = fresh(root / "all");
    make(setup, all, {kTrials});
    std::vector<std::uint64_t> failed;
    for (const auto& trial : all_trials(all))
        if (cli::failed_trial(trial))
            failed.push_back(trial.trial_id);
    const auto failing = fresh(root / "failing");
    const Wish fast{1000, 1, 1000, 0, true};
    std::uint64_t next_id = 0;
    for (std::size_t part = 0; part < 4; ++part) {
        if (part == 1)
            killed_part(failing, fast);
        else if (part == 2)
            killed_part(failing, {failed.at(part) + 1 - next_id, 1, 1000, 0, true});
        const auto told = make(setup, failing, fast);
        require(told.stops.failed_trial_id == failed.at(part) &&
                    (told.trials == 0) == (part == 1 || part == 2),
                "a failed trial isn't reported, or it is twice");
        next_id = failed.at(part) + 1;
    }
}

// A later part may ask for more of the best rows than the study has kept. It gets more, but only
// as far as no better trial is missing between them.
void more_best_rows(const Path& root) {
    const Setup setup{"best rows", Sampler::kRandom, endless_space(), {1, 0}};
    const auto folder = fresh(root / "best");
    make(setup, folder, {300});
    Wish more{300};
    more.best_rows = 1000;
    for (int part = 0; part < 2; ++part) {
        Maker maker(setup, folder, more);
        maker.work();
        maker.commit(true);
        const auto found = best_rows(maker);
        auto expected = ranked(all_trials(folder), false);
        require(found.size() > study::Session::kBestRows && found.size() < expected.size(),
                std::to_string(found.size()) + " best rows of " + std::to_string(expected.size()));
        expected.resize(found.size());
        require(found == expected, "a better row is missing between the best ones");
    }
}

// Rows behind a trial that takes very long wait in the state, but not without a limit.
void a_trial_that_takes_very_long(const Path& root) {
    const Setup setup{"slow", Sampler::kById, small_space(), {1, 0, true}};
    const auto folder = fresh(root / "slow");
    std::uint64_t finished = 0;
    {
        Maker maker(setup, folder, {1000000});
        const auto slow = maker.session().next();
        require(slow && slow->candidate.id == 0, "the first trial has another id");
        for (; const auto next = maker.session().next(); ++finished)
            maker.finish(*next);
        maker.commit(false);
    }
    require(finished == 16384, std::to_string(finished) + " rows wait");
    require(study::read_study(folder).next_id == 0, "a row behind a gap stands in a file");
    require(make(setup, folder, {3}).first_id == 0, "the slow trial isn't run first");
    const auto found = study::read_study(folder);
    require(found.next_id == finished + 3 && found.trials == finished + 3,
            "rows that waited are lost");
    totals_are_those_of_the_rows(setup, folder);
}

// Somebody who keeps the files elsewhere can take one away while a join reads the others. Then that
// join is left out and the part goes on. Once the files are back, a later part makes it.
void files_that_go_away(const Path& root) {
    const Setup setup{"files that go away", Sampler::kTpe, large_space(), {4, 0},
                      pfh::PrunerKind::None, 0, false};
    const auto folder = fresh(root / "folder");
    const auto store = fresh(root / "store");
    int opened = 0;
    study::Probe probe;
    // The first join opens sixteen files, and the newest one last.
    probe.step = [&](const char* step) {
        if (std::string(step) != "open" || ++opened != 3)
            return;
        for (const std::string kind : {"rows-", "tried-"}) {
            std::pair<std::uint64_t, Path> newest;
            for (const auto& item : std::filesystem::directory_iterator(folder)) {
                const auto own = study::own_name(item.path().filename().string());
                if (own && item.path().filename().string().rfind(kind, 0) == 0)
                    newest = std::max(newest, {own->second, item.path()});
            }
            std::filesystem::rename(newest.second, store / newest.second.filename());
        }
    };
    make(setup, folder, {kTrials, 3, 2}, probe);
    const auto found = study::read_study(folder);
    require(found.trials == kTrials && found.rows.size() > 16 && found.tried.size() > 16,
            "a join was made without one of its files");
    std::size_t taken = 0;
    for (const auto& item : std::filesystem::directory_iterator(store)) {
        std::filesystem::rename(item.path(), folder / item.path().filename());
        ++taken;
    }
    require(taken == 2, std::to_string(taken) + " files went away");
    for (const auto& item : std::filesystem::directory_iterator(folder))
        require(item.path().extension() != ".tmp", "a join that was left out leaves a file");

    const auto whole = fresh(root / "whole");
    make(setup, whole, {kTrials});
    for (const auto& each : {folder, whole})
        make(setup, each, {10});
    require(study::read_study(folder).rows.size() < 16, "no later part makes the join");
    const auto wanted = content(whole);
    const auto got = content(folder);
    require(got.rows == wanted.rows && got.state == wanted.state,
            "files that went away change the study");
}

void the_last_ids(const Path& root) {
    const Setup setup{"ids", Sampler::kById, small_space(), {4, 0}, pfh::PrunerKind::None, 0,
                      true, kLastNumber - 3};
    const auto folder = fresh(root / "ids");
    const auto last = make(setup, folder, {10, 2});
    require(last.trials == 3 && last.no_id_left && study::read_study(folder).next_id == kLastNumber,
            "the last ids aren't used up");
    const auto behind = make(setup, folder, {10, 2});
    require(behind.trials == 0 && behind.no_id_left, "there is a trial behind the last id");
}

// Once another numeric build has gone on with a study, it says so for good.
void where_a_study_stops_being_exact(const Path& root) {
    const Setup setup{"inexact", Sampler::kInexact, small_space(), {4, 0}};
    const auto folder = fresh(root / "inexact");
    require(!make(setup, folder, {5}).inexact_from, "a new study isn't exact");
    for (int part = 0; part < 2; ++part)
        require(make(setup, folder, {5}).inexact_from == std::uint64_t{5},
                "the first inexact trial isn't named");
}

// What the state keeps for the closing words is the same in whatever order the trials finish.
void the_first_to_finish_leaves_no_trace(const Path&) {
    struct Trial {
        std::int64_t length;
        std::optional<double> score;
        int trades;
    };
    const std::vector<std::pair<std::string, std::vector<Trial>>> studies{
        {"other scores", {{1, 2.0, 1}, {2, 3.0, 1}, {3, 4.0, 1}}},
        {"two of the same score", {{1, 2.0, 1}, {2, 2.0, 1}, {3, 3.0, 1}}},
        {"the same score", {{1, 2.0, 1}, {2, 2.0, 0}, {3, 2.0, 1}}},
        {"one setting", {{1, 2.0, 1}, {1, 2.0, 1}, {1, 2.0, 1}}},
        {"a zero with a sign", {{1, -0.0, 1}, {1, 0.0, 1}, {1, 0.0, 1}}},
        {"no trades", {{1, 2.0, 0}, {2, 3.0, 0}, {3, 4.0, 0}}},
        {"one without a score", {{1, std::nullopt, 0}, {2, 2.0, 0}, {3, 2.0, 0}}}};
    for (const auto& [name, trials] : studies) {
        std::vector<std::size_t> order{0, 1, 2};
        std::optional<std::string> wanted;
        do {
            cli::SearchSummary summary, saved;
            for (std::size_t many = 0; many < order.size(); ++many) {
                const auto& trial = trials[order[many]];
                pfh::Candidate candidate;
                candidate.values["length"] = trial.length;
                for (auto* one : {&summary, &saved})
                    one->observe(candidate, trial.score, trial.trades);
                // One of the two is saved after each trial, and goes on from there.
                const auto note = saved.note(many + 1);
                saved = {};
                saved.restore(&note, many + 1);
            }
            const auto got = detail::dump_json(summary.note(trials.size()));
            require(got == detail::dump_json(saved.note(trials.size())),
                    name + ": a study that goes on remembers something else");
            require(got == wanted.value_or(got), name + ": the first to finish shows");
            wanted = got;
        } while (std::next_permutation(order.begin(), order.end()));
    }
}

// A later version may write its state in another form. That isn't a damaged file.
void a_state_of_a_later_format(const Path& root) {
    const Setup setup{"a later format", Sampler::kGrid, small_space(), {4, 0}};
    const auto folder = fresh(root / "later");
    make(setup, folder, {5});
    {
        study::StudyWriter writer(folder, false, quick({}));
        auto next = *writer.study();
        auto text = read(folder / next.state->name);
        text.replace(text.find("/v1"), 3, "/v2");
        next.state = writer.write_state(next.next_id, text);
        writer.commit(std::move(next));
    }
    std::string code;
    try {
        make(setup, folder, {5});
    } catch (const pfh::HpoError& error) {
        code = error.code();
    }
    require(code == "hpo_study_format_unsupported",
            "the state of a later version gives the code " + code);
}

}  // namespace

int main(int argc, char** argv) {
    const std::pair<const char*, void (*)(const Path&)> tests[] = {
        {"parts make the same study", parts_make_the_same_study},
        {"rolling loses nothing", rolling_loses_nothing},
        {"a stop is reported once", a_stop_is_reported_once},
        {"more best rows", more_best_rows},
        {"a trial that takes very long", a_trial_that_takes_very_long},
        {"files that go away", files_that_go_away},
        {"the last ids", the_last_ids},
        {"where a study stops being exact", where_a_study_stops_being_exact},
        {"the first to finish leaves no trace", the_first_to_finish_leaves_no_trace},
        {"a state of a later format", a_state_of_a_later_format}};
    if (argc != 2) {
        std::cerr << "usage: test_study_session FOLDER\n";
        return 1;
    }
    bool right = true;
    int number = 0;
    for (const auto& [name, test] : tests) {
        try {
            test(fresh(Path(argv[1]) / std::to_string(++number)));
            std::cerr << "right: " << name << '\n';
        } catch (const std::exception& error) {
            std::cerr << "WRONG: " << name << ": " << error.what() << '\n';
            right = false;
        }
    }
    return right ? 0 : 1;
}
