#pragma once

#include "../engine_adapter/run_warnings.hpp"
#include "continuation.hpp"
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
#include <utility>
#include <vector>

namespace pineforge::hpo::cli {

// What the engine warned of in one run: each code with the arguments of its warnings.
using RunWarnings = std::map<std::string, detail::Json>;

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

    // For the end of a study with this many trials: who had which warnings, the best trial first.
    std::vector<std::string> sentences(std::uint64_t trials) const {
        std::map<std::pair<bool, std::uint64_t>, std::string, std::greater<>> together;
        for (const auto& [code, seen] : codes_) {
            auto& codes = together[{seen.best, seen.trials}];
            codes += (codes.empty() ? "" : ", ") + code;
        }
        std::vector<std::string> out;
        for (const auto& [who, codes] : together) {
            const auto [best, many] = who;
            const auto others = std::to_string(many - 1) + (many == 2 ? " other" : " others");
            out.push_back(
                (!best           ? std::to_string(many) + " of " + std::to_string(trials) + " trials"
                     : many == 1 ? std::string("the best trial")
                                 : "the best trial and " + others + " of " + std::to_string(trials)) +
                " ran with what the engine warns of: " + codes);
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
inline constexpr char kReadFirst[] = "session_cut_at_midnight";

// Adds to the list `sentences` what `warnings` have to say ahead of any figure: the engine's own
// words, and each sentence once. `warnings` is the `engine_warnings` of a study or of a test.
inline void add_read_first(const detail::Json& warnings, detail::Json& sentences) {
    for (const auto& warning : warnings.items) {
        if (detail::field(warning, "code").text() != kReadFirst)
            continue;
        for (const auto& args : detail::field(warning, "args").items) {
            const auto* hint = args.find("hint");
            auto sentence = detail::Json::string(hint ? hint->value : kReadFirst);
            if (std::none_of(sentences.items.begin(), sentences.items.end(),
                             [&](const auto& other) { return other.value == sentence.value; }))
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
            for (const auto& [code, list] : run_warnings_of(told))
                if (said_.insert(code).second)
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
