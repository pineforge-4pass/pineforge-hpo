// A sampler that is stopped again and again against one that isn't. At every stop the state goes
// out and a new sampler takes it in. Both have to propose the same points, bit for bit, and give
// the same state, byte for byte.

#include <pineforge/hpo/error.hpp>
#include <pineforge/hpo/sampler.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace pfh = pineforge::hpo;

namespace {

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

bool same(const pfh::Candidate& left, const pfh::Candidate& right) {
    if (left.id != right.id || left.values != right.values)
        return false;
    for (const auto& [name, value] : left.values)
        if (const auto* real = std::get_if<double>(&value)) {
            const double other = std::get<double>(right.values.at(name));
            if (std::memcmp(real, &other, sizeof(other)) != 0)
                return false;
        }
    return true;
}

bool same(const std::optional<pfh::Candidate>& left, const std::optional<pfh::Candidate>& right) {
    return left && right ? same(*left, *right) : left.has_value() == right.has_value();
}

// A space with every kind of parameter.
pfh::SearchSpace every_kind() {
    return pfh::SearchSpace(std::vector<pfh::Dimension>{
        pfh::IntegerDimension("length", -20, 300), pfh::IntegerDimension("bars", 1, 5000, 1, true),
        pfh::RealDimension("factor", -1.5, 2.5),
        pfh::RealDimension("share", 1e-4, 10.0, std::nullopt, true),
        pfh::RealDimension("step", 0.0, 3.0, 0.1), pfh::BooleanDimension("both_sides"),
        pfh::CategoricalDimension("exit", {std::string("fast"), std::string("slow"),
                                           std::string("a \"quoted\" one\n")})});
}

// 330 points.
pfh::SearchSpace small_space() {
    return pfh::SearchSpace(std::vector<pfh::Dimension>{
        pfh::IntegerDimension("length", 30, 40), pfh::RealDimension("factor", 0.0, 1.0, 0.25),
        pfh::BooleanDimension("both_sides"),
        pfh::CategoricalDimension("exit", {std::int64_t{1}, std::int64_t{2}, std::int64_t{5}})});
}

double score(const pfh::Candidate& candidate) {
    double out = 0.0;
    for (const auto& [name, value] : candidate.values) {
        if (const auto* whole = std::get_if<std::int64_t>(&value))
            out -= std::abs(static_cast<double>(*whole) - 37.0) / 100.0;
        else if (const auto* real = std::get_if<double>(&value))
            out -= std::abs(*real - 0.37);
        else if (const auto* flag = std::get_if<bool>(&value))
            out += *flag ? 0.25 : 0.0;
        else
            out += std::get<std::string>(value) == "slow" ? 0.5 : 0.0;
    }
    return out;
}

class Points final : public pfh::ReservedPoints {
public:
    bool contains(std::uint64_t ordinal) const override {
        ++questions;
        unexpected += expected_.count(ordinal) == 0 ? 1 : 0;
        return points_.count(ordinal) != 0;
    }
    bool insert(std::uint64_t ordinal) override { return points_.insert(ordinal).second; }
    std::uint64_t size() const noexcept override { return points_.size(); }
    void expect(const std::vector<std::uint64_t>& ordinals) const override {
        expected_ = std::set<std::uint64_t>(ordinals.begin(), ordinals.end());
    }

    mutable int questions = 0;
    mutable int unexpected = 0;  // those that nobody had named in front

private:
    std::set<std::uint64_t> points_;
    mutable std::set<std::uint64_t> expected_;
};

struct Settings {
    std::string name;
    pfh::SearchSpace space;
    std::uint64_t trials = 0;
    std::optional<std::uint64_t> history_switch;
    std::uint64_t reservoir = 448;
    pfh::CandidatePolicy policy = pfh::CandidatePolicy::SamplerDefault;
    pfh::ObjectiveDirection direction = pfh::ObjectiveDirection::Maximize;
    std::uint64_t old_trials = 0;  // of an older study

    bool finite() const { return policy != pfh::CandidatePolicy::SamplerDefault; }
};

std::unique_ptr<pfh::TpeSampler> make_sampler(const Settings& settings,
                                              const std::shared_ptr<Points>& points,
                                              std::uint64_t seed = 41) {
    pfh::TpeSamplerConfig config;
    config.history_switch = settings.history_switch;
    config.bad_reservoir_size = settings.reservoir;
    auto out = std::make_unique<pfh::TpeSampler>(settings.space, seed, settings.direction, 0,
                                                 config, settings.policy);
    if (points)
        out->reserve_in(points);
    return out;
}

void tell(pfh::TpeSampler& sampler, const pfh::Candidate& candidate) {
    if (candidate.id % 11 == 3)
        sampler.abandon(candidate.id);
    else
        sampler.tell(candidate.id, score(candidate));
}

// Three samplers take the same course: one keeps its points itself, one is never stopped, and one
// is stopped very often, also while trials are outstanding.
void stopped_against_whole(const Settings& settings) {
    const auto whole_points = settings.finite() ? std::make_shared<Points>() : nullptr;
    const auto points = settings.finite() ? std::make_shared<Points>() : nullptr;
    const auto plain = make_sampler(settings, nullptr);
    const auto whole = make_sampler(settings, whole_points);
    auto stopped = make_sampler(settings, points);
    if (settings.old_trials != 0) {
        std::vector<pfh::WarmStartObservation> old;
        pfh::RandomSampler random(settings.space, 5);
        for (std::uint64_t id = 0; id < settings.old_trials; ++id) {
            const auto candidate = *random.next();
            old.push_back({candidate, id % 7 == 2 ? std::nullopt
                                                  : std::optional<double>(score(candidate))});
        }
        for (auto* sampler : {plain.get(), whole.get(), stopped.get()})
            sampler->warm_start(old);
    }
    const auto stop = [&] {
        const auto state = whole->study_state();
        require(stopped->study_state() == state, settings.name + ": the states differ");
        stopped = make_sampler(settings, points);
        require(stopped->restore_study_state(state),
                settings.name + ": a state of this build isn't exact");
        require(stopped->study_state() == state,
                settings.name + ": a state that was read is written in another way");
        require(stopped->completed() == whole->completed() &&
                    stopped->outstanding() == whole->outstanding() &&
                    stopped->generated() == whole->generated(),
                settings.name + ": a count is lost");
    };

    std::deque<pfh::Candidate> open;
    std::uint64_t asked = 0;
    bool left = true;
    for (std::uint64_t step = 0; left || !open.empty(); ++step) {
        if (step < 4 || step % 7 == 3 || step % 64 == 1)
            stop();
        if (left && open.size() <= step % 6) {
            const auto expected = plain->ask();
            require(same(expected, whole->ask()),
                    settings.name + ": points kept outside change a proposal");
            require(same(expected, stopped->ask()),
                    settings.name + ": a stop changes proposal " + std::to_string(asked));
            left = expected && ++asked < settings.trials;
            if (expected)
                open.push_back(*expected);
            continue;
        }
        if (open.empty())
            continue;
        // Results come back in an order of their own.
        const auto place = static_cast<std::ptrdiff_t>(step * 5 % open.size());
        const auto candidate = open[static_cast<std::size_t>(place)];
        open.erase(open.begin() + place);
        for (auto* sampler : {plain.get(), whole.get(), stopped.get()})
            tell(*sampler, candidate);
    }
    stop();
    if (settings.finite() && settings.trials > 330)
        require(points->size() == 330 && asked + settings.old_trials >= 330,
                settings.name + ": the points didn't run out");
}

void tpe_goes_on() {
    using Policy = pfh::CandidatePolicy;
    using Direction = pfh::ObjectiveDirection;
    const auto maximize = Direction::Maximize;
    const std::vector<Settings> all{
        {"every observation is kept", every_kind(), 200, std::nullopt},
        {"a small reservoir", every_kind(), 400, 32, 16},
        {"the usual reservoir", every_kind(), 750, 100},
        {"smaller is better", every_kind(), 200, 32, 16, Policy::SamplerDefault,
         Direction::Minimize},
        {"after an older study", every_kind(), 200, 32, 16, Policy::SamplerDefault, maximize, 150},
        {"after an older study without a switch", every_kind(), 60, std::nullopt, 448,
         Policy::SamplerDefault, maximize, 50},
        {"no point twice", small_space(), 1000, 32, 16, Policy::WithoutReplacement},
        {"no point twice, without a switch", small_space(), 1000, std::nullopt, 448,
         Policy::WithoutReplacement},
        {"no point of an older study", small_space(), 1000, 32, 16, Policy::WithoutReplacement,
         maximize, 100}};
    for (const auto& settings : all)
        stopped_against_whole(settings);
}

template <class Error, class Work>
bool refused(Work work) {
    try {
        work();
    } catch (const Error& error) {
        return dynamic_cast<const pfh::HpoError*>(&error) != nullptr;
    }
    return false;
}

// Trials with some of them outstanding, and models that rest on observations that have left the
// history.
std::unique_ptr<pfh::TpeSampler> in_the_middle(const Settings& settings) {
    auto out = make_sampler(settings, nullptr);
    std::deque<pfh::Candidate> open;
    for (int trial = 0; trial < 150; ++trial) {
        open.push_back(*out->ask());
        if (open.size() == 4) {
            tell(*out, open.front());
            open.pop_front();
        }
    }
    return out;
}

// A text that isn't a whole state of the same study is refused, and the sampler can still take the
// right one.
void a_wrong_state_is_refused() {
    const Settings settings{"refusals", every_kind(), 0, 32, 16};
    const auto whole = in_the_middle(settings);
    const auto state = whole->study_state();
    const auto fresh = make_sampler(settings, nullptr);
    const auto refuses = [&](pfh::TpeSampler& sampler, const std::string& text) {
        return refused<std::invalid_argument>([&] { sampler.restore_study_state(text); });
    };
    for (std::size_t size = 0; size < state.size(); size += size < 300 ? 1 : 23)
        require(refuses(*fresh, state.substr(0, size)),
                "a state cut at " + std::to_string(size) + " isn't refused");
    require(refuses(*fresh, state + '\n'), "a state with a line more isn't refused");
    require(refuses(*fresh, "x" + state), "a state with a character in front isn't refused");
    auto other = settings;
    other.reservoir = 17;
    require(refuses(*make_sampler(other, nullptr), state), "other settings aren't refused");
    other = settings;
    other.direction = pfh::ObjectiveDirection::Minimize;
    require(refuses(*make_sampler(other, nullptr), state), "another direction isn't refused");
    require(refuses(*make_sampler(settings, nullptr, 42), state), "another seed isn't refused");

    require(fresh->restore_study_state(state) && same(fresh->ask(), whole->ask()),
            "after refusals the right state isn't taken");
    require(refused<std::logic_error>([&] { fresh->restore_study_state(state); }),
            "a sampler that has begun takes a state");
}

// The observations of a state that another numeric build has written are used, but it isn't
// called exact.
void another_numeric_build() {
    const Settings settings{"another build", every_kind(), 0, 32, 16};
    const auto whole = in_the_middle(settings);
    auto state = whole->study_state();
    // It stands in the third line.
    const auto begin = state.find('\n', state.find('\n') + 1) + 1;
    state.replace(begin, state.find('\n', begin) - begin, "\"another build\"");
    const auto next = make_sampler(settings, nullptr);
    require(!next->restore_study_state(state), "the state of another build is called exact");
    require(next->completed() == whole->completed() &&
                next->retained_observations() == whole->retained_observations() &&
                next->outstanding() == whole->outstanding(),
            "observations of another build are lost");
    const auto candidate = next->ask();
    require(candidate && candidate->id == 150, "the ids don't go on");
}

void points_have_to_stand_outside() {
    const Settings settings{"points", small_space(), 0, 32, 16,
                            pfh::CandidatePolicy::WithoutReplacement};
    const auto inside = make_sampler(settings, nullptr);
    require(refused<std::logic_error>([&] { inside->study_state(); }),
            "a state without its points is given");
    inside->ask();
    require(refused<std::logic_error>([&] { inside->reserve_in(std::make_shared<Points>()); }),
            "a sampler that has begun takes a set of points");
    const auto outside = make_sampler(settings, std::make_shared<Points>());
    require(refused<std::logic_error>([&] { outside->reset(); }),
            "a reset forgets points that are kept outside");
}

// A set that lies on a disk can look up many points at the same time, so a proposal names all of
// them before it asks for the first one. Here there is always a free one among them.
void questions_are_named_in_front() {
    const pfh::SearchSpace large(std::vector<pfh::Dimension>{
        pfh::IntegerDimension("length", 1, 1000000), pfh::IntegerDimension("bars", 1, 1000)});
    const Settings settings{"questions", large, 0, 32, 16,
                            pfh::CandidatePolicy::WithoutReplacement};
    const auto points = std::make_shared<Points>();
    const auto sampler = make_sampler(settings, points);
    for (int trial = 0; trial < 60; ++trial)
        tell(*sampler, *sampler->ask());
    require(points->questions != 0 && points->unexpected == 0,
            std::to_string(points->unexpected) + " questions weren't named in front");
}

void random_goes_on() {
    const auto space = every_kind();
    pfh::RandomSampler whole(space, 9);
    pfh::RandomSampler stopped(space, 9);
    // The generator makes 312 numbers at a time, so the stops fall on many places of a round.
    for (int step = 0; step < 1000; ++step) {
        if (step % 7 == 3) {
            const auto state = whole.state();
            require(stopped.state() == state, "the states of the random sampler differ");
            stopped = pfh::RandomSampler(space, 9);
            stopped.restore(state);
        }
        require(same(whole.next(), stopped.next()), "a stop changes a random point");
    }
    auto copy = whole;
    require(same(copy.next(), whole.next()), "a copy stands at another place");

    const auto state = whole.state();
    for (std::size_t size = 0; size < state.size(); size += size < 40 ? 1 : 101)
        require(refused<std::invalid_argument>([&] { copy.restore(state.substr(0, size)); }),
                "a cut state of the random sampler isn't refused");
    require(refused<std::invalid_argument>([&] { copy.restore(state + "1"); }),
            "a longer state of the random sampler isn't refused");
    require(same(copy.next(), whole.next()), "a refused state changes the random sampler");
}

}  // namespace

int main() {
    try {
        tpe_goes_on();
        a_wrong_state_is_refused();
        another_numeric_build();
        points_have_to_stand_outside();
        questions_are_named_in_front();
        random_goes_on();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
