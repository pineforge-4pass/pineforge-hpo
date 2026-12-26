#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

namespace pineforge::hpo::detail {

// From `begin` on, in Unix seconds, a clock shows UTC plus `offset` seconds.
struct ClockChange {
    std::int64_t begin = 0;
    std::int64_t offset = 0;
};

// The clock of a chart timezone from `begin` to `end`, both in Unix seconds and both kept inside
// the range of chart_months(), which also says what a timezone may be. The entries are in time
// order and the first one begins at `begin`; an entry that the next one follows at once lasts no
// time. The list is empty for a timezone that is not known and when `end` is not after `begin`.
std::vector<ClockChange> chart_clock(std::string_view timezone,
                                     std::int64_t begin,
                                     std::int64_t end);

}  // namespace pineforge::hpo::detail
