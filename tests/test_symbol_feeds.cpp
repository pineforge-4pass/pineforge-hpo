#include "symbol_feeds.hpp"
#include "moment.hpp"
#include <pineforge/hpo/trial_executor.hpp>

#include <cstdint>
#include <filesystem>
#include <future>
#include <iostream>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace pfh = pineforge::hpo;
namespace detail = pineforge::hpo::detail;

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

void check_window_bounds() {
    // The gap between these two openings is not the length of either bar.
    constexpr std::int64_t last = 1'705'363'200'000;  // January 16, 2024 UTC
    constexpr std::int64_t end = last + 86'400'000;
    std::vector<pf_bar_t> rows(2);
    rows.front().timestamp = last - 4 * 86'400'000;
    rows.back().timestamp = last;
    const pfh::Dataset chart(std::move(rows));
    const auto upper = [&](std::int64_t value, const std::string& frame) {
        return pfh::cli::normalize_moment_ms("window_end_ms", value, chart, true, frame);
    };
    require(upper(20240117, "1D") == end && upper(end / 1000, "D") == end,
            "the last daily bar's exclusive end was not recognised");
    require(upper(20240117, "60") == end && upper(20240118, "1D") == end + 86'400'000,
            "a date outside the chart was taken as milliseconds");
    require(pfh::cli::normalize_moment_ms("window_start_ms", 20240117, chart) == end,
            "the next day's start was read differently from the previous day's end");
    std::vector<pf_bar_t> old_rows(2);
    old_rows.front().timestamp = 86'400'000;
    old_rows.back().timestamp = last;
    const pfh::Dataset long_chart(std::move(old_rows));
    constexpr auto limit = 4'102'444'800'000LL;
    require(pfh::cli::normalize_moment_ms("window_end_ms", limit, long_chart, true, "D") == limit,
            "the exclusive end of 2099 moved into 1970");
    require(pfh::cli::normalize_moment_ms("trade_start_ms", 20240112, long_chart) ==
                last - 4 * 86'400'000,
            "a valid date lost to seconds on a chart spanning both readings");
    const auto fraction = last * 1000 - 1;
    require(upper(fraction, "60") == last - 1 &&
                pfh::cli::normalize_moment_ms("window_start_ms", fraction, chart) == last,
            "fractional milliseconds widened the window");
}

int main(int argc, char** argv) {
    const auto directory = std::filesystem::temp_directory_path() /
                           ("pfh-feeds-" + std::to_string(::getpid()));
    try {
        require(argc == 3, "expected complete and legacy strategy plugins");
        check_window_bounds();
        std::filesystem::create_directories(directory);
        const auto csv = directory / "feed.csv";
        std::ofstream(csv) << "timestamp,open,high,low,close,volume\n"
                             "1700000000000,10,11,9,10,\n"
                             "1700000060000,20,21,19,20,NaN\n";
        const auto empty_feed = directory / "empty.csv";
        std::ofstream(empty_feed) << "timestamp,open,high,low,close\n";
        constexpr std::size_t expected_max_symbols = 256;
        constexpr std::size_t expected_max_feeds = 256;
        constexpr std::size_t expected_max_bars_per_feed =
            static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());
        const detail::RequestFeedLimits default_limits;
        require(default_limits.max_symbols == expected_max_symbols &&
                    default_limits.max_feeds == expected_max_feeds &&
                    default_limits.max_bars_per_feed == expected_max_bars_per_feed,
                "RequestFeedLimits defaults changed");
        const auto make_object = [] {
            detail::Json object;
            object.kind = detail::Json::Kind::Object;
            return object;
        };
        const auto make_symbol_index = [&](std::size_t count) {
            auto document = make_object();
            auto symbols = make_object();
            for (std::size_t index = 0; index < count; ++index)
                symbols.members.emplace("S" + std::to_string(index), make_object());
            document.members.emplace("symbols", std::move(symbols));
            return document;
        };
        const auto accepted_symbols =
            detail::load_symbol_feeds(make_symbol_index(expected_max_symbols), directory,
                                      default_limits);
        require(accepted_symbols.size() == expected_max_symbols,
                "256 empty symbols were not accepted");
        const auto require_index_limit_refusal =
            [&](detail::Json document, const std::string& expected, const std::string& message) {
                bool refused = false;
                try {
                    detail::load_symbol_feeds(document, directory, default_limits);
                } catch (const pfh::TypedHpoError<std::invalid_argument>& error) {
                    refused = error.code() == "hpo_study_spec_invalid" &&
                              std::string(error.what()) == expected;
                }
                require(refused, message);
            };
        require_index_limit_refusal(make_symbol_index(expected_max_symbols + 1),
                                    "--symbol-feeds: more than 256 symbols",
                                    "257 empty symbols did not receive the typed refusal");
        auto raised_symbol_limits = default_limits;
        raised_symbol_limits.max_symbols = expected_max_symbols + 1;
        require(detail::load_symbol_feeds(make_symbol_index(expected_max_symbols + 1), directory,
                                           raised_symbol_limits)
                        .size() == expected_max_symbols + 1,
                "raised symbol limit did not accept 257 empty symbols");
        const auto make_feed_index = [&](std::size_t count) {
            auto document = make_object();
            auto symbols = make_object();
            auto symbol = make_object();
            auto feeds = make_object();
            for (std::size_t index = 1; index <= count; ++index)
                feeds.members.emplace(std::to_string(index), detail::Json::string("empty.csv"));
            symbol.members.emplace("feeds", std::move(feeds));
            symbols.members.emplace("E", std::move(symbol));
            document.members.emplace("symbols", std::move(symbols));
            return document;
        };
        const auto accepted_feeds =
            detail::load_symbol_feeds(make_feed_index(expected_max_feeds), directory,
                                      default_limits);
        require(accepted_feeds.size() == 1 &&
                    accepted_feeds.front().feeds.size() == expected_max_feeds,
                "256 feeds were not accepted");
        require_index_limit_refusal(make_feed_index(expected_max_feeds + 1),
                                    "--symbol-feeds: more than 256 feeds (E)",
                                    "257 feeds did not receive the typed refusal");
        auto raised_feed_limits = default_limits;
        raised_feed_limits.max_feeds = expected_max_feeds + 1;
        const auto raised_feeds =
            detail::load_symbol_feeds(make_feed_index(expected_max_feeds + 1), directory,
                                      raised_feed_limits);
        require(raised_feeds.size() == 1 &&
                    raised_feeds.front().feeds.size() == expected_max_feeds + 1,
                "raised feed limit did not accept 257 feeds");
        const auto index = directory / "index.json";
        const std::string document = R"({"symbols":{"BINANCE:ETHUSDT":{
            "syminfo":{"tickerid":"BINANCE:ETHUSDT","type":"crypto","mintick":0.01},
            "feeds":{"1":"feed.csv"}}}})";
        std::ofstream(index) << document;
        const auto symbols = std::make_shared<const pfh::SymbolFeeds>(
            detail::load_symbol_feeds(index));
        require(symbols->size() == 1 && symbols->front().feeds.front().bars.size() == 2,
                "index did not load both bars");
        require(std::isnan(symbols->front().feeds.front().bars.front().volume),
                "missing volume is not na");
        const auto capacity_csv = directory / "capacity.csv";
        std::ofstream(capacity_csv) << "\xef\xbb\xbftimestamp,open,high,low,close,note\r\n"
                                      "1700000000000,10,11,9,10,\"a\nb\"\r\n"
                                      "\r\n"
                                      "1700000060000,20,21,19,20,c\r\n"
                                      "1700000120000,30,31,29,30,d";
        detail::RequestFeedLimits capacity_limits;
        capacity_limits.max_bars_per_feed = 2;
        const auto capacity_feed = detail::load_symbol_feed(csv, "E", "1", capacity_limits);
        require(capacity_feed.bars.size() == 2 && capacity_feed.close_ms.size() == 2 &&
                    capacity_feed.bars.capacity() == 2 && capacity_feed.close_ms.capacity() == 2,
                "two-row feed did not meet the exact bar boundary");
        bool bar_limited = false;
        try {
            detail::load_symbol_feed(capacity_csv, "E", "1", capacity_limits);
        } catch (const pfh::TypedHpoError<std::invalid_argument>& error) {
            bar_limited =
                error.code() == "hpo_study_spec_invalid" &&
                std::string(error.what()) ==
                    "--symbol-feeds: feed E@1 (" + capacity_csv.string() +
                        "): exceeds request-feed bar-count limit of 2";
        }
        require(bar_limited, "three-row feed did not receive the exact bar-limit refusal");
        const auto capacity_csv_feed = detail::load_symbol_feed(capacity_csv, "E", "1");
        require(capacity_csv_feed.bars.size() == 3 && capacity_csv_feed.close_ms.size() == 3 &&
                    capacity_csv_feed.bars.capacity() == 3 &&
                    capacity_csv_feed.close_ms.capacity() == 3,
                "feed vectors retained growth capacity instead of one exact copy");
        detail::RequestFeedLimits bounded_limits;
        bounded_limits.max_symbols = 1;
        bounded_limits.max_feeds = 1;
        bounded_limits.max_bars_per_feed = 3;
        const auto bounded_symbols = detail::load_symbol_feeds(index, bounded_limits);
        require(detail::dump_json(detail::symbol_feeds_record(*symbols)) ==
                    detail::dump_json(detail::symbol_feeds_record(bounded_symbols)),
                "an explicit request-feed policy changed feed identity");
        const auto require_limit_refusal = [&](detail::RequestFeedLimits limits,
                                               const std::string& fragment) {
            bool limited = false;
            try {
                detail::load_symbol_feeds(index, limits);
            } catch (const std::invalid_argument& error) {
                limited = std::string(error.what()).find(fragment) != std::string::npos;
            }
            require(limited, "request-feed limit was not enforced: " + fragment);
        };
        auto symbol_limit = bounded_limits;
        symbol_limit.max_symbols = 0;
        require_limit_refusal(symbol_limit, "more than 0 symbols");
        auto feed_limit = bounded_limits;
        feed_limit.max_feeds = 0;
        require_limit_refusal(feed_limit, "more than 0 feeds");
        const auto fifo = directory / "feed.fifo";
        require(::mkfifo(fifo.c_str(), 0600) == 0, "cannot create streaming feed fixture");
        auto writer = std::async(std::launch::async, [&] {
            std::ifstream source(capacity_csv, std::ios::binary);
            std::ofstream target(fifo, std::ios::binary);
            target << source.rdbuf();
        });
        const auto streaming_feed = detail::load_symbol_feed(fifo, "E", "1");
        writer.get();
        require(streaming_feed.source_values_sha256 == capacity_csv_feed.source_values_sha256 &&
                    streaming_feed.close_ms == capacity_csv_feed.close_ms &&
                    streaming_feed.bars.size() == capacity_csv_feed.bars.size(),
                "streaming feed values or fingerprint changed");
        require(streaming_feed.bars.capacity() == 3 && streaming_feed.close_ms.capacity() == 3,
                "streaming feed vectors did not retain exact capacity");
        const auto record = detail::symbol_feeds_record(*symbols);
        require(detail::field(detail::field(record, "symbols"), "BINANCE:ETHUSDT")
                    .find("facts") != nullptr, "facts missing from fingerprint");
        std::vector<pf_bar_t> chart(2);
        for (std::size_t index = 0; index < chart.size(); ++index) {
            chart[index].open = chart[index].high = chart[index].low = chart[index].close = 1;
            chart[index].volume = 1;
            chart[index].timestamp = static_cast<std::int64_t>(index) * 60000;
        }
        auto dataset = std::make_shared<const pfh::Dataset>(std::move(chart));
        auto plugin = std::make_shared<const pfh::StrategyPlugin>(argv[1]);
        pfh::BacktestConfiguration config;
        config.input_timeframe = "1";
        config.script_timeframe = "1";
        config.bar_magnifier = true;
        config.magnifier_samples = 6;
        config.magnifier_distribution = PF_MAGNIFIER_TRIANGLE;
        config.symbol_feeds = symbols;
        pfh::TrialExecutor executor(plugin, dataset, config);
        std::filesystem::remove(csv);
        std::filesystem::remove(index);
        for (int candidate = 1; candidate <= 3; ++candidate) {
            const auto result = executor.execute({{"Length", std::to_string(candidate)}});
            require(result.succeeded(), result.error);
            require(result.report.net_profit == candidate + 130,
                    "fresh trial did not receive the preloaded feed");
        }
        std::vector<std::future<pfh::TrialExecutionResult>> workers;
        for (int candidate = 1; candidate <= 8; ++candidate) {
            workers.push_back(std::async(std::launch::async, [&, candidate] {
                return executor.execute({{"Length", std::to_string(candidate)}});
            }));
        }
        for (std::size_t candidate = 0; candidate < workers.size(); ++candidate) {
            const auto result = workers[candidate].get();
            require(result.succeeded() && result.report.net_profit == candidate + 131,
                    "parallel trial changed immutable feeds");
        }
        bool refused = false;
        try {
            pfh::TrialExecutor legacy(std::make_shared<const pfh::StrategyPlugin>(argv[2]),
                                      dataset, config);
        } catch (const std::runtime_error& error) {
            refused = std::string(error.what()).find("--symbol-feeds:") == 0;
        }
        require(refused, "missing setter did not fail initialization");
        config.script_timeframe = "5";
        refused = false;
        try {
            pfh::TrialExecutor aggregated(plugin, dataset, config);
        } catch (const std::invalid_argument& error) {
            refused = std::string(error.what()).find("chart's own bars") != std::string::npos;
        }
        require(refused, "aggregated chart did not fail initialization");
        for (const auto* bad : {
                 R"({"symbols":{"E":{"feeds":{"4h":"missing.csv"}}}})",
                 R"({"symbols":{"E":{"feeds":{"D":"missing.csv","1D":"missing.csv"}}}})",
                 R"({"symbols":{"E":{"syminfo":{"mintick":false}}}})",
                 R"({"symbols":{"E":{"syminfo":{"mintick":0}}}})",
                 R"({"symbols":{"E":{"syminfo":{"timezone":5}}}})",
                 R"({"symbols":{"E":{"feeds":[]}}})",
                 R"({"symbols":{"E":{"feed":{}}}})",
                 R"({"symbols":{"E\u0000":{"feeds":{}}}})",
                 R"({"symbols":{"E":{"syminfo":{"pointvalue":0}}}})",
                 R"({"symbols":{"E":{"syminfo":{"pointvalue":"2"}}}})",
                 R"({"symbols":{"E":{"syminfo":{"country":["TW"]}}}})",
                 R"({"symbols":{"E":{"syminfo":{"session_holidays":20291225}}}})",
                 R"({"symbols":{"E":{"syminfo":{"session_holidays":[20291225.5]}}}})",
                 R"({"symbols":{"E":{"syminfo":{"session_holidays":[1225]}}}})",
                 R"({"symbols":{"E":{"syminfo":{"session_corrections":[[20291224]]}}}})",
                 R"({"symbols":{"E":{"syminfo":{"session_corrections":[[20291224,845]]}}}})",
                 R"({"symbols":{"E":{"syminfo":{"session_corrections":[["1224","0845-1200"]]}}}})",
                 R"({"symbols":{},"own_feeds":[]})",
                 R"({"symbols":{},"own_feeds":{"4h":"missing.csv"}})",
                 R"({"symbols":{},"own_feeds":{"D":"missing.csv","1D":"missing.csv"}})",
                 R"({"symbols":{},"own_feeds":{"1D":"missing.csv"}})",
                 R"({"symbols":{},"own_feeds":{"1D":5}})",
                 R"({"own_feeds":{}})",
                 R"({"symbols":[]})"}) {
            refused = false;
            try {
                detail::load_symbol_feeds(detail::parse_json(bad), directory);
            } catch (const std::invalid_argument& error) {
                refused = std::string(error.what()).find("--symbol-feeds:") == 0;
            }
            require(refused, std::string("invalid index accepted: ") + bad);
        }
        require(detail::symbol_bar_close(1706659200000LL, "1M") == 1709164800000LL,
                "calendar month did not clamp January 31 to leap February 29");
        require(detail::symbol_double("１２.٥") == 12.5 &&
                    detail::symbol_integer("\u00a0１７０_０００\u2007") == 170000,
                "Unicode decimal digits or whitespace differ from the harness");
        require(detail::symbol_numeric_cell("\x1c\x1d", true).empty(),
                "optional numeric cells did not mirror Python strip");
        refused = false;
        try {
            detail::symbol_double("\x1c" "12.5");
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        require(refused, "mandatory numeric cells accepted control separators");
        for (const auto* nothing : {R"({"symbols":{}})", R"({"symbols":{},"own_feeds":{}})"})
            require(detail::load_symbol_feeds(detail::parse_json(nothing), directory).empty(),
                    std::string("empty index is not a no-op: ") + nothing);

        // Every member that the engine's report installs for a requested symbol, in the report's
        // order whatever the file's order is, and the chart's own bars last, without a symbol.
        const auto text = [](const pfh::SymbolFact& fact) {
            return fact.field + '=' +
                   (std::holds_alternative<double>(fact.value)
                        ? detail::dump_json(detail::scalar_json(std::get<double>(fact.value)))
                        : std::get<std::string>(fact.value));
        };
        const auto everything = detail::parse_json(R"({
            "own_feeds": {"D": "empty.csv", "240": "empty.csv"},
            "symbols": {"E": {"syminfo": {
                "session_holidays": [20291225, 20300101],
                "session_corrections": [[20291224, "0845-1200"], [20291231, ""]],
                "pointvalue": 2.5, "mintick": 0.25, "pro_name": "TEST:E1!",
                "extended_hours": "0845-1345,1500-0500", "regular_hours": "0845-1345",
                "trading_hours": "regular", "currency": "TWD", "session": "0845-1345",
                "country": "TW", "timezone": "Asia/Taipei", "type": "futures",
                "tickerid": "TEST:E", "unrelated": 1, "flag": true, "nothing": null,
                "blank": "", "rows": [1],
                "syminfo_metadata": {"employees": 1500, "pointvalue": 9, "sector": "Energy"}},
                "feeds": {"1": "empty.csv"}}}})");
        const auto complete = detail::load_symbol_feeds(everything, directory);
        require(complete.size() == 2 && complete[0].symbol == "E" && complete[1].symbol.empty() &&
                    complete[1].facts.empty() && complete[1].feeds.size() == 2 &&
                    complete[1].feeds[0].timeframe == "1D" && complete[1].feeds[1].timeframe == "240",
                "the chart's own feeds did not follow the requested symbols");
        // The fields with a rule, the days, then every other text and number of the record and of
        // its syminfo_metadata table. A document built without the file's order has map order.
        const std::vector<std::string> expected_facts = {
            "canonical=TEST:E", "type=futures", "timezone=Asia/Taipei", "country=TW",
            "session=0845-1345", "currency=TWD", "regular_hours=0845-1345",
            "extended_hours=0845-1345,1500-0500", "pro_name=TEST:E1!", "mintick=0.25",
            "pointvalue=2.5", "session_corrections=20291224=0845-1200",
            "session_corrections=20291231=", "session_holidays=20291225",
            "session_holidays=20300101", "trading_hours=regular", "unrelated=1.0",
            "employees=1500.0", "sector=Energy"};
        std::vector<std::string> loaded_facts;
        for (const auto& fact : complete[0].facts)
            loaded_facts.push_back(text(fact));
        require(loaded_facts == expected_facts, "a requested symbol's facts differ");
        const auto complete_record = detail::symbol_feeds_record(complete);
        const auto& recorded = detail::field(
            detail::field(detail::field(complete_record, "symbols"), "E"), "facts");
        require(detail::field(complete_record, "symbols").members.size() == 1 &&
                    detail::dump_json(detail::field(recorded, "session_corrections")) ==
                        R"(["20291224=0845-1200","20291231="])" &&
                    detail::dump_json(detail::field(recorded, "session_holidays")) ==
                        R"(["20291225","20300101"])" &&
                    detail::field(recorded, "pointvalue").real() == 2.5,
                "the record does not hold every day and number of a requested symbol");
        require(detail::field(complete_record, "own_feeds").members.size() == 2 &&
                    detail::field(detail::field(complete_record, "own_feeds"), "1D").find("bars"),
                "the record does not hold the chart's own feeds");
        const auto complete_identity = detail::symbol_feeds_identity(&complete_record);
        auto without_own = everything;
        without_own.members.erase("own_feeds");
        const auto without_own_record =
            detail::symbol_feeds_record(detail::load_symbol_feeds(without_own, directory));
        require(without_own_record.find("own_feeds") == nullptr &&
                    detail::symbol_feeds_identity(&without_own_record) != complete_identity,
                "the chart's own feeds are not part of the identity");
        require_index_limit_refusal(
            [&] {
                auto document = make_feed_index(expected_max_feeds);
                document.members.emplace("own_feeds", detail::parse_json(R"({"1D":"empty.csv"})"));
                return document;
            }(),
            "--symbol-feeds: more than 256 feeds (own_feeds)",
            "the chart's own feeds were not counted among the feeds");
        // Session hours may list many early closes; other text keeps the short limit.
        const auto long_text = [&](const std::string& name, std::size_t length) {
            auto document = detail::parse_json(R"({"symbols":{"E":{"syminfo":{}}}})");
            document.members["symbols"].members["E"].members["syminfo"].members[name] =
                detail::Json::string(std::string(length, '1'));
            try {
                detail::load_symbol_feeds(document, directory);
                return true;
            } catch (const std::invalid_argument&) {
                return false;
            }
        };
        require(long_text("regular_hours", 65536) && long_text("extended_hours", 65536) &&
                    long_text("session", 65536) && !long_text("session", 65537) &&
                    !long_text("regular_hours", 65537) && long_text("country", 256) &&
                    !long_text("country", 257),
                "the length limits of a requested symbol's text differ");
        const auto tiny = detail::load_symbol_feeds(detail::parse_json(
            R"({"symbols":{"E":{"syminfo":{"mintick":5e-324}}}})"), directory);
        require(std::get<double>(tiny.front().facts.front().value) ==
                    std::numeric_limits<double>::denorm_min(),
                "positive subnormal mintick was refused or rounded");
        const auto tiny_record = detail::symbol_feeds_record(tiny);
        require(!detail::symbol_feeds_identity(&tiny_record).empty(),
                "subnormal mintick identity failed");
        auto malformed = detail::parse_json(
            R"({"symbols":{"E":{"syminfo":{"currency":"USDT"}}}})");
        malformed.members["symbols"].members["E"].members["syminfo"]
            .members["currency"] = detail::Json::string(std::string(1, '\xff'));
        refused = false;
        try {
            detail::load_symbol_feeds(malformed, directory);
        } catch (const std::invalid_argument& error) {
            refused = std::string(error.what()).find("E: syminfo.currency") != std::string::npos;
        }
        require(refused, "invalid fact UTF-8 did not name the symbol and fact");
        std::filesystem::remove_all(directory);
        std::cout << "PASS load once, immutable threaded trials, validation, calendar closes\n";
        return 0;
    } catch (const std::exception& error) {
        std::filesystem::remove_all(directory);
        std::cerr << error.what() << '\n';
        return 1;
    }
}
