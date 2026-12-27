#pragma once

#include "continuation.hpp"
#include "input_effect.hpp"
#include "say.hpp"
#include "study_trials.hpp"

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>

namespace pineforge::hpo::cli {

// Every full score counts here, even if a constraint kept it out of the ranking.
class SearchSummary final {
public:
    // Use this before replaying history that lacks any scored settings or trade counts.
    void disable_input_effects() { effects_.disable(); }

    void observe(const Candidate& candidate, std::optional<double> score, int trades) {
        traded_ = traded_ || trades > 0;
        all_zero_ = all_zero_ && trades == 0;
        // Even after a tie is ruled out, a later pair can rule out an input notice.
        effects_.observe(candidate, score, trades);
        const bool finite = score && std::isfinite(*score);
        scored_ = scored_ || finite;
        if (!same_score_)
            return;
        if (!finite || (first_ && *first_ != *score)) {
            // Several workers finish in an order of their own. A study is saved with these
            // values, so nothing may stay that tells which trial came first.
            same_score_ = distinct_ = false;
            first_.reset();
            setting_ = {};
        } else if (!first_) {
            first_ = *score + 0.0;  // -0 is the same score as 0
            setting_ = candidate;
        } else if (!distinct_ && setting_.values != candidate.values) {
            distinct_ = true;
        }
    }

    // The caller has already selected the winner, including the tie break.
    int best_closed = study::kMissingCount;

    bool has_trade() const { return traded_; }
    bool needs_history() const { return same_score_ || all_zero_; }

    void tell(std::optional<std::uint64_t> winner, int total) const {
        if (all_zero_ && scored_) {
            say("no scored trial made a trade");
            return;
        }
        const auto closed = total == 0 && best_closed == study::kMissingCount ? 0 : best_closed;
        const bool still_open = closed >= 0 && total > closed;
        if (winner && (closed == 0 || still_open)) {
            std::string line = "the best trial " + std::to_string(*winner);
            if (still_open) {
                line += ": " + std::to_string(total) + (total == 1 ? " trade, " : " trades, ") +
                    std::to_string(closed) + (closed ? " closed, " : " closed trades, ") +
                    std::to_string(total - closed) + " still open at the end";
            } else {
                line += " closed no trades";
            }
            if (closed == 0)
                line += "; to require a closed trade, add \"metrics.all.num_trades >= 1\" "
                        "to the constraints";
            say(line);
        }
        if (same_score_ && distinct_ && traded_)
            say("all settings that were scored gave the same score. Check fixed_inputs: "
                "the script may have switched off an input you searched.");
        else if (!same_score_ && traded_)
            effects_.tell();
    }

    // Folder rows need not be present when a study continues. Save the evidence with
    // the sampler state, not in a new column or in the user's recorded metrics.
    detail::Json note(std::uint64_t trials) const {
        using detail::Json;
        auto note = detail::object_json();
        note.members["trials"] = study::decimal_json(trials);
        note.members["scored"] = Json::boolean(scored_);
        note.members["traded"] = Json::boolean(traded_);
        note.members["all_zero"] = Json::boolean(all_zero_);
        note.members["same_score"] = Json::boolean(same_score_);
        note.members["distinct"] = Json::boolean(distinct_);
        note.members["best_closed"] = Json::number(std::to_string(best_closed));
        if (first_)
            note.members["score"] = study::decimal_json(study::bits_of(*first_));
        if (first_ && !distinct_) {
            auto values = detail::object_json();
            for (const auto& [name, value] : setting_.values)
                values.members[name] = detail::scalar_json(value);
            note.members["setting"] = std::move(values);
        }
        return note;
    }

    void restore(const detail::Json* note, std::uint64_t trials) {
        using detail::field;
        // The saved summary has no evidence about individual inputs.
        if (trials != 0)
            disable_input_effects();
        if (!note || study::decimal_number(field(*note, "trials")) != trials) {
            // An older runner may have added trials without updating this note.
            same_score_ = all_zero_ = trials == 0;
            return;
        }
        scored_ = field(*note, "scored").value == "true";
        traded_ = field(*note, "traded").value == "true";
        all_zero_ = field(*note, "all_zero").value == "true";
        same_score_ = field(*note, "same_score").value == "true";
        distinct_ = field(*note, "distinct").value == "true";
        best_closed = static_cast<int>(detail::json_integer(field(*note, "best_closed")));
        if (const auto* score = note->find("score"))
            first_ = study::real_of(study::decimal_number(*score));
        if (const auto* setting = note->find("setting"))
            for (const auto& [name, value] : setting->members)
                setting_.values.emplace(name, detail::scalar_value(value));
    }

private:
    InputEffects effects_;
    Candidate setting_;
    std::optional<double> first_;  // the score, as long as all have the same one
    bool scored_ = false;
    bool same_score_ = true;
    bool distinct_ = false;
    bool traded_ = false;
    bool all_zero_ = true;
};

}  // namespace pineforge::hpo::cli
