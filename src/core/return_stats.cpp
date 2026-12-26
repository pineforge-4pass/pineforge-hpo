// X return statistics, legacy mode (contract pineforge-hpo-return-stats/v1).
//
// A pure reducer over a borrowed (time_ms, equity) array. It reads the engine-owned curve in
// place, keeps no state and uses only + - * / and sqrt in a fixed sequential order: ascending
// index, centred two-pass. Only the yearly growth of an account also takes a power from the C
// library, as the engine does. The return-statistics functions here allocate nothing; the
// return-block functions allocate their returned vectors and, in the reducer, one temporary
// layout of the same size. Build this translation
// unit with floating-point contraction and fast-math disabled (-fno-fast-math -ffp-contract=off);
// the product of a multiplication is always stored before it is added so that a conforming
// compiler has no expression to fuse, and the flags stay required for compilers that fuse across
// statements.
#include <pineforge/hpo/return_stats.hpp>

#include "civil_calendar.hpp"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>

#if defined(__FAST_MATH__) || (defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__)
#error "return_stats requires IEEE-754 semantics: build without -ffast-math or -ffinite-math-only"
#endif

static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559 &&
                  std::numeric_limits<double>::digits == 53,
              "return_stats requires IEEE-754 binary64");
static_assert(sizeof(std::int64_t) == 8, "return_stats reads 64-bit timestamps");
static_assert(FLT_EVAL_METHOD == 0,
              "return_stats requires binary64 evaluation without excess precision");

namespace pineforge::hpo {
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
// Both factors are exact in binary64, so the constant is exact: 31,557,600,000 ms.
constexpr double kMillisecondsPerYear = 365.25 * 86400.0 * 1000.0;
constexpr double kMonthsPerYear = 12.0;
constexpr std::uint64_t kMaxExactCount = std::uint64_t{1} << 53;
constexpr std::int64_t kMillisecondsPerDay = 86400000;
// Exclusive end of the supported UTC range, the first unsupported instant.
constexpr std::int64_t kUtcEndMs = kReturnStatsUtcMaxMs + 1;

constexpr std::array<std::string_view, kReturnStatsMetricCount> kMetricNames = {{
    "returns.bar.count",
    "returns.bar.skipped",
    "returns.bar.periods_per_year",
    "returns.bar.mean",
    "returns.bar.std",
    "returns.bar.sharpe_per_period",
    "returns.bar.skew",
    "returns.bar.kurt_raw",
    "returns.bar.status",
    "returns.monthly.count",
    "returns.monthly.skipped",
    "returns.monthly.periods_per_year",
    "returns.monthly.mean",
    "returns.monthly.std",
    "returns.monthly.sharpe_per_period",
    "returns.monthly.skew",
    "returns.monthly.kurt_raw",
    "returns.monthly.status",
}};

// ---------------------------------------------------------------------------------------------
// Borrowed input
// ---------------------------------------------------------------------------------------------

// An eight-byte copy that stays an inline load when the numeric flags include -fno-builtin,
// which would turn std::memcpy into a library call per point.
inline void copy_eight_bytes(void* destination, const unsigned char* source) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_memcpy(destination, source, 8);
#else
    std::memcpy(destination, source, 8);
#endif
}

class PointReader {
public:
    explicit PointReader(const EquityPointsView& view) noexcept
        : base_(static_cast<const unsigned char*>(view.records)),
          count_(view.count),
          stride_(view.stride),
          time_offset_(view.time_offset),
          equity_offset_(view.equity_offset) {}

    std::size_t size() const noexcept { return count_; }

    std::int64_t time_ms(std::size_t index) const noexcept {
        std::int64_t value;
        copy_eight_bytes(&value, base_ + index * stride_ + time_offset_);
        return value;
    }

    double equity(std::size_t index) const noexcept {
        double value;
        copy_eight_bytes(&value, base_ + index * stride_ + equity_offset_);
        return value;
    }

private:
    const unsigned char* base_;
    std::size_t count_;
    std::size_t stride_;
    std::size_t time_offset_;
    std::size_t equity_offset_;
};

// Structural validation only: it never reads the pointed-to memory.
bool view_is_usable(const EquityPointsView& view) noexcept {
    if (view.count == 0)
        return true;
    if (view.records == nullptr)
        return false;
    if (static_cast<std::uint64_t>(view.count) > kMaxExactCount)
        return false;
    constexpr std::size_t kValueSize = 8;
    if (view.time_offset > view.stride || view.stride - view.time_offset < kValueSize)
        return false;
    if (view.equity_offset > view.stride || view.stride - view.equity_offset < kValueSize)
        return false;
    return view.count <= std::numeric_limits<std::size_t>::max() / view.stride;
}

bool all_equities_finite(const PointReader& in) noexcept {
    for (std::size_t index = 0; index < in.size(); ++index) {
        if (!std::isfinite(in.equity(index)))
            return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Signed timestamp arithmetic and the calendar
// ---------------------------------------------------------------------------------------------

// minuend - subtrahend without signed overflow; false when the difference is not representable.
bool checked_difference(std::int64_t minuend,
                        std::int64_t subtrahend,
                        std::int64_t& result) noexcept {
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    if (subtrahend > 0 ? minuend < kMin + subtrahend : minuend > kMax + subtrahend)
        return false;
    result = minuend - subtrahend;
    return true;
}

// The UTC month of an instant, clamped to the supported range so that a point inside the month is
// supported by construction. False for an instant outside that range.
bool utc_month_containing(std::int64_t time_ms, ChartMonth& month) noexcept {
    if (time_ms < kReturnStatsUtcMinMs || time_ms >= kUtcEndMs)
        return false;
    month.month = detail::month_of_day(detail::floor_div(time_ms, kMillisecondsPerDay));
    month.begin_ms = std::max(detail::first_day_of_month(month.month) * kMillisecondsPerDay,
                              kReturnStatsUtcMinMs);
    month.end_ms = std::min(detail::first_day_of_month(month.month + 1) * kMillisecondsPerDay,
                            kUtcEndMs);
    return true;
}

// The same from a list of chart_months(). False for an instant that the list does not cover.
bool listed_month_containing(const std::vector<ChartMonth>& months,
                             std::int64_t time_ms,
                             ChartMonth& month) noexcept {
    const auto next = std::upper_bound(
        months.begin(), months.end(), time_ms,
        [](std::int64_t time, const ChartMonth& entry) { return time < entry.begin_ms; });
    if (next == months.begin() || time_ms >= (next - 1)->end_ms)
        return false;
    month = *(next - 1);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Returns
// ---------------------------------------------------------------------------------------------

enum class IntervalKind { Skipped, NonfiniteReturn, Valid };

// r = current / prior - 1 in binary64 for a positive prior; any other prior skips the interval.
// A current equity at or below zero is allowed. Inputs are finite, so a nonfinite result is a
// derived overflow and is never repaired, imputed or silently dropped.
IntervalKind classify_interval(double prior, double current, double& simple_return) noexcept {
    if (!(prior > 0.0))
        return IntervalKind::Skipped;
    const double ratio = current / prior;
    const double value = ratio - 1.0;
    if (!std::isfinite(value))
        return IntervalKind::NonfiniteReturn;
    simple_return = value;
    return IntervalKind::Valid;
}

// Adjacent curve points.
class BarWalk {
public:
    explicit BarWalk(const PointReader& in) noexcept : in_(in) {}

    template <typename Visit>
    bool operator()(Visit&& visit) const noexcept {
        const std::size_t count = in_.size();
        if (count < 2)
            return true;
        double prior = in_.equity(0);
        for (std::size_t index = 1; index < count; ++index) {
            const double current = in_.equity(index);
            visit(prior, current);
            prior = current;
        }
        return true;
    }

private:
    const PointReader& in_;
};

// Consecutive last points of calendar-month buckets, in UTC or, with a list of months, in the
// timezone that the list was made for. A bucket is a maximal run of consecutive points in one
// month, as in the engine's own monthly statistics: a month that a clock set back shows twice is
// two buckets only if a point lies between them. Returns false when a timestamp lies outside the
// supported UTC range or the list.
class MonthlyWalk {
public:
    MonthlyWalk(const PointReader& in, const std::vector<ChartMonth>* months) noexcept
        : in_(in), months_(months) {}

    template <typename Visit>
    bool operator()(Visit&& visit) const noexcept {
        const std::size_t count = in_.size();
        ChartMonth current;
        double run_end = 0.0;
        double previous_end = 0.0;
        bool have_previous = false;
        for (std::size_t index = 0; index < count; ++index) {
            const std::int64_t time_ms = in_.time_ms(index);
            if (index == 0 || time_ms < current.begin_ms || time_ms >= current.end_ms) {
                const std::int64_t month = current.month;
                if (months_ != nullptr ? !listed_month_containing(*months_, time_ms, current)
                                       : !utc_month_containing(time_ms, current))
                    return false;
                if (index != 0 && current.month != month) {
                    if (have_previous)
                        visit(previous_end, run_end);
                    previous_end = run_end;
                    have_previous = true;
                }
            }
            run_end = in_.equity(index);
        }
        if (have_previous)
            visit(previous_end, run_end);
        return true;
    }

private:
    const PointReader& in_;
    const std::vector<ChartMonth>* months_;
};

struct Tally {
    std::int64_t valid = 0;
    std::int64_t skipped = 0;
    std::int64_t nonfinite = 0;
    double sum = 0.0;
};

struct CentredSums {
    double s2 = 0.0;
    double s3 = 0.0;
    double s4 = 0.0;
};

// First pass: classify every interval and sum the valid returns in ascending order.
template <typename Walk>
bool tally_returns(const Walk& walk, Tally& tally) noexcept {
    return walk([&tally](double prior, double current) {
        double value = 0.0;
        switch (classify_interval(prior, current, value)) {
        case IntervalKind::Skipped:
            ++tally.skipped;
            break;
        case IntervalKind::NonfiniteReturn:
            ++tally.nonfinite;
            break;
        case IntervalKind::Valid:
            ++tally.valid;
            tally.sum += value;
            break;
        }
    });
}

// Second pass: centred sums over the same classification. Each product is stored before it
// is added; S3 += (d*d)*d and S4 += (d*d)*(d*d) with d*d computed once.
template <typename Walk>
CentredSums centred_sums(const Walk& walk, double mean) noexcept {
    CentredSums sums;
    walk([&sums, mean](double prior, double current) {
        double value = 0.0;
        if (classify_interval(prior, current, value) != IntervalKind::Valid)
            return;
        const double deviation = value - mean;
        const double square = deviation * deviation;
        const double cube = square * deviation;
        const double fourth = square * square;
        sums.s2 += square;
        sums.s3 += cube;
        sums.s4 += fourth;
    });
    return sums;
}

// numerator / denominator for a finite numerator and a finite positive denominator, published
// only when the quotient is finite as well.
bool finite_quotient(double numerator, double denominator, double& quotient) noexcept {
    if (!std::isfinite(numerator) || !std::isfinite(denominator) || !(denominator > 0.0))
        return false;
    const double value = numerator / denominator;
    if (!std::isfinite(value))
        return false;
    quotient = value;
    return true;
}

// Fills one series from its walk. `periods_per_year` and `failure` describe the period basis.
template <typename Walk>
ReturnSeriesStats evaluate_series(const Walk& walk,
                                  double periods_per_year,
                                  ReturnPeriodFailure failure) noexcept {
    ReturnSeriesStats out;

    Tally tally;
    if (!tally_returns(walk, tally)) {
        // A timestamp without a month: the monthly series cannot be formed, so nothing about it
        // is interpretable and every field except status is null.
        out.status = ReturnStatsStatus::PeriodUnavailable;
        out.period_failure = ReturnPeriodFailure::UtcRange;
        out.enforce_status_invariant();
        return out;
    }

    out.count = tally.valid;
    out.skipped = tally.skipped;
    out.nonfinite_returns = tally.nonfinite;
    out.intervals = tally.valid + tally.skipped + tally.nonfinite;
    out.period_failure = failure;

    bool derived_nonfinite = false;
    bool zero_variance = false;

    bool period_valid = false;
    double risk_free_per_period = kNaN;
    if (failure == ReturnPeriodFailure::None) {
        if (std::isfinite(periods_per_year) && periods_per_year > 0.0) {
            out.periods_per_year = periods_per_year;
            risk_free_per_period = kReturnStatsRiskFreeAnnual / periods_per_year;
            period_valid = true;
        } else {
            derived_nonfinite = true;
        }
    }

    const double count = static_cast<double>(tally.valid);
    if (tally.nonfinite > 0) {
        // A return overflowed: publishing statistics of the remaining subset would mislead.
        derived_nonfinite = true;
    } else if (tally.valid >= 1) {
        const double mean = tally.sum / count;
        if (!std::isfinite(mean)) {
            derived_nonfinite = true;
        } else {
            out.mean = mean;
            if (tally.valid >= 2) {
                const CentredSums sums = centred_sums(walk, mean);
                if (!std::isfinite(sums.s2)) {
                    // std, sharpe, skew and kurtosis all need S2.
                    derived_nonfinite = true;
                } else {
                    const double std_dev =
                        std::sqrt(sums.s2 / static_cast<double>(tally.valid - 1));
                    out.std_dev = std_dev;
                    if (!(std_dev > 0.0)) {
                        zero_variance = true;
                    } else if (period_valid) {
                        double sharpe = 0.0;
                        if (finite_quotient(mean - risk_free_per_period, std_dev, sharpe))
                            out.sharpe_per_period = sharpe;
                        else
                            derived_nonfinite = true;
                    }
                    if (sums.s2 > 0.0) {
                        const double population_variance = sums.s2 / count;
                        if (tally.valid >= 3) {
                            const double scale =
                                population_variance * std::sqrt(population_variance);
                            double skew = 0.0;
                            if (finite_quotient(sums.s3 / count, scale, skew))
                                out.skew = skew;
                            else
                                derived_nonfinite = true;
                        }
                        if (tally.valid >= 4) {
                            const double scale = population_variance * population_variance;
                            double kurtosis = 0.0;
                            if (finite_quotient(sums.s4 / count, scale, kurtosis))
                                out.kurt_raw = kurtosis;
                            else
                                derived_nonfinite = true;
                        }
                    }
                }
            }
        }
    }

    if (derived_nonfinite)
        out.status = ReturnStatsStatus::DerivedNonfinite;
    else if (failure != ReturnPeriodFailure::None)
        out.status = ReturnStatsStatus::PeriodUnavailable;
    else if (tally.valid < 4)
        out.status = ReturnStatsStatus::InsufficientCount;
    else if (zero_variance)
        out.status = ReturnStatsStatus::ZeroVariance;
    else
        out.status = ReturnStatsStatus::Ok;
    out.enforce_status_invariant();
    return out;
}

// ---------------------------------------------------------------------------------------------
// Return blocks (contract pineforge-hpo-return-blocks/v1)
// ---------------------------------------------------------------------------------------------

enum class BlockIntervalKind { Valid, Skipped, Nonfinite };

// One interval of a block. Unlike the statistics series above, a non-finite equity or a non-finite
// derived return is its own kind rather than a skipped interval: the module refuses a row whose
// block status is not ok, so the cause has to survive into the status and is never repaired,
// imputed or dropped. A prior equity that is not positive skips the interval; a current equity at
// or below zero is allowed, exactly as in classify_interval.
BlockIntervalKind classify_block_interval(double prior,
                                          double current,
                                          double& simple_return) noexcept {
    if (!std::isfinite(prior) || !std::isfinite(current))
        return BlockIntervalKind::Nonfinite;
    if (!(prior > 0.0))
        return BlockIntervalKind::Skipped;
    const double ratio = current / prior;
    const double value = ratio - 1.0;
    if (!std::isfinite(value))
        return BlockIntervalKind::Nonfinite;
    simple_return = value;
    return BlockIntervalKind::Valid;
}

// The adjacent curve points of one block, visited by interval index: interval k is the pair
// (curve[k], curve[k + 1]), and a block is a level set of floor(k * S / K), so block b holds
// exactly the intervals [a_b, a_(b+1)) the layout gives, in ascending k.
class BlockWalk {
public:
    BlockWalk(const PointReader& in, std::int64_t begin, std::int64_t end) noexcept
        : in_(in), begin_(begin), end_(end) {}

    template <typename Visit>
    bool operator()(Visit&& visit) const noexcept {
        for (std::int64_t index = begin_; index < end_; ++index) {
            const std::size_t k = static_cast<std::size_t>(index);
            visit(index, in_.equity(k), in_.equity(k + 1));
        }
        return true;
    }

private:
    const PointReader& in_;
    std::int64_t begin_;
    std::int64_t end_;
};

// ceil(block * intervals / blocks) without an overflowing product. With q = K / S and r = K % S
// the quotient is `block * q + ceil(block * r / S)`, and both block * r + S - 1 and its quotient
// stay below 2^64 because the block count is a 32-bit unsigned value (S <= 2^32 - 1 gives
// S * S < 2^64) and q <= K, which the view bound holds below 2^53.
std::int64_t block_begin(std::int64_t block,
                         std::int64_t intervals,
                         std::uint64_t blocks) noexcept {
    const std::uint64_t quotient = static_cast<std::uint64_t>(intervals) / blocks;
    const std::uint64_t remainder = static_cast<std::uint64_t>(intervals) % blocks;
    const std::uint64_t index = static_cast<std::uint64_t>(block);
    return static_cast<std::int64_t>(index * quotient + (index * remainder + blocks - 1) / blocks);
}

struct BlockTally {
    std::int64_t count = 0;
    double sum = 0.0;
    bool skipped = false;
    bool nonfinite = false;
};

// First pass of one block: classify every interval and sum the usable returns in ascending k.
BlockTally tally_block(const BlockWalk& walk) noexcept {
    BlockTally tally;
    walk([&tally](std::int64_t, double prior, double current) {
        double value = 0.0;
        switch (classify_block_interval(prior, current, value)) {
        case BlockIntervalKind::Skipped:
            tally.skipped = true;
            break;
        case BlockIntervalKind::Nonfinite:
            tally.nonfinite = true;
            break;
        case BlockIntervalKind::Valid:
            ++tally.count;
            tally.sum += value;
            break;
        }
    });
    return tally;
}

// Second pass of one block: the centred second moment. Each deviation and each squared deviation
// is stored before it is added, in ascending k, so a conforming compiler has nothing to fuse.
double centred_block(const BlockWalk& walk, double mean, bool& nonfinite) noexcept {
    double m2 = 0.0;
    walk([&m2, &nonfinite, mean](std::int64_t, double prior, double current) {
        double value = 0.0;
        if (classify_block_interval(prior, current, value) != BlockIntervalKind::Valid)
            return;
        const double deviation = value - mean;
        const double square = deviation * deviation;
        if (!std::isfinite(square))
            nonfinite = true;
        m2 += square;
    });
    if (!std::isfinite(m2))
        nonfinite = true;
    return m2;
}

// Bar period basis: P = (n - 1) / span_years for n >= 3 and a positive span, with the
// timestamp difference taken without signed overflow.
ReturnPeriodFailure bar_period(const PointReader& in, double& periods_per_year) noexcept {
    const std::size_t count = in.size();
    if (count < 3)
        return ReturnPeriodFailure::TooFewPoints;
    std::int64_t span_ms = 0;
    if (!checked_difference(in.time_ms(count - 1), in.time_ms(0), span_ms))
        return ReturnPeriodFailure::SpanOverflow;
    if (span_ms <= 0)
        return ReturnPeriodFailure::NonPositiveSpan;
    const double span_years = static_cast<double>(span_ms) / kMillisecondsPerYear;
    periods_per_year = static_cast<double>(count - 1) / span_years;
    return ReturnPeriodFailure::None;
}

ReturnSeriesStats compute_bar(const PointReader& in) noexcept {
    double periods_per_year = kNaN;
    const ReturnPeriodFailure failure = bar_period(in, periods_per_year);
    const BarWalk walk(in);
    return evaluate_series(walk, periods_per_year, failure);
}

ReturnSeriesStats compute_monthly(const PointReader& in,
                                  const std::vector<ChartMonth>* months) noexcept {
    const MonthlyWalk walk(in, months);
    return evaluate_series(walk, kMonthsPerYear, ReturnPeriodFailure::None);
}

// ---------------------------------------------------------------------------------------------
// Yearly figures of an account
// ---------------------------------------------------------------------------------------------

// The engine's Sharpe and Sortino ratios of a walk's returns, in the engine's order: the spread
// around the mean over T - 1, the shortfall below the risk-free rate over T, each ratio times the
// annual factor. Fewer than two returns, or one that isn't finite, leave both ratios as they are.
template <typename Walk>
void yearly_ratios(const Walk& walk,
                   double periods_per_year,
                   double& sharpe,
                   double& sortino) noexcept {
    Tally tally;
    if (!tally_returns(walk, tally) || tally.nonfinite > 0 || tally.valid < 2)
        return;
    const double count = static_cast<double>(tally.valid);
    const double mean = tally.sum / count;
    const double risk_free = kReturnStatsRiskFreeAnnual / periods_per_year;
    const double annual = std::sqrt(periods_per_year);
    double spread = 0.0;
    double shortfall = 0.0;
    walk([&spread, &shortfall, mean, risk_free](double prior, double current) {
        double value = 0.0;
        if (classify_interval(prior, current, value) != IntervalKind::Valid)
            return;
        const double deviation = value - mean;
        const double square = deviation * deviation;
        const double below = std::min(0.0, value - risk_free);
        const double below_square = below * below;
        spread += square;
        shortfall += below_square;
    });
    const double deviation = std::sqrt(spread / static_cast<double>(tally.valid - 1));
    const double downside = std::sqrt(shortfall / count);
    if (deviation > 0.0)
        sharpe = (mean - risk_free) / deviation * annual;
    if (downside > 0.0)
        sortino = (mean - risk_free) / downside * annual;
}

// The engine's growth per year in percent. Below one day, and where the power isn't finite, the
// growth is in proportion to the time.
double yearly_growth(const PointReader& in, double initial, double ending) noexcept {
    std::int64_t span_ms = 0;
    if (in.size() == 0 || !checked_difference(in.time_ms(in.size() - 1), in.time_ms(0), span_ms) ||
        span_ms <= 0 || !(initial > 0.0) || !(ending > 0.0))
        return kNaN;
    const double span_years = static_cast<double>(span_ms) / kMillisecondsPerYear;
    const double ratio = ending / initial;
    if (span_ms >= kMillisecondsPerDay) {
        const double compounded = (std::pow(ratio, 1.0 / span_years) - 1.0) * 100.0;
        if (std::isfinite(compounded))
            return compounded;
    }
    return (ratio - 1.0) * (1.0 / span_years) * 100.0;
}

double finite_or_nan(double value) noexcept {
    return std::isfinite(value) ? value : kNaN;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// ReturnSeriesStats
// ---------------------------------------------------------------------------------------------

double ReturnSeriesStats::value(ReturnStatistic statistic) const noexcept {
    switch (statistic) {
    case ReturnStatistic::Count:
        return count ? static_cast<double>(*count) : kNaN;
    case ReturnStatistic::Skipped:
        return skipped ? static_cast<double>(*skipped) : kNaN;
    case ReturnStatistic::PeriodsPerYear:
        return periods_per_year;
    case ReturnStatistic::Mean:
        return mean;
    case ReturnStatistic::Std:
        return std_dev;
    case ReturnStatistic::SharpePerPeriod:
        return sharpe_per_period;
    case ReturnStatistic::Skew:
        return skew;
    case ReturnStatistic::KurtRaw:
        return kurt_raw;
    case ReturnStatistic::Status:
        return static_cast<double>(static_cast<int>(status));
    }
    return kNaN;
}

bool ReturnSeriesStats::all_fields_finite() const noexcept {
    return count.has_value() && skipped.has_value() && std::isfinite(periods_per_year) &&
           std::isfinite(mean) && std::isfinite(std_dev) && std::isfinite(sharpe_per_period) &&
           std::isfinite(skew) && std::isfinite(kurt_raw);
}

bool ReturnSeriesStats::status_invariant_holds() const noexcept {
    return (status == ReturnStatsStatus::Ok) == all_fields_finite();
}

void ReturnSeriesStats::enforce_status_invariant() noexcept {
    if (all_fields_finite())
        status = ReturnStatsStatus::Ok;
    else if (status == ReturnStatsStatus::Ok)
        status = ReturnStatsStatus::DerivedNonfinite;
}

// ---------------------------------------------------------------------------------------------
// Public functions
// ---------------------------------------------------------------------------------------------

ReturnStatsResult compute_return_stats(const EquityPointsView& points,
                                       const ReturnStatsRequest& request) noexcept {
    ReturnStatsResult result;
    if (!request.bar && !request.monthly)
        return result;

    const bool usable = view_is_usable(points);
    const PointReader reader(points);
    const bool finite = usable && all_equities_finite(reader);

    if (request.bar) {
        if (finite)
            result.bar = compute_bar(reader);
        else
            result.bar = ReturnSeriesStats{};
    }
    if (request.monthly) {
        const bool utc = is_utc_chart_timezone(request.chart_timezone);
        if (!finite) {
            result.monthly = ReturnSeriesStats{};
        } else if (!utc && (request.months == nullptr || request.months->empty())) {
            ReturnSeriesStats unsupported;
            unsupported.status = ReturnStatsStatus::UnsupportedTimezone;
            result.monthly = unsupported;
        } else {
            result.monthly = compute_monthly(reader, utc ? nullptr : request.months);
        }
    }
    return result;
}

bool is_utc_chart_timezone(std::string_view chart_timezone) noexcept {
    return chart_timezone.empty() || chart_timezone == "UTC" || chart_timezone == "Etc/UTC";
}

std::string_view return_stats_metric_name(ReturnSeries series,
                                          ReturnStatistic statistic) noexcept {
    return kMetricNames[static_cast<std::size_t>(series) * kReturnStatisticCount +
                        static_cast<std::size_t>(statistic)];
}

std::optional<ReturnStatsMetric> parse_return_stats_metric(std::string_view name) noexcept {
    for (std::size_t index = 0; index < kMetricNames.size(); ++index) {
        if (name == kMetricNames[index]) {
            ReturnStatsMetric metric;
            metric.series = static_cast<ReturnSeries>(index / kReturnStatisticCount);
            metric.statistic = static_cast<ReturnStatistic>(index % kReturnStatisticCount);
            return metric;
        }
    }
    return std::nullopt;
}

bool return_stats_contraction_free() noexcept {
    // (1 + 2^-27)^2 = 1 + 2^-26 + 2^-54 rounds to 1 + 2^-26, so a rounded product added to
    // -(1 + 2^-26) gives 0 while a fused multiply-add gives exactly 2^-54. The volatile reads keep
    // the compiler from folding the expression away.
    volatile double first_input = 1.0 + 0x1p-27;
    volatile double addend_input = -(1.0 + 0x1p-26);
    const double first = first_input;
    const double addend = addend_input;
    const double product = first * first;
    const double separate = addend + product;
    const double fused = std::fma(first, first, addend);
    return separate == 0.0 && fused == 0x1p-54;
}

// ---------------------------------------------------------------------------------------------
// Return blocks (contract pineforge-hpo-return-blocks/v1)
// ---------------------------------------------------------------------------------------------

std::string_view return_blocks_status_text(ReturnBlocksStatus status) noexcept {
    switch (status) {
    case ReturnBlocksStatus::Ok:
        return "ok";
    case ReturnBlocksStatus::NonPositiveEquity:
        return "non_positive_equity";
    case ReturnBlocksStatus::Nonfinite:
        return "non_finite";
    case ReturnBlocksStatus::NotRequested:
    case ReturnBlocksStatus::UnusableCurve:
    case ReturnBlocksStatus::UnusableLayout:
        break;
    }
    return {};
}

ReturnBlockLayout compute_block_layout(const EquityPointsView& points,
                                       std::uint32_t blocks) {
    ReturnBlockLayout layout;
    // A view with no point at all is usable as a view but carries no interval, and K = count - 1
    // is not representable below one point, so both are refused before any arithmetic.
    if (!view_is_usable(points) || points.count == 0)
        return layout;
    const std::uint64_t size = blocks;
    if (size < 2 || size % 2 != 0)
        return layout;
    const std::int64_t intervals = static_cast<std::int64_t>(points.count) - 1;
    if (static_cast<std::uint64_t>(intervals) < size)
        return layout;
    // The module refuses a half of the blocks holding fewer than two intervals. The sizes differ
    // by at most one, so the smallest S / 2 of them add up to at least (S / 2) * (K / S).
    if ((size / 2) * (static_cast<std::uint64_t>(intervals) / size) < 2)
        return layout;

    layout.blocks = blocks;
    layout.intervals = intervals;
    layout.usable = true;
    layout.n_b.resize(static_cast<std::size_t>(size));
    layout.boundary_time_ms.resize(static_cast<std::size_t>(size) + 1);
    const PointReader reader(points);
    std::int64_t previous = 0;
    for (std::uint64_t block = 0; block <= size; ++block) {
        const std::int64_t begin = block_begin(static_cast<std::int64_t>(block), intervals, size);
        layout.boundary_time_ms[static_cast<std::size_t>(block)] =
            reader.time_ms(static_cast<std::size_t>(begin));
        if (block != 0)
            layout.n_b[static_cast<std::size_t>(block - 1)] = begin - previous;
        previous = begin;
    }
    // The module requires the opening timestamps to be non-decreasing; equal times are allowed.
    // A boundary point whose time is below the previous one means the layout cannot be served, so
    // the request is refused here rather than published with times the module would reject.
    for (std::size_t index = 1; index < layout.boundary_time_ms.size(); ++index) {
        if (layout.boundary_time_ms[index] < layout.boundary_time_ms[index - 1])
            return ReturnBlockLayout{};
    }
    return layout;
}

ReturnBlockMoments reduce_return_blocks(const EquityPointsView& points,
                                        const ReturnBlockLayout& layout) {
    ReturnBlockMoments moments;
    if (!view_is_usable(points) || points.count == 0) {
        moments.status = ReturnBlocksStatus::UnusableCurve;
        return moments;
    }
    // The layout must be exactly the one this rule computes for this curve and this block count,
    // so a forged or stale layout (a wrong S, K, size, opening timestamp or usability flag) is
    // refused before any arithmetic runs on it. Recomputing it also re-checks the size rules the
    // module checks, including that no block is empty.
    const ReturnBlockLayout expected = compute_block_layout(points, layout.blocks);
    if (!layout.usable || !expected.usable || layout.intervals != expected.intervals ||
        layout.n_b != expected.n_b || layout.boundary_time_ms != expected.boundary_time_ms) {
        moments.status = ReturnBlocksStatus::UnusableLayout;
        return moments;
    }

    const std::int64_t intervals = layout.intervals;
    const std::uint64_t size = layout.blocks;

    const std::size_t length = static_cast<std::size_t>(size);
    moments.count.assign(length, 0);
    moments.sum.assign(length, 0.0);
    moments.m2.assign(length, 0.0);
    const PointReader reader(points);
    bool skipped = false;
    bool nonfinite = false;
    std::int64_t begin = 0;
    for (std::size_t block = 0; block < length; ++block) {
        const std::int64_t end =
            block_begin(static_cast<std::int64_t>(block + 1), intervals, size);
        const BlockWalk walk(reader, begin, end);
        const BlockTally tally = tally_block(walk);
        moments.count[block] = tally.count;
        moments.sum[block] = tally.sum;
        skipped = skipped || tally.skipped;
        nonfinite = nonfinite || tally.nonfinite || !std::isfinite(tally.sum);
        if (tally.count >= 1) {
            const double mean = tally.sum / static_cast<double>(tally.count);
            if (!std::isfinite(mean)) {
                nonfinite = true;
            } else if (tally.count >= 2) {
                // count = 1 keeps m2 = 0, the value the module requires of a one-interval block.
                moments.m2[block] = centred_block(walk, mean, nonfinite);
            }
        }
        begin = end;
    }
    if (nonfinite)
        moments.status = ReturnBlocksStatus::Nonfinite;
    else if (skipped)
        moments.status = ReturnBlocksStatus::NonPositiveEquity;
    else
        moments.status = ReturnBlocksStatus::Ok;
    return moments;
}

// ---------------------------------------------------------------------------------------------
// Yearly figures of an account
// ---------------------------------------------------------------------------------------------

AccountRatios compute_account_ratios(const EquityPointsView& points,
                                     double initial_equity,
                                     double ending_equity,
                                     std::string_view chart_timezone,
                                     const std::vector<ChartMonth>* months) noexcept {
    AccountRatios ratios;
    const PointReader reader(points);
    if (!view_is_usable(points) || !all_equities_finite(reader))
        return ratios;
    double periods_per_year = kNaN;
    if (bar_period(reader, periods_per_year) == ReturnPeriodFailure::None)
        yearly_ratios(BarWalk(reader), periods_per_year, ratios.sharpe_bar, ratios.sortino_bar);
    // Without the months of its timezone the monthly walk finds no month and forms no ratio.
    const std::vector<ChartMonth> none;
    const std::vector<ChartMonth>* const listed =
        is_utc_chart_timezone(chart_timezone) ? nullptr : months != nullptr ? months : &none;
    yearly_ratios(MonthlyWalk(reader, listed), kMonthsPerYear, ratios.sharpe_monthly,
                  ratios.sortino_monthly);
    ratios.cagr = yearly_growth(reader, initial_equity, ending_equity);
    for (double* value : {&ratios.sharpe_monthly, &ratios.sortino_monthly, &ratios.sharpe_bar,
                          &ratios.sortino_bar, &ratios.cagr})
        *value = finite_or_nan(*value);
    return ratios;
}

}  // namespace pineforge::hpo
