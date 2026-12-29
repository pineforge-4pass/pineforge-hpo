#pragma once

#include <pineforge/hpo/error.hpp>

#include "../engine_adapter/stamp_units.hpp"
#include "continuation.hpp"
#include "editor_text.hpp"
#include "say.hpp"
#include <pineforge/hpo/dataset.hpp>
#include <pineforge/hpo/symbol_feeds.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cmath>
#include <ctime>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <string_view>

namespace pineforge::hpo::detail {

inline constexpr std::int64_t symbol_stamp_max = 9007199254740991LL;
inline constexpr std::size_t symbol_csv_field_max = 131072;
inline constexpr const char* symbol_feed_canonicalization = "pf-symbol-feed-barc-close-le-v1";

/// HPO-side admission ceilings for fixed request feeds.
///
/// The defaults preserve the public loader contract. Callers that own a narrower execution
/// budget pass an explicit policy; the policy is not serialized into the feed identity.
struct RequestFeedLimits final {
    std::size_t max_symbols = 256;
    std::size_t max_feeds = 256;
    std::size_t max_bars_per_feed =
        static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());
    std::function<void(const std::filesystem::path&)> check_input = {};
};

[[noreturn]] inline void symbol_feed_error(const std::string& message) {
    throw TypedHpoError<std::invalid_argument>(
        "hpo_study_spec_invalid", {{"reason", "symbol_feeds"}}, "--symbol-feeds: " + message);
}

inline std::size_t symbol_utf8_length(const std::string& value) {
    std::size_t count = 0;
    for (std::size_t offset = 0; offset < value.size(); ++count) {
        const auto first = static_cast<unsigned char>(value[offset++]);
        if (first < 128)
            continue;
        const unsigned tails = first >= 0xf0 ? 3 : first >= 0xe0 ? 2 : first >= 0xc2 ? 1 : 0;
        if (!tails || first > 0xf4)
            symbol_feed_error("not a UTF-8 CSV");
        unsigned point = first & ((1u << (6 - tails)) - 1);
        for (unsigned index = 0; index < tails; ++index) {
            if (offset == value.size())
                symbol_feed_error("not a UTF-8 CSV");
            const auto tail = static_cast<unsigned char>(value[offset++]);
            if ((tail & 0xc0) != 0x80)
                symbol_feed_error("not a UTF-8 CSV");
            point = (point << 6) | (tail & 63);
        }
        if (point < (tails == 1 ? 0x80u : tails == 2 ? 0x800u : 0x10000u) ||
            point > 0x10ffff || (point >= 0xd800 && point <= 0xdfff))
            symbol_feed_error("not a UTF-8 CSV");
    }
    return count;
}

inline std::string symbol_text(const Json& value, const std::string& where,
                               std::size_t limit = 256) {
    std::size_t length = 0;
    try {
        length = symbol_utf8_length(value.value);
    } catch (const std::invalid_argument&) {
        symbol_feed_error(where + " must be a valid UTF-8 string");
    }
    if (value.kind != Json::Kind::String || value.value.empty() ||
        length > limit ||
        std::any_of(value.value.begin(), value.value.end(), [](unsigned char character) {
            return character < 32;
        }))
        symbol_feed_error(where + " must be a non-empty string of at most " +
                          std::to_string(limit) + " characters without control characters, got " +
                          dump_json(value).substr(0, 80));
    return value.value;
}

inline void symbol_csv_cell(const std::string& cell, const std::string& where) {
    std::size_t length = 0;
    try {
        length = symbol_utf8_length(cell);
    } catch (const std::invalid_argument&) {
        symbol_feed_error(where + ": not a UTF-8 CSV");
    }
    if (length > symbol_csv_field_max)
        symbol_feed_error(where + ": CSV field exceeds 131072 characters");
}

/// The engine's own spelling of a timeframe that is written as exchanges write it: 1h is 60, 15m
/// is 15, and 1d, 1w and 1s are 1D, 1W and 1S. An M stays a month. Any other text comes back as it is.
inline std::string plain_timeframe(const std::string& timeframe) {
    static const std::regex spelling("([1-9][0-9]{0,3})?([hHdws])|([1-9][0-9]{0,4})(?:m|min)");
    std::smatch parts;
    if (!std::regex_match(timeframe, parts, spelling))
        return timeframe;
    if (parts[3].matched)
        return parts[3];
    const auto count = parts[1].matched ? std::stoi(parts[1]) : 1;
    const char unit = *parts[2].first;
    if (unit == 'h' || unit == 'H')
        return std::to_string(count * 60);
    return std::to_string(count) + (unit == 'd' ? 'D' : unit == 'w' ? 'W' : 'S');
}

inline std::string symbol_timeframe(std::string timeframe, const std::string& where) {
    if (timeframe == "D" || timeframe == "W" || timeframe == "M" || timeframe == "S")
        timeframe = "1" + timeframe;
    static const std::regex spelling("(?:[1-9][0-9]{0,4}|[1-9][0-9]{0,3}[DWMS])");
    if (!std::regex_match(timeframe, spelling))
        symbol_feed_error(where + ": a timeframe is whole minutes (\"15\", \"240\") or "
                          "<n>D|W|M|S (\"1D\", \"1W\"), got " +
                          dump_json(Json::string(timeframe)).substr(0, 80));
    return timeframe;
}

inline std::int64_t symbol_bar_close(std::int64_t timestamp, const std::string& timeframe) {
    const auto count = std::stoll(timeframe);
    const auto unit = timeframe.back();
    if (unit != 'M') {
        const std::int64_t milliseconds = unit == 'S' ? 1000 : unit == 'D' ? 86400000 :
                                          unit == 'W' ? 604800000 : 60000;
        return timestamp + count * milliseconds;
    }
    const auto seconds = timestamp / 1000 - (timestamp % 1000 < 0 ? 1 : 0);
    const auto remainder = timestamp - seconds * 1000;
    const auto raw_time = static_cast<std::time_t>(seconds);
    std::tm calendar{};
    if (!::gmtime_r(&raw_time, &calendar) || calendar.tm_year < -1899 || calendar.tm_year > 8099)
        return symbol_stamp_max + 1;
    const auto month = calendar.tm_mon + count;
    const auto year = calendar.tm_year + 1900 + month / 12;
    if (year < 1 || year > 9999)
        return symbol_stamp_max + 1;
    calendar.tm_year = static_cast<int>(year - 1900);
    calendar.tm_mon = static_cast<int>(month % 12);
    constexpr std::array<int, 12> days{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const auto leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    calendar.tm_mday = std::min(calendar.tm_mday,
        days[calendar.tm_mon] + (calendar.tm_mon == 1 && leap ? 1 : 0));
    return static_cast<std::int64_t>(::timegm(&calendar)) * 1000 + remainder;
}

inline bool symbol_csv_row(std::istream& input, std::vector<std::string>& cells,
                           std::size_t& line, const std::string& where) {
    cells.clear();
    std::string cell;
    bool quoted = false;
    bool started = false;
    while (true) {
        if (cell.size() > 4 * symbol_csv_field_max)
            symbol_feed_error(where + ": CSV field exceeds 131072 characters");
        const auto next = input.get();
        if (next == EOF) {
            if (!started)
                return false;
            cells.push_back(std::move(cell));
            return true;
        }
        const char character = static_cast<char>(next);
        if (character == '\r' || character == '\n') {
            const bool paired_newline = character == '\r' && input.peek() == '\n';
            if (paired_newline)
                input.get();
            ++line;
            if (quoted) {
                cell += character;
                if (paired_newline)
                    cell += '\n';
                continue;
            }
            if (!started)
                return true;
            cells.push_back(std::move(cell));
            return true;
        }
        started = true;
        if (quoted) {
            if (character == '"') {
                if (input.peek() == '"') {
                    input.get();
                    cell += '"';
                } else {
                    quoted = false;
                }
            } else {
                cell += character;
            }
        } else if (character == ',') {
            cells.push_back(std::move(cell));
            cell.clear();
        } else if (character == '"' && cell.empty()) {
            quoted = true;
        } else {
            cell += character;
        }
    }
}

// Normalize Unicode whitespace for Python-compatible number parsing. CSV cells also
// translate decimal digits; a tick-table token must retain its original digit spelling.
inline std::string symbol_numeric_unicode(std::string value, bool translate_digits = true) {
    if (std::none_of(value.begin(), value.end(), [](unsigned char character) {
            return character >= 128;
        }))
        return value;
    symbol_utf8_length(value);
    constexpr std::array<unsigned, 68> decimal_starts{
        0x30, 0x660, 0x6f0, 0x7c0, 0x966, 0x9e6, 0xa66, 0xae6, 0xb66, 0xbe6,
        0xc66, 0xce6, 0xd66, 0xde6, 0xe50, 0xed0, 0xf20, 0x1040, 0x1090, 0x17e0,
        0x1810, 0x1946, 0x19d0, 0x1a80, 0x1a90, 0x1b50, 0x1bb0, 0x1c40, 0x1c50, 0xa620,
        0xa8d0, 0xa900, 0xa9d0, 0xa9f0, 0xaa50, 0xabf0, 0xff10, 0x104a0, 0x10d30, 0x11066,
        0x110f0, 0x11136, 0x111d0, 0x112f0, 0x11450, 0x114d0, 0x11650, 0x116c0, 0x11730,
        0x118e0, 0x11950, 0x11c50, 0x11d50, 0x11da0, 0x11f50, 0x16a60, 0x16ac0, 0x16b50,
        0x1d7ce, 0x1d7d8, 0x1d7e2, 0x1d7ec, 0x1d7f6, 0x1e140, 0x1e2f0, 0x1e4f0, 0x1e950,
        0x1fbf0};
    std::string normalized;
    for (std::size_t offset = 0; offset < value.size();) {
        const auto first = static_cast<unsigned char>(value[offset++]);
        if (first < 128) {
            normalized += static_cast<char>(first);
            continue;
        }
        const unsigned tails = first >= 0xf0 ? 3 : first >= 0xe0 ? 2 : 1;
        unsigned point = first & ((1u << (6 - tails)) - 1);
        for (unsigned index = 0; index < tails; ++index)
            point = (point << 6) | (static_cast<unsigned char>(value[offset++]) & 63);
        if (point == 0x85 || point == 0xa0 || point == 0x1680 ||
            (point >= 0x2000 && point <= 0x200a) || point == 0x2028 || point == 0x2029 ||
            point == 0x202f || point == 0x205f || point == 0x3000) {
            normalized += ' ';
            continue;
        }
        if (!translate_digits) {
            normalized.append(value, offset - tails - 1, tails + 1);
            continue;
        }
        const auto following = std::upper_bound(decimal_starts.begin(),
                                                decimal_starts.end(), point);
        if (following == decimal_starts.begin() || point - *(following - 1) >= 10)
            throw TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "symbol_feeds"}}, "not a number");
        normalized += static_cast<char>('0' + point - *(following - 1));
    }
    return normalized;
}

inline std::string symbol_numeric_cell(std::string value, bool optional = false) {
    value = symbol_numeric_unicode(std::move(value));
    const auto* whitespace = optional ? " \t\r\n\f\v\x1c\x1d\x1e\x1f" : " \t\r\n\f\v";
    const auto first = value.find_first_not_of(whitespace);
    if (first == std::string::npos)
        return {};
    value = value.substr(first, value.find_last_not_of(whitespace) - first + 1);
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] == '_' && (index == 0 || index + 1 == value.size() ||
            value[index - 1] < '0' || value[index - 1] > '9' ||
            value[index + 1] < '0' || value[index + 1] > '9'))
            throw TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "symbol_feeds"}}, "not a number");
    }
    value.erase(std::remove(value.begin(), value.end(), '_'), value.end());
    return value;
}

inline double symbol_double(const std::string& cell) {
    const auto text = symbol_numeric_cell(cell);
    if (text.empty() || text.find_first_of("xXpP") != std::string::npos ||
        text.find('\0') != std::string::npos || text.find('(') != std::string::npos)
        throw TypedHpoError<std::invalid_argument>("hpo_study_spec_invalid",
                                                   {{"reason", "symbol_feeds"}}, "not a number");
    char* end = nullptr;
    const auto number = std::strtod(text.c_str(), &end);
    if (end != text.c_str() + text.size())
        throw TypedHpoError<std::invalid_argument>("hpo_study_spec_invalid",
                                                   {{"reason", "symbol_feeds"}}, "not a number");
    return number;
}

inline std::int64_t symbol_integer(const std::string& cell) {
    const auto text = symbol_numeric_cell(cell);
    if (text.empty() || text.find_first_not_of("+-0123456789") != std::string::npos)
        throw TypedHpoError<std::invalid_argument>("hpo_study_spec_invalid",
                                                   {{"reason", "symbol_feeds"}}, "not a number");
    std::size_t consumed = 0;
    const auto number = std::stoll(text, &consumed);
    if (consumed != text.size())
        throw TypedHpoError<std::invalid_argument>("hpo_study_spec_invalid",
                                                   {{"reason", "symbol_feeds"}}, "not a number");
    return number;
}

inline void symbol_hash_integer(std::string& bytes, std::uint64_t value) {
    for (unsigned index = 0; index < 8; ++index) {
        bytes += static_cast<char>(value & 255);
        value >>= 8;
    }
}

/// Hands the prices on, and says if the times of their file were taken as something else than
/// milliseconds.
inline Dataset with_time_notice(Dataset prices) {
    if (!prices.time_notice().empty())
        cli::say(prices.time_notice());
    return prices;
}

inline SymbolFeed load_symbol_feed(const std::filesystem::path& path,
                                  const std::string& symbol, const std::string& timeframe,
                                  RequestFeedLimits limits = {}) {
    const auto where = "feed " + symbol + "@" + timeframe + " (" + path.string() + ")";
    std::ifstream input(path, std::ios::binary);
    if (!input)
        symbol_feed_error(where + ": cannot open CSV");
    if (input.peek() == 0xef) {
        std::array<char, 3> bom{};
        input.read(bom.data(), bom.size());
        if (std::string(bom.data(), bom.size()) != "\xef\xbb\xbf") {
            input.clear();
            input.seekg(0);
        }
    }
    std::vector<std::string> cells;
    std::size_t line = 1;
    symbol_csv_row(input, cells, line, where);
    for (const auto& cell : cells)
        symbol_csv_cell(cell, where);
    std::map<std::string, std::size_t> columns;
    for (std::size_t index = 0; index < cells.size(); ++index)
        columns[cells[index]] = index;
    std::string missing;
    for (const auto* name : {"timestamp", "open", "high", "low", "close"})
        if (!columns.count(name))
            missing += (missing.empty() ? "" : ", ") + std::string(name);
    if (!missing.empty())
        symbol_feed_error(where + ": no column " + missing);
    SymbolFeed feed;
    feed.timeframe = timeframe;
    std::deque<std::pair<pf_bar_t, std::int64_t>> rows;
    const auto field_cell = [&](const std::string& name) -> std::string {
        const auto found = columns.find(name);
        return found == columns.end() || found->second >= cells.size() ? "" : cells[found->second];
    };
    const char prefix[] = "pineforge:symbol-feed:barc-close-le:v1\0";
    std::string hashed(prefix, sizeof(prefix) - 1);
    const auto place = [&](std::size_t number) {
        return where + " line " + std::to_string(number);
    };
    std::size_t previous_line = 0;
    StampUnits units(symbol_bar_close(0, timeframe) / 1000);
    const auto accept = [&](pf_bar_t bar, std::optional<std::int64_t> told_close,
                            std::size_t number) {
        bar.timestamp = units.milliseconds(bar.timestamp);
        std::int64_t close = symbol_stamp_max + 1;
        if (told_close)
            close = units.milliseconds(*told_close);
        else if (-symbol_stamp_max <= bar.timestamp && bar.timestamp <= symbol_stamp_max)
            close = symbol_bar_close(bar.timestamp, timeframe);
        if (bar.timestamp < -symbol_stamp_max || bar.timestamp > symbol_stamp_max ||
            close < -symbol_stamp_max || close > symbol_stamp_max)
            symbol_feed_error(place(number) + ": a time must be unix milliseconds within +-" +
                              std::to_string(symbol_stamp_max));
        if (!rows.empty() && rows.back().first.timestamp >= bar.timestamp)
            symbol_feed_error(place(number) + ": timestamps must increase");
        const auto bad_close = [&](std::size_t at, std::int64_t open_ms, std::int64_t close_ms) {
            symbol_feed_error(place(at) + ": its close " + std::to_string(close_ms) +
                " is not after its open " + std::to_string(open_ms) +
                " and at or before the next bar's open (is the timeframe right?)");
        };
        if (!rows.empty() && rows.back().second > bar.timestamp)
            bad_close(previous_line, rows.back().first.timestamp, rows.back().second);
        if (close <= bar.timestamp)
            bad_close(number, bar.timestamp, close);
        for (const auto value : {bar.open, bar.high, bar.low, bar.close, bar.volume}) {
            std::uint64_t bits = 0;
            std::memcpy(&bits, &value, sizeof(bits));
            symbol_hash_integer(hashed, bits);
        }
        symbol_hash_integer(hashed, static_cast<std::uint64_t>(bar.timestamp));
        symbol_hash_integer(hashed, static_cast<std::uint64_t>(close));
        rows.emplace_back(bar, close);
        previous_line = number;
    };
    // Whether times beside 1970 are seconds or dates in digits, all rows together tell. So the
    // rows of a file that begins there wait for its end.
    struct WaitingRow final {
        pf_bar_t bar;
        std::optional<std::int64_t> close;
        std::size_t line;
    };
    std::deque<WaitingRow> waiting;
    while (symbol_csv_row(input, cells, line, where)) {
        if (cells.empty())
            continue;
        const auto number = input.eof() ? line : line - 1;
        const auto at = place(number);
        for (const auto& cell : cells)
            symbol_csv_cell(cell, at);
        pf_bar_t bar{};
        std::optional<std::int64_t> close;
        try {
            bar.timestamp = symbol_integer(field_cell("timestamp"));
            bar.open = symbol_double(field_cell("open"));
            bar.high = symbol_double(field_cell("high"));
            bar.low = symbol_double(field_cell("low"));
            bar.close = symbol_double(field_cell("close"));
            const auto volume = symbol_numeric_cell(field_cell("volume"), true);
            bar.volume = volume.empty() ? std::numeric_limits<double>::quiet_NaN() :
                                          symbol_double(volume);
            const auto close_cell = symbol_numeric_cell(field_cell("time_close"), true);
            if (!close_cell.empty())
                close = symbol_integer(close_cell);
        } catch (const std::exception&) {
            symbol_feed_error(at + ": not a number");
        }
        if (!std::isfinite(bar.open) || !std::isfinite(bar.high) || !std::isfinite(bar.low) ||
            !std::isfinite(bar.close) || bar.volume < 0 || std::isinf(bar.volume))
            symbol_feed_error(at + ": prices must be finite and volume nonnegative or empty");
        units.add(bar.timestamp, number);
        if (!waiting.empty() || (rows.empty() && StampUnits::beside_1970(bar.timestamp)))
            waiting.push_back({bar, close, number});
        else
            accept(bar, close, number);
        if (rows.size() + waiting.size() > limits.max_bars_per_feed)
            symbol_feed_error(where + ": exceeds request-feed bar-count limit of " +
                              std::to_string(limits.max_bars_per_feed));
    }
    if (input.bad())
        symbol_feed_error(where + ": cannot read CSV");
    units.settle();
    for (; !waiting.empty(); waiting.pop_front())
        accept(waiting.front().bar, waiting.front().close, waiting.front().line);
    if (!rows.empty())
        feed.time_notice = units.notice(where, rows.front().first.timestamp, "line");
    if (!feed.time_notice.empty())
        cli::say(feed.time_notice);
    feed.time_warning = units.warning(where, "line");
    feed.bars.reserve(rows.size());
    feed.close_ms.reserve(rows.size());
    while (!rows.empty()) {
        feed.bars.push_back(rows.front().first);
        feed.close_ms.push_back(rows.front().second);
        rows.pop_front();
    }
    feed.source_values_sha256 = sha256(hashed);
    return feed;
}

/// Whether a catalog member holds a value: null, false, 0 and empty values stand for none.
inline bool syminfo_value_given(const Json* value) {
    using Kind = Json::Kind;
    if (!value) return false;
    if (value->kind == Kind::Bool) return value->value == "true";
    if (value->kind == Kind::Number) return std::strtod(value->value.c_str(), nullptr) != 0.0;
    return !value->value.empty() || !value->items.empty() || !value->members.empty();
}

/// The number a catalog value stands for: a JSON number, a numeric text or a bool. nullopt for
/// any other value.
inline std::optional<double> syminfo_number(const Json& value) {
    using Kind = Json::Kind;
    if (value.kind == Kind::Bool) return value.value == "true" ? 1.0 : 0.0;
    if (value.kind == Kind::Number) return std::strtod(value.value.c_str(), nullptr);
    if (value.kind != Kind::String) return std::nullopt;
    try {
        return symbol_double(value.value);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

/// The integer a JSON number spells without a fraction or an exponent, below 2^53 in magnitude:
/// the numbers a JSON reader takes as integers. nullopt for any other value.
inline std::optional<std::int64_t> plain_json_integer(const Json& value) {
    if (value.kind != Json::Kind::Number || value.value.find_first_of(".eE") != std::string::npos)
        return std::nullopt;
    // The parser admits only -?(0|[1-9][0-9]*) here, and 2^53 has sixteen digits.
    const std::size_t sign = value.value.front() == '-' ? 1 : 0;
    if (value.value.size() - sign > 16)
        return std::nullopt;
    const auto parsed = std::stoll(value.value);
    if (parsed < -symbol_stamp_max || parsed > symbol_stamp_max)
        return std::nullopt;
    return parsed;
}

/// Every other text and number of a symbol's record, in the record's own order, as the engine's
/// report hands them over. A name in @p checked is read by its own rule; an empty name or text, a
/// number that is not finite and a text with NUL set nothing, and neither does any other value.
inline std::vector<SymbolFact> other_fields(const Json& record, const JsonMemberOrder& order,
                                            const std::set<std::string_view>& checked) {
    JsonMemberOrder local;
    if (order.empty()) // A directly constructed object only has its map order.
        for (const auto& member : record.members) local.push_back(&member);
    std::vector<SymbolFact> result;
    for (const auto* member : order.empty() ? local : order) {
        const auto& [key, value] = *member;
        if (record.find(key) != &value || key.empty() || key.find('\0') != std::string::npos ||
            checked.count(key))
            continue;
        if (value.kind == Json::Kind::String) {
            if (!value.value.empty() && value.value.find('\0') == std::string::npos)
                result.push_back({key, value.value});
        } else if (value.kind == Json::Kind::Number) {
            const auto number = *syminfo_number(value);
            if (std::isfinite(number)) result.push_back({key, number});
        }
    }
    return result;
}

/// Exchange-local days that a market's session text does not describe.
struct SessionDates final {
    /// Days with other hours: the date as yyyymmdd and that day's session text.
    std::vector<std::pair<std::int32_t, std::string>> corrections;
    /// Days without trading, as yyyymmdd.
    std::vector<std::int32_t> holidays;
};

/// Reads `session_corrections`, a list of [yyyymmdd, hours] pairs, and `session_holidays`, a
/// list of yyyymmdd numbers. @p refuse is called with what is wrong and must throw.
template <typename Refuse>
inline SessionDates read_session_dates(const Json& info, const Refuse& refuse) {
    const auto each_row = [&](const std::string& name, const auto& read) {
        const auto* rows = info.find(name);
        if (!rows) return;
        if (rows->kind != Json::Kind::Array)
            refuse(name + " must be an array");
        for (const auto& row : rows->items)
            read(row, name);
    };
    const auto date = [&](const Json& value, const std::string& name) {
        const auto day = plain_json_integer(value).value_or(0);
        if (day < 10000101 || day > 99991231)
            refuse(name + " must name each day as a yyyymmdd number");
        return static_cast<std::int32_t>(day);
    };
    SessionDates result;
    each_row("session_corrections", [&](const Json& row, const std::string& name) {
        if (row.kind != Json::Kind::Array || row.items.size() != 2 ||
            row.items[1].kind != Json::Kind::String ||
            row.items[1].value.find('\0') != std::string::npos)
            refuse(name + " must hold [yyyymmdd, hours] pairs");
        result.corrections.emplace_back(date(row.items[0], name), row.items[1].value);
    });
    each_row("session_holidays", [&](const Json& row, const std::string& name) {
        result.holidays.push_back(date(row, name));
    });
    return result;
}

/// Names the `_pineforge_runner_syminfo` members of a requested symbol, which have no effect: a
/// warning, or a refusal while PINEFORGE_STRICT_METADATA is on.
inline void report_syminfo_overrides(const Json* runner, const JsonMemberOrder& order,
                                    std::string_view feed) {
    using Kind = Json::Kind;
    if (!runner || runner->kind != Kind::Object) return;
    std::vector<std::string_view> keys;
    const bool has_type = syminfo_value_given(runner->find("type"));
    if (has_type) keys.emplace_back("type");
    if (const auto* strings = runner->find("strings"); strings && strings->kind == Kind::Object) {
        JsonMemberOrder local;
        if (order.empty()) // A directly constructed object only has its map order.
            for (const auto& member : strings->members) local.push_back(&member);
        for (const auto* member : order.empty() ? local : order) {
            const auto& [key, value] = *member;
            if (strings->find(key) == &value && !(has_type && key == "type") &&
                value.kind != Kind::Null && !(value.kind == Kind::String && value.value.empty()))
                keys.emplace_back(key);
        }
    }
    if (keys.empty()) return;
    std::string message = "pineforge-hpo does not apply syminfo key(s)";
    if (!feed.empty()) message.append(" of feed ").append(feed);
    message.append(": ").append(keys.front());
    for (std::size_t i = 1; i < keys.size(); ++i)
        message.append(", ").append(keys[i]);
    if (const char* setting = std::getenv("PINEFORGE_STRICT_METADATA")) {
        const std::string_view strict(setting);
        if (strict == "1" || strict == "true" || strict == "yes" || strict == "on")
            throw TypedHpoError<std::invalid_argument>(
                "hpo_study_spec_invalid", {{"reason", "syminfo_override_unsupported"}}, message);
    }
    cli::say("warning: " + message + "; the results do not apply them.");
}

// Use the setting-name table's 70% common-subsequence rule for the two index
// fields. Symbol names, timeframes and user metadata are not index fields.
inline void report_index_names(const Json& document) {
    constexpr std::string_view fields[] = {"symbols", "own_feeds"};
    for (const auto& member : document.members) {
        const auto& name = member.first;
        if (std::find(std::begin(fields), std::end(fields), name) != std::end(fields))
            continue;
        std::string_view nearest;
        std::size_t best = 0, length = 1;
        for (const auto field : fields) {
            const auto total = name.size() + field.size();
            if (20 * std::min(name.size(), field.size()) < 7 * total) continue;
            std::vector<std::size_t> matches(field.size() + 1);
            for (char c : name) {
                std::size_t diagonal = 0;
                for (std::size_t i = 0; i < field.size(); ++i) {
                    const auto above = matches[i + 1];
                    matches[i + 1] = c == field[i] ? diagonal + 1 : std::max(above, matches[i]);
                    diagonal = above;
                }
            }
            const auto count = matches.back();
            if (20 * count >= 7 * total && count * length > best * total) {
                best = count;
                length = total;
                nearest = field;
            }
        }
        auto message = "warning: symbol_feeds: " + dump_json(Json::string(name)) +
                       " is unknown and was ignored.";
        if (!nearest.empty()) message += " Did you mean \"" + std::string(nearest) + "\"?";
        cli::say(message);
    }
}

inline SymbolFeeds load_symbol_feeds(const Json& document, const std::filesystem::path& directory,
                                     RequestFeedLimits limits = {},
                                     const JsonMemberOrder& order = {}) {
    if (document.kind == Json::Kind::Object) report_index_names(document);
    const auto* symbols = document.kind == Json::Kind::Object ? document.find("symbols") : nullptr;
    if (!symbols || symbols->kind != Json::Kind::Object)
        symbol_feed_error("the index must be {\"symbols\": {...}}");
    if (symbols->members.size() > limits.max_symbols)
        symbol_feed_error("more than " + std::to_string(limits.max_symbols) + " symbols");
    SymbolFeeds result;
    std::size_t total = 0;
    const auto load_feeds = [&](const Json& feeds, const std::string& owner) {
        if (feeds.kind != Json::Kind::Object)
            symbol_feed_error(owner + ": feeds must be an object");
        total += feeds.members.size();
        if (total > limits.max_feeds)
            symbol_feed_error("more than " + std::to_string(limits.max_feeds) + " feeds (" +
                              owner + ")");
        std::map<std::string, std::filesystem::path> named;
        for (const auto& feed : feeds.members) {
            const auto timeframe = symbol_timeframe(feed.first, owner + "@" + feed.first);
            if (named.count(timeframe))
                symbol_feed_error(owner + ": two feeds at timeframe " + timeframe);
            if (feed.second.kind != Json::Kind::String || feed.second.value.empty() ||
                feed.second.value.find('\0') != std::string::npos)
                symbol_feed_error(owner + "@" + timeframe + ": the feed must name a CSV file");
            named.emplace(timeframe, directory / feed.second.value);
        }
        std::vector<SymbolFeed> loaded;
        for (const auto& feed : named) {
            if (limits.check_input)
                limits.check_input(feed.second);
            loaded.push_back(load_symbol_feed(feed.second, owner, feed.first, limits));
        }
        return loaded;
    };
    for (const auto& item : symbols->members) {
        SymbolData symbol;
        symbol.symbol = symbol_text(Json::string(item.first), "a symbol");
        const auto& entry = item.second;
        if (entry.kind != Json::Kind::Object ||
            std::any_of(entry.members.begin(), entry.members.end(), [](const auto& member) {
                return member.first != "syminfo" && member.first != "feeds";
            }))
            symbol_feed_error(symbol.symbol +
                              ": an entry is {\"feeds\": {...}, \"syminfo\": {...}}");
        const auto* info = entry.find("syminfo");
        if (info && info->kind != Json::Kind::Null) {
            if (info->kind == Json::Kind::Object && info->find("syminfo"))
                info = info->find("syminfo");
            if (info->kind != Json::Kind::Object)
                symbol_feed_error(symbol.symbol + ": syminfo must be an object");
            // The members, and their order, that the engine's own report reads.
            const std::set<std::string_view> checked = {
                "tickerid", "type", "timezone", "country", "session", "currency",
                "regular_hours", "extended_hours", "pro_name", "mintick", "pointvalue"};
            for (const std::string name :
                 {"tickerid", "type", "timezone", "country", "session", "currency",
                  "regular_hours", "extended_hours", "pro_name", "mintick", "pointvalue"}) {
                const auto* value = info->find(name);
                if (!value || value->kind == Json::Kind::Null ||
                    (value->kind == Json::Kind::String && value->value.empty()))
                    continue;
                if (name == "mintick" || name == "pointvalue") {
                    double number = 0;
                    try {
                        number = symbol_number(*value, name);
                    } catch (const std::exception&) {
                        symbol_feed_error(symbol.symbol + ": syminfo." + name +
                                          " must be a positive finite number, got " +
                                          dump_json(*value).substr(0, 80));
                    }
                    symbol.facts.push_back({name, number});
                } else {
                    // Hours may name many early closes.
                    const bool hours = name == "session" || name == "regular_hours" ||
                                       name == "extended_hours";
                    symbol.facts.push_back(
                        {name == "tickerid" ? "canonical" : name,
                         symbol_text(*value, symbol.symbol + ": syminfo." + name,
                                     hours ? 65536 : 256)});
                }
            }
            const auto dates = read_session_dates(*info, [&](const std::string& why) {
                symbol_feed_error(symbol.symbol + ": syminfo." + why);
            });
            for (const auto& [date, hours] : dates.corrections)
                symbol.facts.push_back({"session_corrections", std::to_string(date) + '=' + hours});
            for (const auto date : dates.holidays)
                symbol.facts.push_back({"session_holidays", std::to_string(date)});
            // Then every other text and number of the record and of its syminfo_metadata table.
            const auto* table = info->find("syminfo_metadata");
            const auto* numbers = table && table->kind == Json::Kind::Object ? table : nullptr;
            for (const auto* record : {info, numbers})
                if (record)
                    for (auto& fact : other_fields(*record, order, checked))
                        symbol.facts.push_back(std::move(fact));
            report_syminfo_overrides(info->find("_pineforge_runner_syminfo"), order, symbol.symbol);
        }
        if (const auto* feeds = entry.find("feeds"))
            symbol.feeds = load_feeds(*feeds, symbol.symbol);
        result.push_back(std::move(symbol));
    }
    // The chart's own bars of other timeframes: the entry without a symbol.
    if (const auto* own_feeds = document.find("own_feeds")) {
        SymbolData chart;
        chart.feeds = load_feeds(*own_feeds, "own_feeds");
        if (!chart.feeds.empty())
            result.push_back(std::move(chart));
    }
    return result;
}

inline SymbolFeeds load_symbol_feeds(const std::filesystem::path& path,
                                     RequestFeedLimits limits = {}) {
    if (limits.check_input)
        limits.check_input(path);
    std::ifstream input(path, std::ios::binary);
    if (!input)
        symbol_feed_error(path.string() + ": " + std::strerror(errno));
    std::string bytes;
    char buffer[8192];
    while (input.read(buffer, sizeof(buffer)) || input.gcount() != 0)
        bytes.append(buffer, static_cast<std::size_t>(input.gcount()));
    if (input.bad())
        symbol_feed_error(path.string() + ": cannot read symbol index");
    JsonMemberOrder order;
    Json document;
    try {
        document = parse_editor_json(bytes, std::numeric_limits<std::size_t>::max(), &order);
    } catch (const std::exception& error) {
        symbol_feed_error(path.string() + " is not JSON: " + error.what());
    }
    return load_symbol_feeds(document, path.parent_path(), limits, order);
}

/// Digest of plain bars: the domain with its terminating NUL, then per bar five little-endian
/// binary64 values and the time.
template <class Bars>
inline std::string bar_values_sha256(const Bars& bars, const char* domain) {
    Sha256 hasher;
    hasher.update(domain, std::strlen(domain) + 1);
    std::string bytes;
    for (std::size_t index = 0; index < bars.size(); ++index) {
        const auto& bar = bars.data()[index];
        bytes.clear();
        for (const auto value : {bar.open, bar.high, bar.low, bar.close, bar.volume}) {
            std::uint64_t bits = 0;
            std::memcpy(&bits, &value, sizeof(bits));
            symbol_hash_integer(bytes, bits);
        }
        symbol_hash_integer(bytes, static_cast<std::uint64_t>(bar.timestamp));
        hasher.update(bytes.data(), bytes.size());
    }
    return hasher.hex_digest();
}

/// The chart symbol's own finer bars for its `request.security` calls.
struct AuxSecurityFeed {
    std::shared_ptr<const Dataset> bars;
    std::string input_tf;
};

inline Json symbol_feeds_record(const SymbolFeeds& symbols, const AuxSecurityFeed& finer = {}) {
    const auto bars_record = [](const pf_bar_t* bars, std::size_t count, std::string digest) {
        auto value = object_json();
        value.members["bars"] = Json::number(std::to_string(count));
        value.members["source_values_sha256"] = Json::string(std::move(digest));
        if (count) {
            value.members["first_ts"] = Json::number(std::to_string(bars[0].timestamp));
            value.members["last_ts"] = Json::number(std::to_string(bars[count - 1].timestamp));
        }
        return value;
    };
    auto record = object_json();
    record.members["canonicalization"] = Json::string(symbol_feed_canonicalization);
    if (finer.bars) {
        // The digest that the engine's own report gives for the same file.
        auto value = bars_record(finer.bars->data(), finer.bars->size(),
                                 bar_values_sha256(*finer.bars, "pineforge:ohlcv:barc-le:v1"));
        value.members["input_tf"] = Json::string(finer.input_tf);
        record.members["aux_security_feed"] = std::move(value);
    }
    auto entries = object_json();
    for (const auto& symbol : symbols) {
        auto feeds = object_json();
        for (const auto& feed : symbol.feeds)
            feeds.members[feed.timeframe] =
                bars_record(feed.bars.data(), feed.bars.size(), feed.source_values_sha256);
        if (symbol.symbol.empty()) {
            record.members["own_feeds"] = std::move(feeds);
            continue;
        }
        auto entry = object_json();
        auto facts = object_json();
        for (const auto& fact : symbol.facts) {
            auto value = std::holds_alternative<double>(fact.value) ?
                scalar_json(std::get<double>(fact.value)) :
                Json::string(std::get<std::string>(fact.value));
            // One fact a day: the record keeps the days as a list.
            if (fact.field == "session_corrections" || fact.field == "session_holidays") {
                auto& days = facts.members[fact.field];
                days.kind = Json::Kind::Array;
                days.items.push_back(std::move(value));
            } else {
                facts.members[fact.field] = std::move(value);
            }
        }
        entry.members["facts"] = std::move(facts);
        entry.members["feeds"] = std::move(feeds);
        entries.members[symbol.symbol] = std::move(entry);
    }
    record.members["symbols"] = std::move(entries);
    return record;
}

inline SymbolFeeds symbol_feeds_from_spec(const Json& document,
                                         const std::filesystem::path& spec,
                                         RequestFeedLimits limits = {},
                                         const JsonMemberOrder& order = {}) {
    if (const auto* source = document.find("symbol_feeds"); source &&
        source->kind != Json::Kind::Null) {
        return source->kind == Json::Kind::String ?
            load_symbol_feeds(spec.parent_path() / source->value, limits) :
            load_symbol_feeds(*source, spec.parent_path(), limits, order);
    }
    return {};
}

inline SymbolFeeds load_symbol_feeds_spec(const std::filesystem::path& spec,
                                          RequestFeedLimits limits = {}) {
    JsonMemberOrder order;
    const auto document = read_study_spec(spec, &order);
    return symbol_feeds_from_spec(document, spec, limits, order);
}

/// The finer feed of the study's one dataset, or none.
inline AuxSecurityFeed aux_security_feed_from_spec(const Json& document,
                                                   const std::filesystem::path& spec,
                                                   const RequestFeedLimits& limits = {}) {
    const auto* datasets = document.find("datasets");
    if (!datasets || datasets->kind != Json::Kind::Array || datasets->items.empty() ||
        datasets->items.front().kind != Json::Kind::Object)
        return {};
    const auto& dataset = datasets->items.front();
    const auto* path = dataset.find("aux_security_feed");
    if (!path)
        return {};
    const auto timeframe = field(dataset, "aux_security_input_tf").text();
    if (limits.check_input)
        limits.check_input(spec.parent_path() / path->text());
    return {std::make_shared<const Dataset>(with_time_notice(
                Dataset::load_csv(spec.parent_path() / path->text(), timeframe))),
            timeframe};
}

inline Json space_with_symbol_feeds(const std::filesystem::path& spec,
                                   const std::filesystem::path& override_index = {},
                                   RequestFeedLimits limits = {}) {
    JsonMemberOrder order;
    const auto document = read_study_spec(spec, &order);
    // warm-encode needs only the space, but must preserve the files for the next run.
    if (limits.check_input) {
        const auto protect = [&](const Json& owner, const char* key) {
            if (owner.kind != Json::Kind::Object)
                return;
            const auto* value = owner.find(key);
            if (!value || value->kind != Json::Kind::String || value->value.empty())
                return;
            const auto path = spec.parent_path() / value->value;
            limits.check_input(path);
            if (std::string_view(key) == "ohlcv_bin")
                limits.check_input(path.string() + ".json");
            if (std::string_view(key) == "artifact") {
                limits.check_input(path.parent_path() / "manifest.json");
                limits.check_input(path.parent_path() / "provenance.json");
            }
        };
        if (const auto* strategies = document.find("strategies"))
            for (const auto& strategy : strategies->items) {
                protect(strategy, "source");
                protect(strategy, "artifact");
            }
        if (const auto* datasets = document.find("datasets"))
            for (const auto& dataset : datasets->items) {
                protect(dataset, "ohlcv");
                protect(dataset, "ohlcv_bin");
            }
        if (const auto* sampler = document.find("sampler");
            sampler && sampler->kind == Json::Kind::Object)
            if (const auto* config = sampler->find("config"))
                protect(*config, "candidates_file");
    }
    auto recorded = space_from_spec(document);
    const auto symbols = override_index.empty()
        ? symbol_feeds_from_spec(document, spec, limits, order)
        : load_symbol_feeds(override_index, limits);
    const auto finer = aux_security_feed_from_spec(document, spec, limits);
    if (!symbols.empty() || finer.bars)
        recorded.members["symbol_feeds"] = symbol_feeds_record(symbols, finer);
    return recorded;
}

}
