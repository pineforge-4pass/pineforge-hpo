#include "walk_account.hpp"

#include "continuation.hpp"

#include <pineforge/hpo/error.hpp>
#include <pineforge/hpo/return_stats.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

#include <sys/mman.h>
#include <unistd.h>

namespace pineforge::hpo::cli {
namespace {

constexpr double kNone = std::numeric_limits<double>::quiet_NaN();

[[noreturn]] void curve_failure(const std::string& what) {
    const int error = errno;
    throw TypedHpoError<std::runtime_error>(
        "hpo_output_io_failed", {},
        "cannot " + what + " the working file of the joined curve: " + std::strerror(error));
}

double number_of(const detail::Json& row, const char* name) {
    const auto& value = detail::field(row, name);
    return value.kind == detail::Json::Kind::Null ? kNone : value.real();
}

}  // namespace

std::string curve_row(std::size_t window, const pf_equity_point_t& point) {
    return "{\"window\": " + std::to_string(window) +
           ", \"time_ms\": " + std::to_string(point.time_ms) +
           ", \"equity\": " + json_number(point.equity) +
           ", \"open_profit\": " + json_number(point.open_profit) + "}";
}

std::string trade_row(std::size_t window, std::size_t n, const pf_trade_t& trade,
                      const TradeNames& names) {
    return JsonObject()
        .integer("window", window)
        .integer("n", n)
        .text("side", trade.is_long ? "long" : "short")
        .integer("entry_time", trade.entry_time)
        .integer("exit_time", trade.exit_time)
        .number("entry_price", trade.entry_price)
        .number("exit_price", trade.exit_price)
        .number("qty", trade.qty)
        .number("pnl", trade.pnl)
        .number("pnl_pct", trade.pnl_pct)
        .number("max_runup", trade.max_runup)
        .number("max_drawdown", trade.max_drawdown)
        .number("commission", trade.commission)
        .integer("entry_bar_index", trade.entry_bar_index)
        .integer("exit_bar_index", trade.exit_bar_index)
        .boolean("open_at_end", trade.open_at_end != 0)
        .number("entry_commission", trade.entry_commission)
        .text("entry_id", names.entry_id)
        .text("entry_comment", names.entry_comment)
        .text("exit_id", names.exit_id)
        .text("exit_comment", names.exit_comment)
        .str();
}

WalkAccount::WalkAccount(const std::filesystem::path& folder, std::string chart_timezone)
    : chart_timezone_(std::move(chart_timezone)) {
    std::string name = (folder / ".curve-XXXXXX").string();
    curve_ = ::mkstemp(name.data());
    if (curve_ < 0)
        curve_failure("make");
    ::unlink(name.c_str());
}

WalkAccount::~WalkAccount() { ::close(curve_); }

void WalkAccount::add_point(const pf_equity_point_t& point) {
    if (points_ == 0) {
        start_capital_ = capital_ = point.equity;
        first_ms_ = point.time_ms;
    }
    last_ms_ = point.time_ms;
    ++points_;
    unwritten_.push_back({point.time_ms, point.equity});
    if (unwritten_.size() == 4096)
        write_curve();
    const double fall = peak_ - point.equity;
    count_fall(fall, peak_ > 0.0 ? fall / peak_ * 100.0 : 0.0);
    window_peak_ = std::max(window_peak_, point.equity - std::max(point.open_profit, 0.0));
}

void WalkAccount::read_point(const std::string& row) {
    const auto point = detail::parse_json(row);
    add_point({detail::json_integer(detail::field(point, "time_ms")), number_of(point, "equity"),
               number_of(point, "open_profit")});
}

void WalkAccount::end_window(const detail::Json& window) {
    const auto& metrics = detail::field(window, "metrics");
    if (metrics.kind != detail::Json::Kind::Null) {
        const auto figure = [&metrics](const char* name) { return number_of(metrics, name); };
        const auto count = [&figure](const char* name) {
            return static_cast<std::int64_t>(figure(name));
        };
        // The report's net profit has only the closed trades and what the open ones have cost.
        net_profit_ += figure("metrics.all.net_profit") + figure("metrics.equity.open_pl");
        gross_profit_ += figure("metrics.all.gross_profit");
        gross_loss_ += figure("metrics.all.gross_loss");
        trades_ += count("metrics.all.num_trades");
        wins_ += count("metrics.all.num_wins");
        losses_ += count("metrics.all.num_losses");
        even_ += count("metrics.all.num_even");
        count_fall(figure("metrics.equity.max_equity_drawdown"),
                   figure("metrics.equity.max_equity_drawdown_pct"));
    }
    open_trades_ += detail::json_integer(detail::field(window, "open_trades"));
    const auto& capital = detail::field(window, "capital_after");
    if (capital.kind == detail::Json::Kind::Number)
        capital_ = capital.real();
    peak_ = std::max({peak_, window_peak_, capital_.value_or(peak_)});
    window_peak_ = -std::numeric_limits<double>::infinity();
}

void WalkAccount::count_fall(double fall, double fall_pct) {
    largest_fall_ = std::max(largest_fall_, fall);
    largest_fall_pct_ = std::max(largest_fall_pct_, fall_pct);
}

void WalkAccount::write_curve() {
    const char* bytes = reinterpret_cast<const char*>(unwritten_.data());
    std::size_t left = unwritten_.size() * sizeof(Point);
    while (left != 0) {
        const auto count = ::write(curve_, bytes, left);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            curve_failure("write");
        bytes += count;
        left -= static_cast<std::size_t>(count);
    }
    unwritten_.clear();
}

void WalkAccount::describe(JsonObject& out) {
    out.number("start_capital", start_capital_)
        .number("end_capital", capital_)
        .number("net_profit", net_profit_)
        .number("net_profit_pct", net_profit_ / start_capital_.value_or(kNone) * 100.0)
        .number("max_equity_drawdown", largest_fall_)
        .number("max_equity_drawdown_pct", largest_fall_pct_)
        .integer("num_trades", trades_)
        .integer("num_wins", wins_)
        .integer("num_losses", losses_)
        .integer("num_even", even_)
        .integer("open_trades", open_trades_)
        .number("gross_profit", gross_profit_)
        .number("gross_loss", gross_loss_)
        .number("profit_factor", gross_loss_ > 0.0 ? gross_profit_ / gross_loss_ : kNone);
    add_ratios(out);
}

void WalkAccount::add_ratios(JsonObject& out) {
    AccountRatios ratios;
    if (points_ != 0) {
        write_curve();
        std::vector<ChartMonth> months;
        if (!is_utc_chart_timezone(chart_timezone_))
            months = chart_months(chart_timezone_, first_ms_, last_ms_);
        const std::size_t bytes = points_ * sizeof(Point);
        void* const mapped = ::mmap(nullptr, bytes, PROT_READ, MAP_SHARED, curve_, 0);
        if (mapped == MAP_FAILED)
            curve_failure("read");
        ratios = compute_account_ratios(
            make_equity_points_view(static_cast<const Point*>(mapped), points_, &Point::time_ms,
                                    &Point::equity),
            *start_capital_, *capital_, chart_timezone_, &months);
        ::munmap(mapped, bytes);
    }
    out.number("sharpe_monthly", ratios.sharpe_monthly)
        .number("sortino_monthly", ratios.sortino_monthly)
        .number("sharpe_bar", ratios.sharpe_bar)
        .number("sortino_bar", ratios.sortino_bar)
        .number("cagr", ratios.cagr);
}

}  // namespace pineforge::hpo::cli
