#pragma once

#include <pineforge/pineforge.h>

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace pineforge::hpo {

/// One catalog fact installed through strategy_set_symbol_facts.
struct SymbolFact {
    /// Engine fact name: canonical, type, timezone, country, session, currency, regular_hours,
    /// extended_hours, pro_name, mintick, pointvalue, session_corrections or session_holidays,
    /// or any other name of the symbol's record that a script reads. session_corrections and
    /// session_holidays name one day each and may repeat.
    std::string field;
    /// A text, or a number. A session correction is written `YYYYMMDD=hours`, a holiday
    /// `YYYYMMDD`; mintick and pointvalue are positive finite numbers.
    std::variant<std::string, double> value;
};

/// Owned, immutable-after-loading bars for one exact request timeframe.
struct SymbolFeed {
    /// Canonical Pine timeframe spelling, such as 240 or 1D.
    std::string timeframe;
    /// Bars in strictly increasing open-time order; empty means requests read na.
    std::vector<pf_bar_t> bars;
    /// Explicit or derived closing times, one per bar.
    std::vector<std::int64_t> close_ms;
    /// SHA-256 of the engine harness's little-endian bar/close value encoding.
    std::string source_values_sha256;
    /// What Dataset::time_notice() and Dataset::time_warning() say of a price file, for this one.
    std::string time_notice;
    std::string time_warning;
};

/// Fixed request data installed into every fresh trial strategy.
struct SymbolData {
    /// Exact request.security symbol string, including exchange prefix and suffix. Empty means
    /// the chart's own symbol: its feeds are the exchange's own bars of other timeframes, which
    /// answer the script's requests for the chart's symbol in place of aggregated chart bars.
    std::string symbol;
    /// Catalog facts, installed before any of this symbol's feeds; the chart's own symbol has none.
    std::vector<SymbolFact> facts;
    /// One independently supplied feed per requested timeframe; no aggregation.
    std::vector<SymbolFeed> feeds;
};

/// Study-owned collection shared read-only by all trial workers.
using SymbolFeeds = std::vector<SymbolData>;

}
