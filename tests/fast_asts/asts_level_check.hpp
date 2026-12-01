#pragma once

// Reference for the order book's price levels: aggregates an instrument's live
// orders from scratch, the slow obvious way, and compares the result with the
// levels the book maintains incrementally.

#include "moex/fast/asts/asts_order_book.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace asts_test {

using moex::fast::Decimal;
using moex::fast::asts::Level;
using moex::fast::asts::OrderBook;

// d in units of 10^-decimals, or false if that is not an exact 64-bit integer.
inline bool exact_units(const Decimal& d, int decimals, std::int64_t& out) {
    __int128 value = d.mantissa;
    for (int shift = d.exponent + decimals; shift > 0 && value != 0; --shift) {
        value *= 10;
        if (value > INT64_MAX || value < INT64_MIN)
            return false;
    }
    for (int shift = d.exponent + decimals; shift < 0 && value != 0; ++shift) {
        if (value % 10 != 0)
            return false;
        value /= 10;
    }
    out = static_cast<std::int64_t>(value);
    return true;
}

// One side's levels, best first, built by scanning every order of the instrument.
inline std::vector<Level> brute_force_levels(const OrderBook& book, std::uint32_t slot, char side,
                                             std::size_t* left_out = nullptr) {
    std::map<std::int64_t, std::pair<std::int64_t, std::uint32_t>> by_price;
    book.for_each(slot, [&](const moex::fast::asts::Order& order) {
        if (order.side != side || order.status == 'T')
            return;
        std::int64_t price = 0, size = 0;
        if (!exact_units(order.price, Level::kPriceDecimals, price) ||
            !exact_units(order.size, Level::kSizeDecimals, size)) {
            if (left_out)
                ++*left_out;
            return;
        }
        auto& level = by_price[price];
        level.first += size;
        ++level.second;
    });
    std::vector<Level> levels;
    for (const auto& [price, total] : by_price)
        levels.push_back(Level{price, total.first, total.second});
    if (side == '0') // the best bid is the highest price
        levels = {levels.rbegin(), levels.rend()};
    return levels;
}

struct LevelTotals {
    std::size_t levels{};  // price levels compared, both sides
    std::size_t deepest{}; // most levels on one side
};

// True if the book's levels for the instrument equal the brute-force ones at every
// depth-limited and unlimited way of reading them.
inline bool levels_match(const OrderBook& book, std::uint32_t slot, std::size_t depth = OrderBook::kDefaultDepth,
                         LevelTotals* totals = nullptr) {
    for (const char side : {'0', '1'}) {
        const std::vector<Level> expected = brute_force_levels(book, slot, side);
        if (book.levels(slot, side) != expected.size() || book.level(slot, side, expected.size()) != nullptr)
            return false;
        for (std::size_t i = 0; i < expected.size(); ++i) {
            const Level* level = book.level(slot, side, i);
            if (!level || !(*level == expected[i]))
                return false;
        }
        const std::size_t wanted = expected.size() < depth ? expected.size() : depth;
        std::vector<Level> top(depth + 1, Level{-1, -1, 0});
        if (book.top(slot, side, top.data(), depth) != wanted || top[wanted].orders != 0)
            return false;
        for (std::size_t i = 0; i < wanted; ++i)
            if (!(top[i] == expected[i]))
                return false;
        std::size_t visited = 0;
        bool same = true;
        book.for_each_level(
            slot, side,
            [&](const Level& level) {
                same = same && visited < expected.size() && level == expected[visited];
                ++visited;
            },
            depth);
        if (!same || visited != wanted)
            return false;
        if (totals) {
            totals->levels += expected.size();
            if (expected.size() > totals->deepest)
                totals->deepest = expected.size();
        }
    }
    return true;
}

} // namespace asts_test
