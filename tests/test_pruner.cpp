#include <pineforge/hpo/pruner.hpp>

#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

namespace pfh = pineforge::hpo;

void require(bool condition) {
    if (!condition)
        throw std::runtime_error("pruner regression");
}

int main() {
    pfh::Pruner median(pfh::PrunerKind::Median, {0.25, 0.5}, 2, false);
    require(!median.cuts()[0]);
    median.observe({2.0, 9.0});
    require(!median.cuts()[0]);
    median.observe({6.0, 1.0});
    const auto frozen = median.cuts();
    require(*frozen[0] == 4.0 && *frozen[1] == 5.0);
    require(median.prune(3.0, frozen[0]));
    require(!median.prune(4.0, frozen[0]));
    median.observe({100.0, 100.0});
    require(*frozen[0] == 4.0);

    pfh::Pruner halving(pfh::PrunerKind::Halving, {0.25}, 3, true);
    halving.observe({9.0});
    halving.observe({3.0});
    halving.observe({6.0});
    require(*halving.cuts()[0] == 3.0);
    require(halving.prune(6.0, halving.cuts()[0]));
    require(!halving.prune(3.0, halving.cuts()[0]));
    halving.observe({std::nullopt});
    require(*halving.cuts()[0] == 3.0);
    require(median.bar_counts(3) == std::vector<std::size_t>({1, 2, 3}));
    require(median.bar_counts(1) == std::vector<std::size_t>({1}));
    pfh::Pruner rolling(pfh::PrunerKind::Median, {0.5}, 2, false);
    pfh::Pruner disabled(pfh::PrunerKind::None, {0.5}, 2, false);
    for (unsigned index = 0; index < 2000; ++index) {
        rolling.observe({static_cast<double>(index)});
        disabled.observe({static_cast<double>(index)});
    }
    require(*rolling.cuts()[0] == 1487.5);
    require(!disabled.cuts()[0]);
    // A disabled policy has no use for its rungs, so its state fits others too.
    pfh::Pruner other_rungs(pfh::PrunerKind::None, {0.1, 0.2, 0.3}, 2, false);
    other_rungs.restore(disabled.state());
    require(other_rungs.cuts() == std::vector<std::optional<double>>(3));

    // A pruner that goes on from the state of another one, again and again, against one that is
    // never stopped. Later observations already take the places of older ones.
    for (const auto kind : {pfh::PrunerKind::Median, pfh::PrunerKind::Halving}) {
        const auto pruner = [&] { return pfh::Pruner(kind, {0.25, 0.5}, 3, false); };
        auto whole = pruner();
        auto stopped = pruner();
        for (unsigned index = 0; index < 3000; ++index) {
            const double score = index * 7919U % 1000;
            const auto second = index % 3 == 0 ? std::nullopt : std::optional<double>(-score);
            whole.observe({score, second});
            stopped.observe({score, second});
            if (index % 7 != 3)
                continue;
            const auto state = stopped.state();
            stopped = pruner();
            stopped.restore(state);
            require(stopped.cuts() == whole.cuts());
        }
        const auto state = whole.state();
        require(state.size() == 2 && state[0].observations.size() == 1024 &&
                state[0].cursor == 3000 % 1024 && state[1].cursor == 2000 % 1024);

        // Entries that no pruner can have given are refused, and nothing changes.
        std::vector<std::vector<pfh::Pruner::Rung>> wrong(5, state);
        wrong[0].pop_back();
        wrong[1][1].observations.pop_back();
        wrong[2][0].cursor = 1024;
        wrong[3][0].observations.push_back(1.0);
        wrong[4][1].observations[5] = std::numeric_limits<double>::infinity();
        for (const auto& rungs : wrong) {
            bool refused = false;
            try {
                stopped.restore(rungs);
            } catch (const std::invalid_argument&) {
                refused = true;
            }
            require(refused && stopped.cuts() == whole.cuts());
        }
    }
    return 0;
}
