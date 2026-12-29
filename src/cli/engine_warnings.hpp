#pragma once

#include "../engine_adapter/run_warnings.hpp"
#include "continuation.hpp"
#include "own_warnings.hpp"
#include "say.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pineforge::hpo::cli {

// What the engine warned of in one run: each code with the arguments of its warnings.
using RunWarnings = std::map<std::string, detail::Json>;

// The report retains all arguments. The summary needs one example per kind.
inline const std::string* warning_advice(const detail::Json& args) {
    for (const auto& entry : args.items) {
        const auto* hint = entry.find("hint");
        if (hint && hint->kind == detail::Json::Kind::String && !hint->value.empty())
            return &hint->value;
    }
    return nullptr;
}

inline std::string first_warning_sentence(const std::string& code, const detail::Json& args) {
    const auto* hint = warning_advice(args);
    if (!hint)
        return code == "run_warnings_unavailable" ? "The engine could not report its warnings."
                                                  : "One more warning, without words of its own: " + code + ".";
    // Some advice goes on from its code: "give them in the --syminfo file" says nothing alone.
    const bool goes_on = hint->front() >= 'a' && hint->front() <= 'z';
    const auto lead = goes_on ? code + ": " : std::string();
    // A decimal point, a filename or a symbol's dot is not a sentence boundary.
    for (std::size_t at = 0; at < hint->size(); ++at)
        if (std::string_view(".!?").find((*hint)[at]) != std::string_view::npos &&
            (at + 1 == hint->size() ||
             std::string_view(" \t\r\n").find((*hint)[at + 1]) != std::string_view::npos))
            return lead + hint->substr(0, at + 1);
    return lead + *hint + ".";
}

// `told` is what StrategyPlugin::run_warnings() gives.
inline RunWarnings run_warnings_of(const std::string& told) {
    RunWarnings out;
    const auto take = [&](const std::string& list) {
        for (const auto& warning : detail::parse_json(list, list.size()).items) {
            const auto& args = detail::field(warning, "args");
            if (args.kind != detail::Json::Kind::Object)
                throw std::invalid_argument("a warning without arguments");
            out.try_emplace(detail::field(warning, "code").text(), detail::array_json())
                .first->second.items.push_back(args);
        }
    };
    if (told.empty())
        return out;
    try {
        take(told);
    } catch (const std::exception&) {
        out.clear();
        take(detail::kWarningsUnavailable);
    }
    return out;
}

// The same as a list for a result: [{"args":[{...}],"code":"..."}].
inline std::string run_warnings_json(const std::string& told) {
    auto out = detail::array_json();
    for (auto& [code, args] : run_warnings_of(told)) {
        auto item = detail::object_json();
        item.members["code"] = detail::Json::string(code);
        item.members["args"] = std::move(args);
        out.items.push_back(std::move(item));
    }
    return detail::dump_json(out);
}

// What the engine warned of in the trials of a study: each code once, with the number of trials
// that had it and with what it said in the first one of them. The trials come in any order.
class EngineWarnings final {
public:
    void add(std::uint64_t trial, const std::string& told) {
        for (const auto& [code, args] : read(told)) {
            auto& seen = codes_[code];
            if (seen.trials++ == 0 || trial < seen.first_trial) {
                seen.first_trial = trial;
                seen.args = args;
            }
        }
    }

    // The study's best trial is another one now.
    void name_best(const std::string& told) {
        const auto& warnings = read(told);
        for (auto& [code, seen] : codes_)
            seen.best = warnings.count(code) != 0;
    }

    bool empty() const noexcept { return codes_.empty(); }

    // `number` writes a count or an id: a result has numbers, the file of a study has texts.
    detail::Json json(const std::function<detail::Json(std::uint64_t)>& number) const {
        auto out = detail::array_json();
        for (const auto& [code, seen] : codes_) {
            auto item = detail::object_json();
            item.members["code"] = detail::Json::string(code);
            item.members["trials"] = number(seen.trials);
            item.members["best_trial"] = detail::Json::boolean(seen.best);
            item.members["first_trial_id"] = number(seen.first_trial);
            item.members["args"] = seen.args;
            out.items.push_back(std::move(item));
        }
        return out;
    }

    static EngineWarnings from_json(
        const detail::Json& list, const std::function<std::uint64_t(const detail::Json&)>& number) {
        using detail::field;
        EngineWarnings out;
        for (const auto& item : list.items)
            out.codes_[field(item, "code").text()] = {
                number(field(item, "trials")), number(field(item, "first_trial_id")),
                field(item, "best_trial").value == "true", field(item, "args")};
        return out;
    }

    static EngineWarnings from_parent(const detail::WarmHistory& parent,
                                      std::optional<std::uint64_t> winner) {
        auto out = from_json(parent.engine_warnings, detail::json_id);
        const bool same = winner && parent.warning_best_id == std::to_string(*winner);
        for (auto& [code, seen] : out.codes_) {
            if (!seen.trials || seen.trials > parent.size() || seen.first_trial >= parent.next_id)
                throw detail::WarmStartError("invalid engine warning counts for " + code);
            seen.best = winner && (seen.first_trial == *winner || (same && seen.best));
        }
        return out;
    }

    // Count selected tests separately from the sets tried in their training windows.
    void add_test(const detail::Json& warnings) {
        for (const auto& warning : warnings.items) {
            auto& seen = codes_[detail::field(warning, "code").text()];
            if (seen.trials++ == 0)
                seen.args = detail::field(warning, "args");
        }
    }

    enum class Count { sets, tests };

    std::vector<std::string> sentences(std::uint64_t total, Count count = Count::sets) const {
        const auto market = codes_.find("market_not_named");
        const bool advised = market != codes_.end() && warning_advice(market->second.args);
        std::vector<std::string> out;
        for (const auto& [code, seen] : codes_) {
            if (advised && code == "symbol_facts_by_default")
                continue;
            auto words = first_warning_sentence(code, seen.args) + " This holds for ";
            if (count == Count::sets && seen.trials == total) {
                words += "every set of the search.";
            } else if (count == Count::tests && total == 1) {
                words += "the test.";
            } else {
                words += std::to_string(seen.trials) + " of " + std::to_string(total);
                if (count == Count::tests)
                    words += " tests.";
                else
                    words += seen.best ? " sets, the best one among them."
                                       : " sets, but not for the best one.";
            }
            if (code == "market_not_named" || code == kMarketHoursNotTold)
                out.insert(out.begin(), std::move(words));
            else
                out.push_back(std::move(words));
        }
        return out;
    }

private:
    struct Code {
        std::uint64_t trials = 0;
        std::uint64_t first_trial = 0;
        bool best = false;
        detail::Json args;
    };

    // Most trials say the same as the one before.
    const RunWarnings& read(const std::string& told) {
        if (told != last_told_) {
            last_ = run_warnings_of(told);
            last_told_ = told;
        }
        return last_;
    }

    std::map<std::string, Code> codes_;
    std::string last_told_;
    RunWarnings last_;
};

// With this warning every figure of a run can be wrong. So a result has its sentence at the very top
// as well, as the engine's own report has it.
inline bool read_first_code(const std::string& code) {
    return code == "session_cut_at_midnight" || code == "currency_rates_skipped" ||
           code == "price_file_recovered" || code == "value_not_taken" ||
           code == "converter_version_differs" ||
           code == "profile_terms_changed" || code == "profile_change_time_missing" ||
           code == "bars_outside_named_hours" || code == "market_not_named" ||
           code == kMarketHoursNotTold || code == kPriceTimeUnknown;
}

// Adds to the list `sentences` what `warnings` have to say ahead of any figure: the engine's own
// words, and each sentence once. `warnings` is the `engine_warnings` of a study or of a test.
inline void add_read_first(const detail::Json& warnings, detail::Json& sentences) {
    std::size_t rejected = 0;
    std::size_t market = 0;
    for (const auto& warning : warnings.items) {
        const auto code = detail::field(warning, "code").text();
        if (!read_first_code(code))
            continue;
        for (const auto& args : detail::field(warning, "args").items) {
            const auto* hint = args.find("hint");
            auto sentence = detail::Json::string(hint ? hint->value : code);
            if (std::any_of(sentences.items.begin(), sentences.items.end(),
                            [&](const auto& other) { return other.value == sentence.value; }))
                continue;
            if (code == "value_not_taken")
                sentences.items.insert(sentences.items.begin() + rejected++, std::move(sentence));
            else if (code == "market_not_named" || code == kMarketHoursNotTold)
                sentences.items.insert(sentences.items.begin() + rejected + market++, std::move(sentence));
            else
                sentences.items.push_back(std::move(sentence));
        }
    }
}

// A warning for the screen, in the backtest's form: its code, what to do about it, and the facts.
inline std::string warning_words(const std::string& code, const detail::Json& args) {
    std::string words = "warning: " + code;
    if (const auto* hint = args.find("hint"))
        words += ": " + hint->value;
    std::string facts;
    for (const auto& [name, value] : args.members) {
        if (name == "hint")
            continue;
        auto text = detail::dump_json(value);
        if (value.kind == detail::Json::Kind::String)
            text = text.substr(1, text.size() - 2);
        facts += (facts.empty() ? " (" : ", ") + name + ": " + text;
    }
    return facts.empty() ? words : words + facts + ')';
}

// Says what a run was warned of as soon as the first one is, so that nobody waits for the end of a
// search that lacks its data. Each code is said once; the result counts the trials. The runs of
// several threads can bring it at the same time.
class WarningsOnScreen final {
public:
    void say_new(const std::string& told) {
        if (told.empty())
            return;
        std::vector<std::string> lines;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (told == last_told_)
                return;
            last_told_ = told;
            const auto warnings = run_warnings_of(told);
            const auto rejected = warnings.find("value_not_taken");
            if (rejected != warnings.end() && said_.insert(rejected->first).second)
                for (const auto& args : rejected->second.items)
                    lines.push_back(warning_words(rejected->first, args));
            const auto market = warnings.find("market_not_named");
            if (market != warnings.end()) {
                if (const auto* hint = warning_advice(market->second)) {
                    if (said_.insert(market->first).second)
                        lines.push_back("warning: " + *hint);
                    said_.insert("symbol_facts_by_default");
                }
            }
            // The optimizer's own are whole sentences and need no code.
            for (const char* own : {kMarketHoursNotTold, kPriceTimeUnknown})
                if (const auto found = warnings.find(own);
                    found != warnings.end() && said_.insert(own).second)
                    for (const auto& args : found->second.items)
                        lines.push_back("warning: " + detail::field(args, "hint").value);
            // The closing count carries the full converter notice.
            for (const auto& [code, list] : warnings)
                if (code != "converter_version_differs" && said_.insert(code).second)
                    for (const auto& args : list.items)
                        lines.push_back(warning_words(code, args));
        }
        for (const auto& line : lines)
            say(line);
    }

private:
    std::mutex mutex_;
    std::set<std::string> said_;
    std::string last_told_;
};

}  // namespace pineforge::hpo::cli
