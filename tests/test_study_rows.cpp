// What the writer of a study's row files writes, the engine's own reader gives back: every type,
// every encoding that the writer uses, and the values at the edges.

#include "study_rows.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

namespace study = pineforge::hpo::study;
using study::ColumnType;
using Cells = std::vector<std::uint64_t>;

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

const study::Probe no_probe{};

// Writes one column behind the ids, reads it back and compares it. Gives the encoding that was
// chosen and the bytes that the column takes.
struct Written {
    int encoding = 0;
    std::size_t bytes = 0;
};

Written round_trip(const std::filesystem::path& path, ColumnType type, const Cells& cells,
                   const std::vector<std::string>& texts = {}) {
    const study::RowTable table({{"id", ColumnType::kUnsigned},
                                 {"value", type, type == ColumnType::kReal ||
                                                     type == ColumnType::kText}});
    study::RowBuffer rows(table);
    for (std::size_t row = 0; row < cells.size(); ++row) {
        rows.row().add(0, row * 3);
        if (type != ColumnType::kText)
            rows.row().add(1, cells[row]);
        else if (cells[row] == 0)
            rows.row().add_text(1, std::nullopt);
        else
            rows.row().add_text(1, texts[cells[row] - 1]);
        rows.end_row();
    }
    const auto last = rows.last_id();
    const auto packed = rows.take();
    {
        study::OutputFile out(path, no_probe);
        study::RowWriter writer(out, table, {"a study", "an identity", "2.0.0"}, 0, last);
        for (const auto& block : packed)
            writer.add(block.bytes, block.rows);
        writer.finish();
        out.finish();
    }
    const study::RowFile file(path, table, "a study");
    require(file.rows() == cells.size(), "the reader counts other rows");
    study::RowBlock block(table);
    std::size_t row = 0;
    for (const auto& place : file.blocks()) {
        file.read(place, block);
        for (std::size_t at = 0; at < block.rows(); ++at, ++row) {
            require(block.bits(0, at) == row * 3, "another id came back");
            if (type != ColumnType::kText) {
                require(block.bits(1, at) == cells[row],
                        "another value came back in row " + std::to_string(row));
                continue;
            }
            const auto text = block.text(1, at);
            require(cells[row] == 0 ? !text : text && *text == texts[cells[row] - 1],
                    "another text came back in row " + std::to_string(row));
        }
    }
    // Behind the 48 bytes of a block's head stand the sizes of its two columns.
    const auto bytes = file.bytes(file.blocks().front());
    const auto size = [&](std::size_t column) {
        std::size_t value = 0;
        for (std::size_t index = 0; index < 4; ++index)
            value |= static_cast<std::size_t>(
                         static_cast<unsigned char>(bytes[48 + 4 * column + index]))
                << (8 * index);
        return value;
    };
    return {bytes[56 + size(0)], size(1)};
}

Cells reals(const std::vector<double>& values) {
    Cells out;
    for (const double value : values)
        out.push_back(study::bits_of(value));
    return out;
}

void whole_numbers(const std::filesystem::path& path) {
    std::mt19937_64 random(7);
    for (const std::size_t many : {1, 2, 127, 128, 129, 1000}) {
        Cells same(many, 25);
        Cells near;
        Cells rising;
        Cells wild;
        for (std::size_t row = 0; row < many; ++row) {
            near.push_back(static_cast<std::uint64_t>(std::int64_t{-5} +
                                                      static_cast<std::int64_t>(random() % 11)));
            rising.push_back(1700000000000 + row * 60000 + random() % 2);
            wild.push_back(random());
        }
        wild.front() = std::uint64_t{1} << 63;
        wild.back() = ~std::uint64_t{0};
        for (const auto type : {ColumnType::kInteger, ColumnType::kUnsigned}) {
            const auto constant = round_trip(path, type, same);
            require(many == 1 || (constant.encoding == 1 &&
                                  constant.bytes == 9 + (many + 127) / 128),
                    "a constant isn't written once");
            round_trip(path, type, near);
            const auto steps = round_trip(path, type, rising);
            require(many < 1000 || (steps.encoding == 2 && steps.bytes < many / 2),
                    "even steps aren't written as steps");
            const auto plain = round_trip(path, type, wild);
            require(many < 1000 || plain.encoding == 0, "wild numbers aren't written plain");
        }
        Cells flags;
        for (std::size_t row = 0; row < many; ++row)
            flags.push_back(random() % 2);
        round_trip(path, ColumnType::kBoolean, flags);
    }
}

void real_numbers(const std::filesystem::path& path) {
    std::mt19937_64 random(11);
    std::vector<double> prices;
    std::vector<double> sums;
    std::vector<double> wild;
    std::vector<double> gaps;
    double sum = 0;
    for (int row = 0; row < 1000; ++row) {
        prices.push_back(static_cast<double>(random() % 1000000) / 100.0);
        sum += prices.back() * 0.137;
        sums.push_back(sum);
        wild.push_back(study::real_of(random()));
        gaps.push_back(row % 3 == 0 ? std::nan("") : prices.back());
    }
    const auto cents = round_trip(path, ColumnType::kReal, reals(prices));
    require(cents.encoding == 4 && cents.bytes < 1000 * 3, "prices aren't written as decimals");
    round_trip(path, ColumnType::kReal, reals(sums));
    const auto plain = round_trip(path, ColumnType::kReal, reals(wild));
    require(plain.encoding == 0, "wild numbers aren't written plain");
    round_trip(path, ColumnType::kReal, reals(gaps));

    // Nothing here has a decimal form that gives every bit back, except those with one.
    using Limits = std::numeric_limits<double>;
    std::vector<double> edges{0.0, -0.0, Limits::denorm_min(), -Limits::min(), Limits::max(),
                              Limits::lowest(), 0.1 + 0.2, 0.3, 1e22, 1e23, 9007199254740991.0,
                              9007199254740992.0, -9007199254740994.0, 123456.789};
    round_trip(path, ColumnType::kReal, reals(edges));
    for (int row = 0; row < 200; ++row)
        edges.push_back(row / 8.0);
    const auto mixed = round_trip(path, ColumnType::kReal, reals(edges));
    require(mixed.encoding == 4, "a few odd values prevent the decimal form");
    for (const double edge : edges)
        round_trip(path, ColumnType::kReal, reals({edge}));

    // Whatever isn't finite is missing, as a line of a trial prints null.
    for (const double value : {std::nan(""), Limits::infinity(), -Limits::infinity()})
        require(study::bits_of(value) == study::kMissingReal, "a value that isn't finite");
    round_trip(path, ColumnType::kReal, Cells(300, study::kMissingReal));
    round_trip(path, ColumnType::kReal, {study::kMissingReal});
}

void texts(const std::filesystem::path& path) {
    const std::vector<std::string> list{"", std::string("\0\t\"\\", 4), "ok",
                                        std::string(70000, 'x'), "\xc3\xbc \xe2\x82\xac"};
    Cells cells;
    for (std::uint64_t row = 0; row < 700; ++row)
        cells.push_back(row % 7 < 6 ? row % 7 : 2);
    round_trip(path, ColumnType::kText, cells, list);
    round_trip(path, ColumnType::kText, Cells(5, 0));
    round_trip(path, ColumnType::kText, {4}, list);
}

// Blocks end after 65,536 rows, or after fewer if a row is long.
void block_sizes(const std::filesystem::path& path) {
    Cells cells(65536 * 2 + 1);
    for (std::size_t row = 0; row < cells.size(); ++row)
        cells[row] = row % 5;
    round_trip(path, ColumnType::kUnsigned, cells);
    const study::RowTable narrow({{"id", ColumnType::kUnsigned}});
    require(narrow.block_rows() == 65536, "a narrow table has other blocks");

    const study::RowTable wide({{"id", ColumnType::kUnsigned},
                                {"v", ColumnType::kReal, true, 16383},
                                {"none", ColumnType::kReal, true, 0}});
    require(wide.columns() == 16384 && wide.block_rows() == 256, "a wide table has other blocks");
    study::RowBuffer rows(wide);
    for (std::uint64_t row = 0; row < 257; ++row) {
        rows.row().add(0, row);
        for (std::size_t column = 1; column < wide.columns(); ++column)
            rows.row().add(column, study::bits_of(static_cast<double>(row + column)));
        rows.end_row();
    }
    const auto packed = rows.take();
    require(packed.size() == 2 && packed.front().rows == 256, "a wide table isn't cut into blocks");
    {
        study::OutputFile out(path, no_probe);
        study::RowWriter writer(out, wide, {"a study", "an identity", "2.0.0"}, 0, 256);
        for (const auto& block : packed)
            writer.add(block.bytes, block.rows);
        writer.finish();
        out.finish();
    }
    const study::RowFile file(path, wide, "a study");
    study::RowBlock block(wide);
    file.read(file.blocks().back(), block);
    require(block.rows() == 1 && block.bits(16383, 0) == study::bits_of(256.0 + 16383.0),
            "the last value of a wide row is another one");

    const study::RowTable widest({{"id", ColumnType::kUnsigned},
                                  {"v", ColumnType::kReal, true, 65535}});
    require(widest.columns() == 65536, "the widest table has other columns");
    try {
        const study::RowTable too_wide({{"id", ColumnType::kUnsigned},
                                        {"v", ColumnType::kReal, true, 65536}});
    } catch (const pineforge::hpo::HpoError& error) {
        require(error.code() == "hpo_study_spec_invalid", "another refusal: " + error.code());
        return;
    }
    throw std::runtime_error("a table of 65,537 columns wasn't refused");
}

}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: test_study_rows FILE");
        const std::filesystem::path path(argv[1]);
        whole_numbers(path);
        real_numbers(path);
        texts(path);
        block_sizes(path);
    } catch (const std::exception& error) {
        std::cerr << "study rows: " << error.what() << '\n';
        return 1;
    }
    std::cout << "study rows: right\n";
    return 0;
}
