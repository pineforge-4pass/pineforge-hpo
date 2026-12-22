#pragma once

#include <pineforge/pineforge.h>

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace pineforge::hpo {

/// One catalog fact installed through strategy_set_symbol_facts.
struct SymbolFact {
    /// Engine fact name: canonical, type, timezone, country, session, currency, trading_hours,
    /// regular_hours, extended_hours, pro_name, mintick, pointvalue, session_corrections or
    /// session_holidays. The last two name one day each and may repeat.
    std::string field;
    /// Text, or the positive finite value of mintick and pointvalue. A session correction is
    /// written `YYYYMMDD=hours`, a holiday `YYYYMMDD`.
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
