#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>

namespace pineforge::hpo::detail {

// The engine's own text where it could not collect what it had to warn of.
inline constexpr const char* kWarningsUnavailable =
    R"([{"args":{},"code":"run_warnings_unavailable"}])";

// Takes the engine's list of a run's warnings, [{"args":{...},"code":"..."},...], in pieces of any
// size. A run can have one for each of its bars, so only the first few of each code stay.
class RunWarningList final {
public:
    static constexpr std::size_t kMostOfOneCode = 8;

    void add(std::string_view piece) {
        for (const char character : piece) {
            if (depth_ > 1)
                warning_ += character;
            if (quoted_) {
                quoted_ = escaped_ || character != '"';
                escaped_ = !escaped_ && character == '\\';
            } else if (character == '"') {
                quoted_ = true;
            } else if (character == '{' || character == '[') {
                if (++depth_ == 2)
                    warning_ = character;
            } else if (character == '}' || character == ']') {
                if (--depth_ == 1)
                    keep();
            }
        }
    }

    // The same list with what has stayed; nothing if the run had no warning.
    std::string text() const { return kept_.empty() ? kept_ : kept_ + ']'; }

private:
    void keep() {
        // The code is the last member, and no quotation mark is in it.
        const auto code = warning_.rfind("\"code\":");
        if (seen_[code == std::string::npos ? "" : warning_.substr(code)]++ < kMostOfOneCode)
            kept_ += (kept_.empty() ? '[' : ',') + warning_;
        warning_.clear();
    }

    std::string kept_;
    std::string warning_;
    std::map<std::string, std::size_t> seen_;
    int depth_ = 0;
    bool quoted_ = false;
    bool escaped_ = false;
};

}  // namespace pineforge::hpo::detail
