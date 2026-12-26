// Makes the folder of a study that has as many trials as somebody asks for, without running a
// strategy: the trials are made up, and the runner's own code takes them in. With the same command
// line the runner goes on with the study. README.md says what is measured with such folders.

#define main pineforge_hpo_native_entry
#include "../../src/cli/main.cpp"
#undef main

#include <numeric>

namespace {

namespace cli = pineforge::hpo::cli;
namespace detail = pineforge::hpo::detail;
namespace study = pineforge::hpo::study;

// The last trials lie in sixteen files that are due to be joined. So a join has the same work
// behind a million trials as behind a hundred million.
constexpr std::uint64_t kLooseTrials = 1'000'000;
constexpr std::uint64_t kLooseFiles = 16;
// All trials in front of them lie in files that no join takes any more, as in a study that has come
// so far by itself.
constexpr std::uint64_t kFinalBytes = study::kClassBegins[study::kLastJoinedClass];
// TPE learns so many of the last trials. Behind its switch it looks at fewer.
constexpr std::uint64_t kLearnedTrials = 4'000;

// Points in an order that nobody could guess. A space that can be counted gives each of its points
// once before one comes again.
class MadeUpPoints final {
public:
    MadeUpPoints(const pfh::SearchSpace& space, const std::optional<std::uint64_t>& size)
        : space_(space), size_(size), random_(space, 1) {
        if (!size_)
            return;
        // Steps of the golden section reach all parts of the space from the beginning on.
        step_ = static_cast<std::uint64_t>(static_cast<double>(*size_) * 0.6180339887498949);
        while (std::gcd(step_, *size_) != 1)
            ++step_;
    }

    pfh::Candidate next(std::uint64_t id) {
        if (size_) {
            const auto rest = *size_ - step_;
            place_ = place_ < rest ? place_ + step_ : place_ - rest;
            return space_.candidate_at(place_, id);
        }
        auto point = *random_.next();
        point.id = id;
        return point;
    }

private:
    const pfh::SearchSpace& space_;
    const std::optional<std::uint64_t> size_;
    pfh::RandomSampler random_;
    std::uint64_t step_ = 0;
    std::uint64_t place_ = 0;
};

// The last trials, as TPE learns them.
class MadeUpTrials final : public pfh::WarmStartSource {
public:
    MadeUpTrials(const pfh::SearchSpace& space, std::vector<pfh::WarmStartObservation> trials)
        : space_(space), trials_(std::move(trials)) {}

    std::uint64_t size() const noexcept override { return trials_.size(); }
    std::uint64_t id(std::uint64_t row) const override { return trials_.at(row).candidate.id; }
    pfh::ParameterValue parameter(std::uint64_t row, std::size_t dimension) const override {
        const std::string name(pfh::dimension_name(space_.dimensions().at(dimension)));
        return trials_.at(row).candidate.values.at(name);
    }
    std::optional<double> objective(std::uint64_t row) const override {
        return trials_.at(row).objective;
    }

private:
    const pfh::SearchSpace& space_;
    const std::vector<pfh::WarmStartObservation> trials_;
};

// A finished trial as the runner makes it, with numbers that nobody has counted.
cli::TrialRecord made_up_trial(const pfh::Candidate& point, const cli::Options& options,
                               const study::TrialLayout& layout) {
    auto trial = cli::make_trial_record(point, options);
    const auto chance = ((point.id + 1) * 0x9e3779b97f4a7c15ULL) >> 32;
    trial.total_trades = static_cast<int>(chance % 400);
    trial.net_profit = (static_cast<double>(chance >> 9) - 4'194'304.0) / 100.0;
    trial.objective = trial.net_profit;
    trial.feasible = trial.total_trades >= 10;
    trial.status = trial.feasible ? "ok" : "constraint_violation";
    for (auto& value : trial.constraint_values)
        value = trial.total_trades - 10.0;
    for (const auto& metric : layout.metrics)
        trial.metrics[metric.name] = trial.net_profit / (trial.total_trades + 1);
    trial.input_bars_processed = 5000;
    trial.script_bars_processed = 1000;
    trial.input_tf_seconds = 60;
    trial.script_tf_seconds = 300;
    trial.script_tf_ratio = 5;
    trial.needs_aggregation = true;
    return trial;
}

// Hands all trials to the session, and cuts them into files. Gives the last ones back.
std::vector<pfh::WarmStartObservation> hand_over(study::Session& session,
                                                 const cli::PreparedStudy& prepared,
                                                 const study::TrialLayout& layout,
                                                 std::uint64_t trials, std::uint64_t front) {
    MadeUpPoints points(prepared.space, prepared.finite_cardinality);
    const auto loose = std::max<std::uint64_t>(1, (trials - front) / kLooseFiles);
    std::vector<pfh::WarmStartObservation> last;
    std::uint64_t in_file = 0;
    for (std::uint64_t id = 0; id < trials; ++id) {
        const auto trial = made_up_trial(points.next(id), prepared.options, layout);
        const auto outcome = cli::trial_outcome(trial);
        session.take_over(trial, outcome);
        if (trials - id <= kLearnedTrials)
            last.push_back({trial.candidate, outcome.feasible ? outcome.objective : std::nullopt});

        ++in_file;
        const auto done = id + 1;
        const auto bytes = session.waiting_bytes();
        // The last file of the front takes what would be too little for one more.
        const bool full = done < front
            ? bytes >= kFinalBytes && (front - done) * (bytes / in_file) >= kFinalBytes
            : (done - front) % loose == 0;
        if (full) {
            session.flush();
            in_file = 0;
        }
    }
    session.flush();
    return last;
}

// Which files with sorted points of the front have to become one, so that no join takes them any
// more. They have fewer bytes than the rows of the same trials.
std::vector<study::JoinRange> point_ranges(const study::Study& made, std::uint64_t front) {
    std::vector<study::JoinRange> ranges;
    study::JoinRange open;
    for (const auto& entry : made.tried) {
        if (entry.bits() || entry.last_id >= front)
            break;
        ++open.end;
        open.bytes += entry.bytes;
        if (open.bytes < kFinalBytes)
            continue;
        ranges.push_back(open);
        open = {open.end, open.end, 0};
    }
    if (open.bytes != 0) {
        if (ranges.empty())
            ranges.push_back(open);
        else
            ranges.back().end = open.end;
    }
    return ranges;
}

void make_study(std::uint64_t trials, cli::Options given) {
    if (given.study_dir.empty())
        throw std::invalid_argument("the command line has no --study-dir");
    const auto folder = cli::open_study_folder(given);
    if (folder->study())
        throw std::invalid_argument("there is a study in the folder already");
    const auto prepared = cli::prepare(std::move(given));
    const auto& options = prepared.options;
    const auto& size = prepared.finite_cardinality;
    if (options.candidate_policy != pfh::CandidatePolicy::SamplerDefault && size && *size < trials)
        throw std::invalid_argument("the search space has fewer points than that");

    // The trials come in as those of an older study do. So for now the study's own ones begin
    // behind them.
    study::begin_part(prepared, *folder, [](const study::Study&, const study::FileChanges&) {});
    auto begun = *folder->study();
    begun.first_id = trials;
    folder->commit(std::move(begun));

    const auto layout = folder->study()->layout;
    study::Points points(prepared, *folder->study());
    auto pruner = prepared.pruner;
    study::Part part;
    part.show = [&](const study::RowBlock& block, std::size_t row) {
        auto trial = study::trial_at<cli::TrialRecord>(layout, block, row);
        trial.row_space = cli::RowSpace::kNone;
        return detail::parse_json(cli::render_trial(trial));
    };
    const auto front = trials - std::min(trials, kLooseTrials);
    {
        study::Session session(
            *folder, points.numbers(),
            {options.batch_size ? options.batch_size : options.workers, options.batch_lag,
             options.schedule == "rolling", options.direction == cli::Direction::kMinimize},
            part, points.proposer(), pruner, points.tried());
        auto last = hand_over(session, prepared, layout, trials, front);
        // Only TPE does.
        points.learn(std::make_shared<MadeUpTrials>(prepared.space, std::move(last)));
        session.commit(true);
    }

    // From here on it is a study whose trials were all made in this folder.
    auto made = *folder->study();
    const auto ranges = point_ranges(made, front);
    for (auto range = ranges.rbegin(); range != ranges.rend(); ++range)
        if (range->end - range->begin > 1)
            study::replace_files(made,
                                 study::join_files(folder->folder(), made,
                                                   {study::FileKind::kTried, *range},
                                                   folder->probe()));
    made.first_id = 0;
    folder->commit(std::move(made));
}

}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 3)
            throw std::invalid_argument(
                "usage: pineforge_hpo_fill_study TRIALS run --study-dir DIR ...");
        make_study(study::whole_number(argv[1]), cli::parse_options(argc - 1, argv + 1));
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "pineforge_hpo_fill_study: " << error.what() << '\n';
        return 1;
    }
}
