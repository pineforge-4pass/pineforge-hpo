#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>

namespace pineforge::hpo::detail {

// The times of a price file are milliseconds since 1970. Some exchanges write microseconds, and
// many programs seconds. A study on such times would have its bars thousands of years ahead or in
// January 1970, where every rule of the script that asks for a day or an hour goes wrong. So every
// reader refuses such a file, by the same rules and in the same words.
class StampUnits final {
public:
    // The length of a bar in seconds, or 0 where nobody has told the timeframe.
    explicit StampUnits(std::int64_t width) : width_(width) {}

    // Whether a time lies behind the year 2099. No bar opens there: by its size it is one in
    // microseconds or nanoseconds.
    static bool too_late(std::int64_t stamp) { return stamp >= kEnd; }

    // Whether it lies in the seven weeks before or behind 1 January 1970, as all times of our days
    // do in seconds.
    static bool beside_1970(std::int64_t stamp) {
        return -kEnd / 1000 <= stamp && stamp <= kEnd / 1000;
    }

    // The time of the next row. Nobody has looked yet whether the rows are in order, so each one
    // counts.
    void add(std::int64_t stamp) {
        beside_ = beside_ && beside_1970(stamp);
        if (beside_ && last_ != kEnd)
            nearest_ = std::min(nearest_, stamp - last_);
        last_ = stamp;
    }

    // Whether all of them are seconds. They lie beside 1970 then, and the bars stand a thousandth
    // of their timeframe apart. Both have to hold, because made-up bars often begin at 0 or at
    // 1,000. From one day to the next it can be 23 hours, where the clock changes, or five days,
    // with a weekend and a day off.
    bool seconds() const {
        if (!beside_ || last_ == kEnd)
            return false;
        if (width_ <= 0)
            return nearest_ == 60 || nearest_ == 3'600 || nearest_ == kDay;
        if (width_ < kDay)
            return nearest_ == width_;
        return kDay * 5 / 6 <= nearest_ && nearest_ <= width_ + width_ / 28 + 4 * kDay;
    }

    // The refusal of such a time, to stand behind the file's name and the place of its row.
    static std::string text(std::int64_t stamp) {
        const std::string words = ": timestamp " + std::to_string(stamp) + " looks like ";
        const std::string ours = ", and a price file has milliseconds; ";
        const std::string divide = "divide all times like this one by ";
        return !too_late(stamp) ? words + "seconds" + ours + "multiply all times by 1000"
            : too_late(stamp / 1000) ? words + "nanoseconds" + ours + divide + "1000000"
                                     : words + "microseconds" + ours + divide + "1000";
    }

private:
    static constexpr std::int64_t kEnd = 4'102'444'800'000;
    static constexpr std::int64_t kDay = 86'400;

    std::int64_t width_;
    std::int64_t last_ = kEnd;  // no row yet
    // The shortest way from one row to the next.
    std::int64_t nearest_ = std::numeric_limits<std::int64_t>::max();
    bool beside_ = true;  // whether every row lies beside 1970
};

}  // namespace pineforge::hpo::detail
