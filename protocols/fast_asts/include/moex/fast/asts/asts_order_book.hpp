#pragma once

// Order-by-order book for the ASTS OLR/OLS streams: every resting order the
// gate publishes, keyed by instrument slot and MDEntryID. One object holds all
// instruments of a stream. Orders live in a pooled array, found through an
// open-addressing index and chained per instrument, so add, change and delete
// are O(1) and clearing an instrument costs only its own orders. Memory grows
// only when the number of live orders reaches a new high.
//
// MDEntryID identifies the published order entry; the guide notes it is not
// the exchange order number seen in trading interfaces.
//
// ASTS publishes no aggregated book, so the book also keeps price levels per
// instrument and side, derived from the orders as they change: every level of
// the book, sorted with the best price last, so the busy end of the book is
// the cheap end of the array. An order update costs one binary search plus,
// when a level appears or disappears, a short move of the levels better than
// it. top() and for_each_level() read the best N levels (20 by default); levels
// beyond N are kept too, so they surface as nearer ones empty out.
//
// A level sums the active limit orders at one price: bids ('0') and offers
// ('1') whose OrderStatus is not 'T'. The guide says orders in T status are not
// active and take no part in matching; closing-auction market orders ('f', 'g')
// carry no price. Both stay in the order book but in no level.

#include "moex/fast/fast_wire.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace moex::fast::asts {

struct Order {
    static constexpr std::size_t kMaxId = 23;

    std::array<char, kMaxId + 1> id{}; // zero-padded MDEntryID
    Decimal price{};
    Decimal size{};
    Opt<Decimal> total_volume{}; // tag 5791: cash amount for closing-auction market buys
    std::uint32_t slot{};
    char side{};   // MDEntryType: '0' bid, '1' offer, 'f'/'g' closing-auction market orders
    char status{}; // OrderStatus: 'O' active, 'T' not yet activated

    [[nodiscard]] std::string_view entry_id() const noexcept {
        return {id.data(), ::strnlen(id.data(), kMaxId)};
    }
};

// One price level: all active limit orders of an instrument side at one price.
// Price and size are exact integers in fixed units, so levels compare and sum
// without rounding.
struct Level {
    static constexpr std::int32_t kPriceDecimals = 9; // price unit is 10^-9
    static constexpr std::int32_t kSizeDecimals = 6;  // size unit is 10^-6

    // A level can hold up to UINT32_MAX individual int64 quantities in fixed units.
    __int128 size{};
    std::int64_t price{};
    std::uint32_t orders{};

    Level() = default;
    constexpr Level(std::int64_t p, __int128 quantity, std::uint32_t count) : size(quantity), price(p), orders(count) {}

    [[nodiscard]] double price_value() const noexcept {
        return static_cast<double>(price) / 1e9;
    }
    [[nodiscard]] double size_value() const noexcept {
        return static_cast<double>(size) / 1e6;
    }
    friend bool operator==(const Level&, const Level&) = default;
};

struct LevelExclusions {
    std::size_t dormant{}, market{}, precision{};
    friend bool operator==(const LevelExclusions&, const LevelExclusions&) = default;
};

class OrderBook {
    struct Side {
        std::uint32_t block{}, count{}, last_index{};
        std::uint8_t tier{};
        Level* levels{};
    };
    // Small sides share 16 KiB pages; larger blocks own a page apiece. A side
    // doubles its capacity on growth and returns its old block to the same size class.
    // Page addresses are stable while other sides grow.
    struct LevelPool {
        static constexpr unsigned kPageBits = 9; // 512 levels * 32 bytes
        std::vector<std::vector<Level>> pages;
        std::vector<std::uint32_t> free;
        std::uint32_t used{};

        static unsigned block_bits(unsigned tier) {
            return tier < kPageBits ? kPageBits - tier : 0;
        }
        Level* data(unsigned tier, std::uint32_t block) noexcept {
            const unsigned bits = block_bits(tier);
            const std::size_t offset = std::size_t{block & ((1u << bits) - 1)} << tier;
            return pages[block >> bits].data() + offset;
        }
        std::uint32_t acquire(unsigned tier) {
            if (!free.empty()) {
                const auto block = free.back();
                free.pop_back();
                return block;
            }
            if ((used >> block_bits(tier)) == pages.size())
                pages.emplace_back(std::size_t{1} << std::max(tier, kPageBits));
            return used++;
        }
    };
    struct LadderStorage {
        std::array<LevelPool, 33> pools;
        std::vector<Side> sides;

        // Acquire and fill the new block before releasing the old one.
        void make_room(Side& ladder) {
            if (ladder.levels && ladder.count < (std::size_t{1} << ladder.tier))
                return;
            const std::uint8_t tier = ladder.levels ? ladder.tier + 1 : 0;
            const auto block = pools[tier].acquire(tier);
            Level* next = pools[tier].data(tier, block);
            if (ladder.levels) {
                std::copy_n(ladder.levels, ladder.count, next);
                pools[ladder.tier].free.push_back(ladder.block);
            }
            ladder.tier = tier;
            ladder.block = block;
            ladder.levels = next;
        }
        LadderStorage() = default;
        LadderStorage(const LadderStorage& other) : pools(other.pools), sides(other.sides) {
            for (Side& side : sides)
                if (side.levels)
                    side.levels = pools[side.tier].data(side.tier, side.block);
        }
        LadderStorage(LadderStorage&&) noexcept = default;
        LadderStorage& operator=(LadderStorage other) noexcept {
            sides.swap(other.sides);
            pools.swap(other.pools);
            return *this;
        }
    };

  public:
    static constexpr std::size_t kDefaultDepth = 20;

    explicit OrderBook(std::size_t expected_orders = 1 << 16) {
        std::size_t buckets = 64;
        while (buckets < expected_orders * 2)
            buckets <<= 1;
        index_.assign(buckets, kNone);
        nodes_.reserve(expected_orders);
    }

    // Applies an OLR entry. Returns false when the entry could not be applied as
    // stated: an id too long to hold, a change or delete of an unknown order.
    template <class Entry> bool apply(std::uint32_t slot, const Entry& e) {
        const char type = e.MDEntryType.value.front();
        if (type == 'J') {
            clear(slot);
            return true;
        }
        std::array<char, Order::kMaxId + 1> id{};
        if (!e.MDEntryID.present || e.MDEntryID.value.size() > Order::kMaxId)
            return false;
        e.MDEntryID.value.copy(id.data(), Order::kMaxId);
        const std::uint32_t action = e.MDUpdateAction.value_or(0);
        std::size_t bucket = find_bucket(slot, id);
        if (action == 2) {
            if (index_[bucket] == kNone)
                return false;
            erase(bucket);
            return true;
        }
        if (index_[bucket] == kNone) {
            if (action == 1)
                return false;
            bucket = insert(bucket, slot, id);
        }
        Node& node = nodes_[index_[bucket]];
        Order& order = node.order;
        order.side = type;
        if (e.MDEntryPx.present)
            order.price = e.MDEntryPx.value;
        if (e.MDEntrySize.present)
            order.size = e.MDEntrySize.value;
        if (e.OrderStatus.present)
            order.status = e.OrderStatus.value.front();
        if constexpr (requires { e.TotalVolume; }) {
            if (e.TotalVolume.present)
                order.total_volume = e.TotalVolume;
            else if (action == 0 || (type != 'f' && type != 'g'))
                order.total_volume = {};
        }
        relevel(node);
        return true;
    }

    // Applies an OLS snapshot entry; clear(slot) first.
    template <class Entry> bool apply_snapshot(std::uint32_t slot, const Entry& e) {
        const char type = e.MDEntryType.value.front();
        if (type == 'J')
            return true;
        std::array<char, Order::kMaxId + 1> id{};
        if (!e.MDEntryID.present || e.MDEntryID.value.size() > Order::kMaxId)
            return false;
        e.MDEntryID.value.copy(id.data(), Order::kMaxId);
        std::size_t bucket = find_bucket(slot, id);
        if (index_[bucket] == kNone)
            bucket = insert(bucket, slot, id);
        Node& node = nodes_[index_[bucket]];
        Order& order = node.order;
        order.side = type;
        order.price = e.MDEntryPx.value;
        order.size = e.MDEntrySize.value;
        order.status = e.OrderStatus.present ? e.OrderStatus.value.front() : '\0';
        if constexpr (requires { e.TotalVolume; })
            order.total_volume = e.TotalVolume;
        relevel(node);
        return true;
    }

    void clear(std::uint32_t slot) {
        if (slot >= heads_.size())
            return;
        // Drop the instrument's levels at once rather than unwinding them order by order.
        ladders_.sides[slot * 2].count = 0;
        ladders_.sides[slot * 2 + 1].count = 0;
        while (heads_[slot] != kNone)
            erase(find_bucket(slot, nodes_[heads_[slot]].order.id), false);
    }

    void clear_all() {
        index_.assign(index_.size(), kNone);
        heads_.assign(heads_.size(), kNone);
        counts_.assign(counts_.size(), 0);
        for (auto& side : ladders_.sides)
            side.count = 0;
        nodes_.clear();
        free_ = kNone;
        live_ = 0;
        exclusions_ = {};
    }

    [[nodiscard]] const Order* find(std::uint32_t slot, std::string_view entry_id) const noexcept {
        std::array<char, Order::kMaxId + 1> id{};
        if (entry_id.size() > Order::kMaxId)
            return nullptr;
        std::memcpy(id.data(), entry_id.data(), entry_id.size());
        const std::uint32_t node = index_[find_bucket(slot, id)];
        return node == kNone ? nullptr : &nodes_[node].order;
    }

    // Calls visit(const Order&) for every order of the instrument, in no particular order.
    template <class Visitor> void for_each(std::uint32_t slot, Visitor&& visit) const {
        for (std::uint32_t node = slot < heads_.size() ? heads_[slot] : kNone; node != kNone; node = nodes_[node].next)
            visit(nodes_[node].order);
    }

    [[nodiscard]] std::size_t orders(std::uint32_t slot) const noexcept {
        return slot < counts_.size() ? counts_[slot] : 0;
    }
    [[nodiscard]] std::size_t orders() const noexcept {
        return live_;
    }

    // Price levels. side is '0' for bids, '1' for offers; index 0 is the best price.

    // Number of price levels on a side, however deep.
    [[nodiscard]] std::size_t levels(std::uint32_t slot, char side) const noexcept {
        const Side* all = side_levels(slot, side);
        return all ? all->count : 0;
    }
    // The index-th best level, or nullptr if the side is not that deep.
    [[nodiscard]] const Level* level(std::uint32_t slot, char side, std::size_t index = 0) const noexcept {
        const Side* all = side_levels(slot, side);
        return all && index < all->count ? all->levels + all->count - 1 - index : nullptr;
    }
    // Calls visit(const Level&) for the best `depth` levels, best first.
    template <class Visitor>
    void for_each_level(std::uint32_t slot, char side, Visitor&& visit, std::size_t depth = kDefaultDepth) const {
        const Side* all = side_levels(slot, side);
        if (!all || !all->count)
            return;
        const Level* levels = all->levels;
        for (std::size_t i = all->count, left = depth; i > 0 && left > 0; --left)
            visit(levels[--i]);
    }
    // Copies the best `depth` levels into out, best first; returns how many there were.
    std::size_t top(std::uint32_t slot, char side, Level* out, std::size_t depth = kDefaultDepth) const {
        std::size_t count = 0;
        for_each_level(slot, side, [&](const Level& l) { out[count++] = l; }, depth);
        return count;
    }
    // Orders that sit in no level because their price or size cannot be held exactly
    // in Level's units. Expected to stay zero.
    [[nodiscard]] std::size_t unlevelled() const noexcept {
        return exclusions_.precision;
    }
    [[nodiscard]] LevelExclusions excluded() const noexcept {
        return exclusions_;
    }
    // A watched instrument is sampled only when reporting. Keep its extra accounting off the update path.
    [[nodiscard]] LevelExclusions excluded(std::uint32_t slot) const noexcept {
        LevelExclusions result;
        for (auto node = slot < heads_.size() ? heads_[slot] : kNone; node != kNone; node = nodes_[node].next)
            update_exclusion(result, nodes_[node].exclusion, true);
        return result;
    }

  private:
    enum class Exclusion : std::uint8_t { None, Dormant, Market, Precision };
    static void update_exclusion(LevelExclusions& counts, Exclusion reason, bool add) noexcept {
        std::size_t* value;
        switch (reason) {
        case Exclusion::Dormant:
            value = &counts.dormant;
            break;
        case Exclusion::Market:
            value = &counts.market;
            break;
        case Exclusion::Precision:
            value = &counts.precision;
            break;
        default:
            return;
        }
        if (add)
            ++*value;
        else
            --*value;
    }
    static constexpr std::uint32_t kNone = UINT32_MAX;
    static constexpr std::uint8_t kNoSide = 2;
    struct Node {
        Order order;
        std::uint32_t previous{kNone};
        std::uint32_t next{kNone};
        // What this order currently adds to a level, kept so it can be taken back exactly.
        std::int64_t level_price{};
        std::int64_t level_size{};
        std::uint8_t level_side{kNoSide}; // 0 bid, 1 offer, kNoSide: in no level
        Exclusion exclusion{};
    };

    [[nodiscard]] const Side* side_levels(std::uint32_t slot, char side) const noexcept {
        const std::size_t index = std::size_t{slot} * 2 + (side == '1');
        return (side == '0' || side == '1') && index < ladders_.sides.size() ? &ladders_.sides[index] : nullptr;
    }

    // d in units of 10^-decimals, or false if that is not an exact 64-bit integer.
    static bool to_units(const Decimal& d, std::int32_t decimals, std::int64_t& out) noexcept {
        static constexpr std::int64_t kPow10[] = {1,
                                                  10,
                                                  100,
                                                  1'000,
                                                  10'000,
                                                  100'000,
                                                  1'000'000,
                                                  10'000'000,
                                                  100'000'000,
                                                  1'000'000'000,
                                                  10'000'000'000,
                                                  100'000'000'000,
                                                  1'000'000'000'000,
                                                  10'000'000'000'000,
                                                  100'000'000'000'000,
                                                  1'000'000'000'000'000,
                                                  10'000'000'000'000'000,
                                                  100'000'000'000'000'000,
                                                  1'000'000'000'000'000'000};
        out = d.mantissa;
        const std::int64_t shift = std::int64_t{d.exponent} + decimals;
        if (d.mantissa == 0 || shift == 0)
            return true;
        if (shift > 18 || shift < -18)
            return false;
        if (shift > 0)
            return !__builtin_mul_overflow(d.mantissa, kPow10[shift], &out);
        out = d.mantissa / kPow10[-shift];
        return d.mantissa % kPow10[-shift] == 0;
    }

    // First level at or beyond the price, counting from the far end of the book toward the
    // best; end() if the price is better than every level. A binary search without
    // data-dependent branches: where an update lands is not predictable.
    // Returns a position, so a growth of the side's storage cannot invalidate it.
    static std::size_t seek(Side& ladder, std::uint8_t side, std::int64_t price) noexcept {
        const Level* first = ladder.levels;
        const Level* base = first;
        std::size_t count = ladder.count;
        if (ladder.last_index < count && first[ladder.last_index].price == price)
            return ladder.last_index;
        if (!count)
            return 0;
        if (side == 0) {
            for (; count > 1; count -= count / 2)
                base += base[count / 2 - 1].price < price ? count / 2 : 0;
            base += base->price < price;
        } else {
            for (; count > 1; count -= count / 2)
                base += base[count / 2 - 1].price > price ? count / 2 : 0;
            base += base->price > price;
        }
        return ladder.last_index = static_cast<std::uint32_t>(base - first);
    }

    // Brings the levels in line with the order's current fields. Call after any change to them.
    void relevel(Node& node) {
        const Order& order = node.order;
        std::uint8_t side = kNoSide;
        std::int64_t price = 0, size = 0;
        Exclusion reason = Exclusion::None;
        if (order.side == 'f' || order.side == 'g') {
            reason = Exclusion::Market;
        } else if (order.status == 'T') {
            reason = Exclusion::Dormant;
        } else if (order.side == '0' || order.side == '1') {
            if (to_units(order.price, Level::kPriceDecimals, price) && to_units(order.size, Level::kSizeDecimals, size))
                side = order.side == '1';
            else
                reason = Exclusion::Precision;
        }
        if (reason != node.exclusion) [[unlikely]] {
            update_exclusion(exclusions_, node.exclusion, false);
            update_exclusion(exclusions_, reason, true);
            node.exclusion = reason;
        }
        if (side == node.level_side && (side == kNoSide || price == node.level_price)) {
            if (side != kNoSide && size != node.level_size) {
                Side& ladder = ladders_.sides[std::size_t{order.slot} * 2 + side];
                Level* levels = ladder.levels;
                levels[seek(ladder, side, price)].size += static_cast<__int128>(size) - node.level_size;
            }
        } else {
            unlevel(node);
            if (side != kNoSide) {
                Side& ladder = ladders_.sides[std::size_t{order.slot} * 2 + side];
                Level* levels = ladder.levels;
                const auto i = seek(ladder, side, price);
                if (i < ladder.count && levels[i].price == price) {
                    levels[i].size += size;
                    ++levels[i].orders;
                } else {
                    ladders_.make_room(ladder);
                    levels = ladder.levels;
                    std::move_backward(levels + i, levels + ladder.count, levels + ladder.count + 1);
                    levels[i] = {price, size, 1};
                    ++ladder.count;
                }
            }
        }
        node.level_side = side;
        node.level_price = price;
        node.level_size = size;
    }

    // Takes the order's contribution out of its level.
    void unlevel(Node& node) {
        if (node.level_side == kNoSide)
            return;
        Side& side = ladders_.sides[std::size_t{node.order.slot} * 2 + node.level_side];
        Level* levels = side.levels;
        const auto i = seek(side, node.level_side, node.level_price);
        levels[i].size -= node.level_size;
        if (--levels[i].orders == 0) {
            std::move(levels + i + 1, levels + side.count, levels + i);
            --side.count;
        }
        node.level_side = kNoSide;
    }

    static std::size_t hash(std::uint32_t slot, const std::array<char, Order::kMaxId + 1>& id) noexcept {
        std::uint64_t words[3];
        std::memcpy(words, id.data(), sizeof(words));
        std::uint64_t h = (words[0] ^ slot) * 0x9E3779B97F4A7C15ull;
        h = (h ^ (h >> 29) ^ words[1]) * 0xBF58476D1CE4E5B9ull;
        h = (h ^ (h >> 32) ^ words[2]) * 0x94D049BB133111EBull;
        return static_cast<std::size_t>(h >> 20);
    }

    // Bucket holding the order, or the empty bucket where it would go.
    [[nodiscard]] std::size_t find_bucket(std::uint32_t slot,
                                          const std::array<char, Order::kMaxId + 1>& id) const noexcept {
        const std::size_t mask = index_.size() - 1;
        std::size_t bucket = hash(slot, id) & mask;
        while (index_[bucket] != kNone) {
            const Order& order = nodes_[index_[bucket]].order;
            if (order.slot == slot && order.id == id)
                break;
            bucket = (bucket + 1) & mask;
        }
        return bucket;
    }

    std::size_t insert(std::size_t bucket, std::uint32_t slot, const std::array<char, Order::kMaxId + 1>& id) {
        if ((live_ + 1) * 2 > index_.size()) {
            grow();
            bucket = find_bucket(slot, id);
        }
        std::uint32_t node = free_;
        if (node != kNone) {
            free_ = nodes_[node].next;
        } else {
            node = static_cast<std::uint32_t>(nodes_.size());
            nodes_.emplace_back();
        }
        if (slot >= heads_.size()) {
            heads_.resize(slot + 1, kNone);
            counts_.resize(slot + 1, 0);
            ladders_.sides.resize((std::size_t{slot} + 1) * 2);
        }
        Node& fresh = nodes_[node];
        fresh.level_side = kNoSide;
        fresh.exclusion = Exclusion::None;
        fresh.order = Order{};
        fresh.order.id = id;
        fresh.order.slot = slot;
        fresh.previous = kNone;
        fresh.next = heads_[slot];
        if (fresh.next != kNone)
            nodes_[fresh.next].previous = node;
        heads_[slot] = node;
        ++counts_[slot];
        ++live_;
        index_[bucket] = node;
        return bucket;
    }

    // from_levels is false only when the caller has already dropped the instrument's levels.
    void erase(std::size_t bucket, bool from_levels = true) {
        const std::uint32_t node = index_[bucket];
        Node& gone = nodes_[node];
        if (from_levels)
            unlevel(gone);
        if (gone.exclusion != Exclusion::None) [[unlikely]]
            update_exclusion(exclusions_, gone.exclusion, false);
        if (gone.previous != kNone)
            nodes_[gone.previous].next = gone.next;
        else
            heads_[gone.order.slot] = gone.next;
        if (gone.next != kNone)
            nodes_[gone.next].previous = gone.previous;
        --counts_[gone.order.slot];
        --live_;
        gone.next = free_;
        free_ = node;
        // Backward-shift deletion keeps probe chains intact without tombstones.
        const std::size_t mask = index_.size() - 1;
        std::size_t hole = bucket;
        for (std::size_t next = (hole + 1) & mask; index_[next] != kNone; next = (next + 1) & mask) {
            const Order& order = nodes_[index_[next]].order;
            const std::size_t home = hash(order.slot, order.id) & mask;
            if (((next - home) & mask) >= ((next - hole) & mask)) {
                index_[hole] = index_[next];
                hole = next;
            }
        }
        index_[hole] = kNone;
    }

    void grow() {
        index_.assign(index_.size() * 2, kNone);
        const std::size_t mask = index_.size() - 1;
        for (std::uint32_t head : heads_)
            for (std::uint32_t node = head; node != kNone; node = nodes_[node].next) {
                std::size_t bucket = hash(nodes_[node].order.slot, nodes_[node].order.id) & mask;
                while (index_[bucket] != kNone)
                    bucket = (bucket + 1) & mask;
                index_[bucket] = node;
            }
    }

    std::vector<Node> nodes_;
    std::vector<std::uint32_t> index_; // node index per bucket
    std::vector<std::uint32_t> heads_; // first node per instrument slot
    std::vector<std::uint32_t> counts_;
    LadderStorage ladders_; // per slot: bids at 2*slot, offers at 2*slot+1; best level last
    LevelExclusions exclusions_;
    std::uint32_t free_{kNone};
    std::size_t live_{};
};

} // namespace moex::fast::asts
