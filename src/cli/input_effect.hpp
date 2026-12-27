#pragma once

#include "continuation.hpp"
#include "say.hpp"

#include <pineforge/hpo/types.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <new>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace pineforge::hpo::cli {

// Group scored settings by all inputs except one. Each group needs just one outcome:
// a disagreement rules out the input for the rest of the search.
class InputEffects final {
public:
    void disable() {
        enabled_ = false;
        inputs_.clear();
        values_.clear();
    }

    void observe(const Candidate& candidate, std::optional<double> score, int trades) {
        if (!enabled_)
            return;
        try {
            if (score && std::isfinite(*score) && trades >= 0 && add(candidate, *score, trades))
                return;
        } catch (const std::bad_alloc&) {
            // A missing comparison costs us the notice, not the search.
        }
        disable();
    }

    void tell() const {
        for (const auto& input : inputs_) {
            if (!input.possible || input.pairs < 3)
                continue;
            // Keep the notice on one line even when a name contains a line break.
            const auto name = detail::dump_json(detail::Json::string(input.name));
            say(name.substr(1, name.size() - 2) +
                " made no difference to the score or trade count when it alone changed.");
        }
    }

private:
    // Exact IDs, not hashes. Zero marks the omitted input or an unseen second value.
    using Id = std::uint16_t;
    using Key = std::array<Id, 16>;
    struct Group {
        double score;
        int trades;
        Id first;
        Id second = 0;
    };

    struct Input {
        std::string name;
        std::map<Key, Group> groups;
        unsigned pairs = 0;
        bool possible = true;

        void compare(const Key& rest, Id value, double score, int trades, std::size_t limit) {
            auto& group = groups.try_emplace(rest, Group{score, trades, value}).first->second;
            if (groups.size() > limit || score != group.score || trades != group.trades) {
                possible = false;
                groups.clear();
                return;
            }
            if (pairs >= 3 || value == group.first || value == group.second)
                return;
            // Two values make one pair. A third in this group makes three on its own.
            if (group.second == 0) {
                group.second = value;
                ++pairs;
            } else {
                pairs = 3;
            }
        }
    };

    // Divide the group budget equally so the order of finishing trials can't decide
    // which inputs fit. Each input visit takes at most two bounded map lookups.
    static constexpr std::size_t kGroups = 16384;
    static constexpr std::size_t kValues = 8192;
    static constexpr std::size_t kTextBytes = 256;
    std::size_t visits_left_ = 1024 * 1024;
    std::size_t string_bytes_left_ = 256 * 1024;
    std::map<ParameterValue, Id> values_;
    std::vector<Input> inputs_;
    bool enabled_ = true;

    bool add(const Candidate& candidate, double score, int trades) {
        Key key{};
        const auto count = candidate.values.size();
        // With just one input, identical outcomes also mean a tie across the search.
        if (count < 2 || count > key.size() || count > visits_left_)
            return false;
        visits_left_ -= count;
        if (inputs_.empty())
            inputs_.resize(count);
        if (inputs_.size() != count)
            return false;

        std::size_t index = 0;
        for (const auto& [name, value] : candidate.values) {
            if (name.empty() || name.size() > kTextBytes)
                return false;
            auto& input = inputs_[index];
            if (input.name.empty())
                input.name = name;
            else if (input.name != name)
                return false;
            if (const auto* real = std::get_if<double>(&value); real && !std::isfinite(*real))
                return false;
            const auto* text = std::get_if<std::string>(&value);
            if (text && text->size() > kTextBytes)
                return false;
            const auto next = static_cast<Id>(values_.size() + 1);
            const auto [at, fresh] = values_.try_emplace(value, next);
            if (values_.size() > kValues)
                return false;
            if (fresh && text) {
                if (text->size() > string_bytes_left_)
                    return false;
                string_bytes_left_ -= text->size();
            }
            key[index++] = at->second;
        }

        bool possible = false;
        for (std::size_t i = 0; i < count; ++i) {
            auto& input = inputs_[i];
            if (!input.possible)
                continue;
            const auto value = key[i];
            key[i] = 0;
            input.compare(key, value, score, trades, kGroups / count);
            key[i] = value;
            possible = possible || input.possible;
        }
        return possible;
    }
};

}  // namespace pineforge::hpo::cli
