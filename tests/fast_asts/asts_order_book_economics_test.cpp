#include "asts_messages.hpp"
#include "moex/fast/asts/asts_order_book.hpp"

#include <cstdio>
#include <cstdlib>

using namespace moex::fast;
using namespace moex::fast::asts;

namespace {

void require(bool ok, int line) {
    if (!ok) {
        std::fprintf(stderr, "Order-book regression at line %d\n", line);
        std::abort();
    }
}
#define REQUIRE(...) require((__VA_ARGS__), __LINE__)

Opt<Ascii> text(std::string_view value) {
    return {{reinterpret_cast<const std::uint8_t*>(value.data()), static_cast<std::uint32_t>(value.size())}, true};
}

void order_economics() {
    OrderBook book(2);
    X_OLR_FOND::GroupMDEntries e{};
    e.MDEntryID = text("3888024");
    e.MDEntryType = text("f");
    e.MDEntrySize = {{1, 0}, true};
    e.TotalVolume = {{2184, 0}, true};
    e.OrderStatus = text("O");
    REQUIRE(book.apply(0, e));
    REQUIRE(book.find(0, "3888024")->total_volume.value == Decimal{2184, 0});
    REQUIRE(book.excluded(0) == LevelExclusions{0, 1, 0});
    REQUIRE(book.excluded() == book.excluded(0));
    REQUIRE(book.levels(0, '0') == 0);

    e.MDUpdateAction = {1, true};
    e.TotalVolume = {};
    REQUIRE(book.apply(0, e) && book.find(0, "3888024")->total_volume.present);
    e.TotalVolume = {{23510, -1}, true};
    REQUIRE(book.apply(0, e) && book.find(0, "3888024")->total_volume.value == Decimal{23510, -1});
    e.MDEntryType = text("0");
    e.MDEntryPx = {{15, 0}, true};
    e.TotalVolume = {};
    e.OrderStatus = text("T");
    REQUIRE(book.apply(0, e) && !book.find(0, "3888024")->total_volume.present);
    REQUIRE(book.excluded() == LevelExclusions{1, 0, 0});
    e.OrderStatus = text("O");
    e.MDEntryPx = {{1, -12}, true};
    REQUIRE(book.apply(0, e) && book.excluded() == LevelExclusions{0, 0, 1});
    e.MDEntryPx = {{1, 0}, true};
    REQUIRE(book.apply(0, e) && book.excluded() == LevelExclusions{});
    REQUIRE(book.levels(0, '0') == 1);

    W_OLS_FOND::GroupMDEntries s{};
    s.MDEntryID = text("auction");
    s.MDEntryType = text("f");
    s.TotalVolume = {{900, 0}, true};
    REQUIRE(book.apply_snapshot(1, s));
    REQUIRE(book.find(1, "auction")->total_volume.present &&
            book.find(1, "auction")->total_volume.value == Decimal{900, 0});
    REQUIRE(book.excluded(0) == LevelExclusions{} && book.excluded(1) == LevelExclusions{0, 1, 0});
    REQUIRE(book.excluded() == LevelExclusions{0, 1, 0});
    e.MDEntryType = text("f");
    e.MDEntryID = text("auction");
    e.MDUpdateAction = {2, true};
    REQUIRE(book.apply(1, e) && !book.find(1, "auction") && book.excluded() == LevelExclusions{});
    s.MDEntryType = text("1");
    s.MDEntryID = text("active");
    s.TotalVolume = {};
    s.MDEntryPx = {{8, -1}, true};
    s.MDEntrySize = {{1, 0}, true};
    REQUIRE(book.apply_snapshot(1, s) && !book.find(1, "active")->total_volume.present);
    book.clear(0);
    book.clear_all();
    REQUIRE(book.excluded() == LevelExclusions{} && book.orders() == 0);
}

void large_level() {
    OrderBook book(2);
    X_OLR_FOND::GroupMDEntries e{};
    e.MDEntryType = text("0");
    e.OrderStatus = text("O");
    e.MDEntryPx = {{1, 0}, true};
    e.MDEntrySize = {{INT64_MAX, -6}, true};
    e.MDEntryID = text("one");
    REQUIRE(book.apply(0, e));
    e.MDEntryID = text("two");
    REQUIRE(book.apply(0, e));
    REQUIRE(book.level(0, '0')->size == static_cast<__int128>(INT64_MAX) * 2);
    e.MDUpdateAction = {2, true};
    REQUIRE(book.apply(0, e) && book.level(0, '0')->size == INT64_MAX);
    OrderBook copied = book;
    e.MDEntryID = text("one");
    e.MDUpdateAction = {1, true};
    e.MDEntrySize = {{3, 0}, true};
    REQUIRE(copied.apply(0, e) && copied.level(0, '0')->size == 3'000'000);
    REQUIRE(book.level(0, '0')->size == INT64_MAX);
    copied.clear_all();
    REQUIRE(book.orders() == 1 && copied.orders() == 0);
}
} // namespace

int main() {
    order_economics();
    large_level();
}
