#include "moex/plaza2/cgate/plaza2_full_order_log.hpp"
#include "moex/plaza2/cgate/plaza2_decimal.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>
#include <unordered_map>

namespace moex::plaza2::cgate {
namespace {
// Fixed order/session/level nodes are reused on erase; large_ holds hash buckets.
class BookArena final : public std::pmr::memory_resource {
    struct alignas(std::max_align_t) Block {
        std::byte bytes[128];
    };
    std::vector<Block> nodes_;
    std::vector<std::byte> large_;
    std::size_t next_{}, large_next_{};
    void* free_{};
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        if (alignment > alignof(Block))
            throw std::bad_alloc();
        if (bytes <= sizeof(Block)) {
            if (free_) {
                void* p = free_;
                std::memcpy(&free_, p, sizeof(free_));
                return p;
            }
            if (next_ == nodes_.size())
                throw std::bad_alloc();
            return &nodes_[next_++];
        }
        const auto at = (large_next_ + alignment - 1) & ~(alignment - 1);
        if (at > large_.size() || bytes > large_.size() - at)
            throw std::bad_alloc();
        large_next_ = at + bytes;
        return large_.data() + at;
    }
    void do_deallocate(void* p, std::size_t bytes, std::size_t) override {
        if (bytes <= sizeof(Block)) {
            std::memcpy(p, &free_, sizeof(free_));
            free_ = p;
        }
    }
    bool do_is_equal(const std::pmr::memory_resource& rhs) const noexcept override {
        return this == &rhs;
    }

  public:
    BookArena(std::size_t orders, std::size_t levels)
        : nodes_(orders * 2 + levels * 4 + 32), large_(orders * 24 + 4096) {}
    std::size_t bytes() const {
        return nodes_.size() * sizeof(Block) + large_.size();
    }
};
constexpr std::uint64_t kNonQuote = 0x4, kIoc = 0x80002, kMultileg = 0x8000000;
Plaza2Error failure(std::string_view message) {
    return {.code = Plaza2ErrorCode::DecodeFailed, .message = std::string(message)};
}
using BoundField = Plaza2RawFieldBinding;
void require(bool condition, std::string_view message) {
    if (!condition)
        throw std::invalid_argument("Full Order Log " + std::string(message));
}
struct Binding {
    std::size_t index{}, row_size{};
    BoundField isin, session, order, row, rev, act, price, rest, status, dir, action, moment;
};
enum class TableKind { OrdersLog, Orders, Info, System, Heartbeat };
constexpr std::string_view table_name(TableKind kind) {
    switch (kind) {
    case TableKind::OrdersLog:
        return "orders_log";
    case TableKind::Orders:
        return "orders";
    case TableKind::Info:
        return "info";
    case TableKind::System:
        return "sys_events";
    case TableKind::Heartbeat:
        return "heartbeat";
    }
    return {};
}
struct BoundTable {
    const Plaza2RawTableBinding* original{};
    std::size_t index{}, size{};
    TableKind kind{};
};
BoundField field(const Plaza2RawTableBinding& table, std::string_view name, std::string_view type, std::size_t size) {
    const auto i =
        std::find_if(table.fields.begin(), table.fields.end(), [&](const auto& f) { return f.name == name; });
    if (i == table.fields.end() || i->type_token != type || i->size != size || i->offset > table.row_size ||
        size > table.row_size - i->offset)
        throw std::invalid_argument("Full Order Log missing or incompatible field: " + std::string(name));
    return *i;
}
Binding bind(const Plaza2RawTableBinding& t, bool log) {
    Binding b{.index = t.index, .row_size = t.row_size};
    b.isin = field(t, "isin_id", "i4", 4);
    b.session = field(t, "sess_id", "i4", 4);
    b.order = field(t, "public_order_id", "i8", 8);
    b.row = field(t, "replID", "i8", 8);
    b.rev = field(t, "replRev", "i8", 8);
    b.act = field(t, "replAct", "i8", 8);
    b.price = field(t, "price", "d16.5", 11);
    b.rest = field(t, "public_amount_rest", "i8", 8);
    b.status = field(t, "xstatus", "i8", 8);
    b.dir = field(t, "dir", "i1", 1);
    b.moment = field(t, "moment_ns", "u8", 8);
    if (log)
        b.action = field(t, "public_action", "i1", 1);
    return b;
}
template <class T> T read(const Plaza2ListenerEvent& e, const BoundField& f) {
    if (f.offset > e.raw_payload.size() || f.size > e.raw_payload.size() - f.offset ||
        (!e.raw_nulls.empty() && (f.index >= e.raw_nulls.size() || e.raw_nulls[f.index])))
        throw std::invalid_argument("Full Order Log truncated or null required field");
    return public_wire::load<T>(e.raw_payload, f.offset);
}
} // namespace

struct Plaza2FullOrderLog::Impl {
    struct Instrument {
        LevelMap published[2], dirty[2];
        std::uint64_t revision{}, moment{}, committed_moment{};
        std::pmr::map<std::int32_t, std::size_t> sessions;
        std::int32_t committed_session{};
        bool touched{}, crossed{}, scheduled{};
        explicit Instrument(std::pmr::memory_resource* r)
            : published{LevelMap(r), LevelMap(r)}, dirty{LevelMap(r), LevelMap(r)}, sessions(r) {}
    };
    struct Source {
        std::int64_t row{}, revision{};
    };
    struct Order {
        std::int64_t price{}, quantity{};
        Source source[2]{};
        std::size_t instrument{};
        std::int32_t session{};
        unsigned current{};
        bool bid{};
    };
    BookArena arena;
    std::pmr::unordered_map<std::int64_t, Order> orders;
    std::vector<std::int32_t> isins;
    std::vector<Instrument> books;
    std::vector<std::size_t> pending_instruments;
    std::vector<std::int32_t> committed_instruments;
    std::array<BoundTable, 5> tables{};
    std::size_t table_count{};
    std::size_t order_capacity, level_capacity, active_levels{}, dirty_levels{}, committed_count{};
    Binding log, snapshot;
    BoundField info_life, info_publication, info_rev, heartbeat_id, heartbeat_rev, heartbeat_act, heartbeat_time;
    std::size_t info_size{}, sys_index{}, sys_size{};
    std::size_t info_index{}, heartbeat_index{}, heartbeat_size{};
    FullOrderLogMetrics metrics;
    std::uint64_t epoch{}, life{}, initial_life{}, info_log_life{}, pending_log_life{}, event_position{};
    bool online_seen{}, unframed_snapshot{}, snapshot_framed{}, skip_empty_online_commit{};
    bool have_life{}, have_info{}, pending_info{}, bound{}, online{}, transaction{}, valid{}, waiting_snapshot{},
        snapshot_seen{};
    Clock::time_point committed_at{};
    Impl(std::span<const std::int32_t> ids, std::size_t oc, std::size_t lc)
        : arena(oc, lc), orders(&arena), isins(ids.begin(), ids.end()), order_capacity(oc), level_capacity(lc) {
        require(oc && lc && !ids.empty(), "requires instruments and capacities");
        std::sort(isins.begin(), isins.end());
        require(std::adjacent_find(isins.begin(), isins.end()) == isins.end(), "duplicate instrument");
        orders.max_load_factor(0.7f);
        orders.reserve(oc);
        books.reserve(isins.size());
        pending_instruments.reserve(isins.size());
        committed_instruments.reserve(isins.size());
        for (auto id : isins) {
            require(id > 0, "invalid isin");
            books.emplace_back(&arena);
        }
    }
    std::size_t instrument(std::int32_t id) const {
        const auto i = std::lower_bound(isins.begin(), isins.end(), id);
        return i == isins.end() || *i != id ? isins.size() : i - isins.begin();
    }
    void clear() {
        orders.clear();
        pending_instruments.clear();
        committed_instruments = isins;
        active_levels = dirty_levels = committed_count = 0;
        for (auto& b : books) {
            for (auto side : {0, 1}) {
                b.published[side].clear();
                b.dirty[side].clear();
            }
            b.revision = b.moment = b.committed_moment = 0;
            b.sessions.clear();
            b.committed_session = 0;
            b.touched = b.crossed = b.scheduled = false;
        }
        valid = online = transaction = have_info = pending_info = snapshot_seen = false;
        online_seen = unframed_snapshot = snapshot_framed = skip_empty_online_commit = false;
        info_log_life = pending_log_life = 0;
        committed_at = {};
        ++epoch;
    }
    void schedule(std::size_t index) {
        if (!books[index].scheduled) {
            books[index].scheduled = true;
            pending_instruments.push_back(index);
        }
    }
    const BoundTable* table(const Plaza2ListenerEvent& event) const noexcept {
        for (std::size_t n = 0; n < table_count; ++n) {
            const auto& t = tables[n];
            if (event.table_index == t.index && event.raw_table == t.original)
                return &t;
        }
        // Replay/test adapters may supply equivalent bindings at new addresses.
        for (std::size_t n = 0; n < table_count; ++n) {
            const auto& t = tables[n];
            if (event.table_index == t.index && event.raw_table && event.raw_table->name == table_name(t.kind))
                return &t;
        }
        return nullptr;
    }
    void adjust(const Order& o, std::int64_t delta) {
        schedule(o.instrument);
        auto& book = books[o.instrument];
        const auto side = o.bid ? 0 : 1;
        auto& dirty = book.dirty[side];
        auto at = dirty.lower_bound(o.price);
        const bool staged = at != dirty.end() && at->first == o.price;
        const auto current = staged ? book.published[side].end() : book.published[side].find(o.price);
        const auto old = staged ? at->second : current == book.published[side].end() ? 0 : current->second;
        require(delta >= -old && (delta <= 0 || old <= INT64_MAX - delta), "aggregate quantity overflow");
        const auto quantity = old + delta;
        if (quantity && !old) {
            if (active_levels == level_capacity)
                throw std::bad_alloc();
            ++active_levels;
        } else if (!quantity && old)
            --active_levels;
        if (staged)
            at->second = quantity;
        else {
            if (++dirty_levels > level_capacity * 2)
                throw std::bad_alloc();
            dirty.emplace_hint(at, o.price, quantity);
        }
    }
    void touch(std::size_t index, const Plaza2ListenerEvent& e, const Binding& b) {
        auto& book = books[index];
        book.moment = std::max(book.moment, read<std::uint64_t>(e, b.moment));
        book.touched = true;
        schedule(index);
    }
    void remove_session(const Order& o) {
        auto& sessions = books[o.instrument].sessions;
        const auto i = sessions.find(o.session);
        require(i != sessions.end() && i->second, "missing order session count");
        if (!--i->second)
            sessions.erase(i);
    }
    void retire(const Order& o) {
        adjust(o, -o.quantity);
        remove_session(o);
    }
    void erase(std::pmr::unordered_map<std::int64_t, Order>::iterator i) {
        retire(i->second);
        orders.erase(i);
    }
    void row(const Plaza2ListenerEvent& e) {
        require(e.raw_table != nullptr, "missing row binding");
        const auto* table = this->table(e);
        require(bound && table, "unknown table index");
        const bool is_log = table->kind == TableKind::OrdersLog, is_order = table->kind == TableKind::Orders;
        const bool is_heartbeat = table->kind == TableKind::Heartbeat;
        const auto& b = is_log ? log : snapshot;
        const auto expected_size = table->size;
        if (e.raw_payload.size() < expected_size)
            require(false, "row size table=" + e.raw_table->name + " actual=" + std::to_string(e.raw_payload.size()) +
                               " expected=" + std::to_string(expected_size));
        if (online_seen && !transaction)
            require(false, "row outside transaction table=" + e.raw_table->name +
                               " online_seen=yes event_kind=" + std::to_string(static_cast<unsigned>(e.kind)) +
                               " event_position=" + std::to_string(event_position));
        if (is_heartbeat) {
            require(read<std::int64_t>(e, heartbeat_id) >= 0 && read<std::int64_t>(e, heartbeat_rev) >= 0,
                    "invalid heartbeat identity or revision");
            if (!read<std::int64_t>(e, heartbeat_act)) {
                using namespace std::chrono;
                const auto time = read<public_wire::Time>(e, heartbeat_time);
                const auto date = year{time.year} / month{time.month} / day{time.day};
                require(date.ok() && time.hour < 24 && time.minute < 60 && time.second < 60 && time.msec < 1000,
                        "invalid heartbeat server time");
            }
            return;
        }
        if (!online_seen && !transaction)
            unframed_snapshot = true;
        if (online_seen)
            skip_empty_online_commit = false;
        if (table->kind == TableKind::Info) {
            const auto publication = read<std::int8_t>(e, info_publication);
            const auto value = read<std::int64_t>(e, info_life), revision = read<std::int64_t>(e, info_rev);
            require(publication >= 0 && publication <= 1 && value >= 0 && revision >= 0, "invalid snapshot info");
            if (!online_seen) {
                pending_info = false;
                if (!publication)
                    have_info = false;
            }
            if (publication == 1) {
                pending_log_life = value;
                pending_info = true;
                snapshot_seen = true;
            }
            return;
        }
        if (!is_log && !is_order)
            return;
        ++metrics.rows_total;
        if (!is_log)
            snapshot_seen = true;
        const auto index = instrument(read<std::int32_t>(e, b.isin));
        if (index == isins.size()) {
            ++metrics.rows_filtered;
            return;
        }
        const auto id = read<std::int64_t>(e, b.order), rev = read<std::int64_t>(e, b.rev),
                   row_id = read<std::int64_t>(e, b.row);
        const auto act = read<std::int64_t>(e, b.act);
        const unsigned source = is_log ? 1 : 0;
        auto i = orders.find(id);
        require(id > 0 && rev >= 0, "invalid identity or revision");
        require(i == orders.end() || i->second.instrument == index, "order identity contradicts instrument");
        if (act) {
            if (i != orders.end() && i->second.current == source && i->second.source[source].row == row_id &&
                rev >= i->second.source[source].revision) {
                touch(index, e, b);
                erase(i);
            } else
                ++metrics.retired_rows_ignored;
            return;
        }
        if (i != orders.end() && rev < i->second.source[source].revision) {
            ++metrics.retired_rows_ignored;
            return;
        }
        const auto action = is_log ? read<std::int8_t>(e, b.action) : 1;
        require(action >= 0 && action <= 2, "unknown action");
        if (action == 0) {
            if (i != orders.end()) {
                touch(index, e, b);
                erase(i);
            }
            return;
        }
        if (i == orders.end() && action == 2) {
            ++metrics.ignored_executions;
            return;
        }
        const auto status = static_cast<std::uint64_t>(read<std::int64_t>(e, b.status));
        if (i == orders.end() && (status & (kNonQuote | kMultileg | kIoc))) {
            ++metrics.excluded_adds;
            return;
        }
        const auto quantity = read<std::int64_t>(e, b.rest);
        const auto dir = read<std::int8_t>(e, b.dir);
        const auto price = public_wire::decimal_scaled(read<public_wire::Bcd16_5>(e, b.price));
        require(price && quantity >= 0 && (dir == 1 || dir == 2), "invalid price, remainder, or direction");
        touch(index, e, b);
        if (i != orders.end()) {
            auto& o = i->second;
            require(o.price == *price && o.bid == (dir == 1), "order attributes changed");
            require(action != 2 || quantity <= o.quantity, "execution increases remainder");
            if (!quantity) {
                erase(i);
                return;
            }
            if (o.session && read<std::int32_t>(e, b.session) != o.session) {
                // A contradictory update cannot retag the retained order into a new session.
                remove_session(o);
                o.session = 0;
                ++books[index].sessions[0];
            }
            adjust(o, quantity - o.quantity);
            o.quantity = quantity;
            o.source[source] = {row_id, rev};
            o.current = source;
        } else if (quantity) {
            if (orders.size() == order_capacity)
                throw std::bad_alloc();
            Order o{.price = *price,
                    .quantity = quantity,
                    .instrument = index,
                    .session = std::max(0, read<std::int32_t>(e, b.session)),
                    .current = source,
                    .bid = dir == 1};
            o.source[source] = {row_id, rev};
            adjust(o, quantity);
            orders.emplace(id, o);
            ++books[index].sessions[o.session];
        }
    }
    void commit(Plaza2FullOrderLog& owner) {
        if (online && pending_info && have_info && pending_log_life != info_log_life)
            throw std::invalid_argument("Full Order Log snapshot log life changed; fresh snapshot required");
        const bool snapshot_commit = !valid;
        if (snapshot_commit)
            for (std::size_t n = 0; n < books.size(); ++n)
                schedule(n); // Initial empty books need the same publication boundary.
        committed_instruments.clear();
        for (const auto n : pending_instruments) {
            auto& b = books[n];
            committed_instruments.push_back(isins[n]);
            bool changed = false;
            for (auto side : {0, 1}) {
                for (const auto& [price, quantity] : b.dirty[side]) {
                    auto& levels = b.published[side];
                    auto i = levels.lower_bound(price);
                    const bool exists = i != levels.end() && i->first == price;
                    const auto old = exists ? i->second : 0;
                    if (old == quantity)
                        continue;
                    changed = true;
                    if (!quantity)
                        levels.erase(i);
                    else if (exists)
                        i->second = quantity;
                    else
                        levels.emplace_hint(i, price, quantity);
                }
                b.dirty[side].clear();
            }
            if (changed || (online && !b.revision))
                ++b.revision;
            const bool cross = !b.published[0].empty() && !b.published[1].empty() &&
                               b.published[0].rbegin()->first >= b.published[1].begin()->first;
            if (cross != b.crossed) {
                b.crossed = cross;
                ++metrics.crossed_transitions;
                if (owner.on_crossed)
                    owner.on_crossed(isins[n], cross);
            }
            b.committed_moment = b.moment;
            b.committed_session = b.sessions.size() == 1 ? b.sessions.begin()->first : 0;
        }
        if (pending_info) {
            info_log_life = pending_log_life;
            have_info = true;
            pending_info = false;
        }
        dirty_levels = 0;
        committed_count = orders.size();
        transaction = false;
        committed_at = Clock::now();
        valid = online && (!waiting_snapshot || snapshot_seen);
        if (valid)
            waiting_snapshot = false;
        std::uint64_t utc{};
        for (const auto index : pending_instruments) {
            auto& b = books[index];
            if (online && b.touched && b.moment) {
                if (!utc)
                    utc = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                         std::chrono::system_clock::now().time_since_epoch())
                                                         .count());
                if (b.moment > utc)
                    ++metrics.exchange_ahead_of_clock;
                const auto age = b.moment > utc ? 0 : utc - b.moment;
                auto& samples = snapshot_commit ? metrics.snapshot_age_samples : metrics.lag_samples;
                auto& last = snapshot_commit ? metrics.snapshot_age_last_ns : metrics.lag_last_ns;
                auto& max = snapshot_commit ? metrics.snapshot_age_max_ns : metrics.lag_max_ns;
                auto& sum = snapshot_commit ? metrics.snapshot_age_sum_ns : metrics.lag_sum_ns;
                ++samples;
                last = age;
                if (!snapshot_commit && (samples == 1 || age > max)) {
                    metrics.lag_max_observed_utc_ns = utc;
                    metrics.lag_max_exchange_moment_ns = b.moment;
                    metrics.lag_max_isin_id = isins[index];
                }
                max = std::max(max, age);
                sum += std::min(age, UINT64_MAX - sum);
            }
            b.touched = b.scheduled = false;
        }
        pending_instruments.clear();
    }
};

Plaza2FullOrderLog::Plaza2FullOrderLog(std::span<const std::int32_t> ids, std::size_t orders, std::size_t levels)
    : impl_(std::make_unique<Impl>(ids, orders, levels)) {}
Plaza2FullOrderLog::~Plaza2FullOrderLog() = default;
void Plaza2FullOrderLog::reset(bool require_snapshot) {
    const bool transaction = require_snapshot && impl_->transaction;
    impl_->clear();
    impl_->waiting_snapshot = require_snapshot;
    impl_->transaction = transaction;
    impl_->snapshot_framed = transaction;
    if (on_invalidate)
        on_invalidate();
}
void Plaza2FullOrderLog::on_plaza2_listener_error(const Plaza2Error&) noexcept {
    try {
        reset();
        impl_->bound = false;
    } catch (...) {
    }
}
Plaza2Error Plaza2FullOrderLog::on_plaza2_listener_event(const Plaza2ListenerEvent& e) {
    auto& p = *impl_;
    if (e.kind == Plaza2ListenerEventKind::Open) {
        p.event_position = 0;
        p.online_seen = false;
    }
    ++p.event_position;
    try {
        using Kind = Plaza2ListenerEventKind;
        switch (e.kind) {
        case Kind::Open: {
            reset();
            p.bound = false;
            p.table_count = 0;
            p.have_life = false;
            p.life = p.initial_life = 0;
            require(e.raw_tables.size() == 4 || e.raw_tables.size() == 5,
                    "requires orders_log, sys_events, orders and info, with optional heartbeat");
            const auto table = [&](std::string_view name) -> const Plaza2RawTableBinding& {
                const auto i = std::find_if(e.raw_tables.begin(), e.raw_tables.end(),
                                            [&](const auto& t) { return t.name == name; });
                if (i == e.raw_tables.end())
                    require(false, "missing table: " + std::string(name));
                return *i;
            };
            const auto& sys = table("sys_events");
            p.sys_index = sys.index;
            p.sys_size = sys.row_size;
            p.log = bind(table("orders_log"), true);
            p.snapshot = bind(table("orders"), false);
            const auto& info = table("info");
            p.info_rev = field(info, "trades_rev", "i8", 8);
            p.info_size = info.row_size;
            p.info_life = field(info, "trades_lifenum", "i8", 8);
            p.info_publication = field(info, "publication_state", "i1", 1);
            p.info_index = info.index;
            p.heartbeat_size = 0;
            if (e.raw_tables.size() == 5) {
                const auto& heartbeat = table("heartbeat");
                p.heartbeat_id = field(heartbeat, "replID", "i8", 8);
                p.heartbeat_rev = field(heartbeat, "replRev", "i8", 8);
                p.heartbeat_act = field(heartbeat, "replAct", "i8", 8);
                p.heartbeat_time = field(heartbeat, "server_time", "t", sizeof(public_wire::Time));
                p.heartbeat_index = heartbeat.index;
                p.heartbeat_size = heartbeat.row_size;
            }
            for (const auto kind :
                 {TableKind::OrdersLog, TableKind::Orders, TableKind::Info, TableKind::System, TableKind::Heartbeat}) {
                if (kind == TableKind::Heartbeat && e.raw_tables.size() == 4)
                    continue;
                const auto& current = table(table_name(kind));
                p.tables[p.table_count++] = {&current, current.index, current.row_size, kind};
            }
            p.bound = true;
            break;
        }
        case Kind::TransactionBegin:
            require(!p.transaction && p.bound, "invalid transaction begin");
            if (!p.online_seen)
                p.snapshot_framed = true;
            p.transaction = true;
            break;
        case Kind::SnapshotAdmission:
            require(p.bound && !p.online_seen && e.raw_table && e.raw_table->name == "orders" &&
                        e.raw_payload.empty() && e.raw_nulls.empty() && e.unsigned_value <= 1 &&
                        bool(e.unsigned_value) == !p.transaction,
                    "invalid snapshot admission marker");
            p.snapshot_seen = true;
            p.unframed_snapshot |= bool(e.unsigned_value);
            break;
        case Kind::StreamData:
            p.row(e);
            break;
        case Kind::TransactionCommit:
            require(p.transaction, "commit without begin");
            if (!p.online_seen || !p.online || p.skip_empty_online_commit) {
                if (!p.online_seen && p.pending_info) {
                    p.info_log_life = p.pending_log_life;
                    p.have_info = true;
                    p.pending_info = false;
                }
                p.transaction = false;
                p.skip_empty_online_commit = false;
                break; // Snapshot TN_COMMIT never exposes staged rows.
            }
            p.commit(*this);
            if (p.valid && on_commit)
                on_commit(*this);
            break;
        case Kind::Online:
            require(p.bound, "ONLINE without bound OPEN");
            if (p.online_seen && p.online)
                break;
            p.online_seen = true;
            p.online = !p.waiting_snapshot || p.snapshot_seen || !p.snapshot_framed;
            if (!p.online)
                break;
            // p2ordbook consumes info.trades_rev to bind the legs internally.
            // Its ONLINE is completion authority even when no info callback is exposed.
            p.snapshot_seen = true;
            if (p.unframed_snapshot || !p.snapshot_framed) {
                const bool transaction = p.transaction;
                p.commit(*this);
                p.transaction = transaction;
                p.skip_empty_online_commit = transaction;
                p.unframed_snapshot = false;
                if (p.valid && on_commit)
                    on_commit(*this);
            }
            break; // A fully framed snapshot still waits for the following commit.
        case Kind::LifeNum:
            ++p.metrics.life_events;
            if (p.have_life && p.life != e.unsigned_value &&
                !((p.have_info && (p.info_log_life == e.unsigned_value || p.initial_life == e.unsigned_value)) ||
                  (!p.online_seen && p.pending_info &&
                   (p.pending_log_life == e.unsigned_value || p.initial_life == e.unsigned_value))))
                reset(true);
            if (!p.have_life)
                p.initial_life = e.unsigned_value;
            p.life = e.unsigned_value;
            p.have_life = true;
            break;
        case Kind::ClearDeleted: {
            ++p.metrics.clear_deleted_events;
            if (!e.raw_table ||
                (e.raw_table->name != "orders_log" && e.raw_table->name != "orders" && e.raw_table->name != "info"))
                break;
            require(e.raw_table->index == e.table_index, "ClearDeleted index mismatch");
            if (e.signed_value == INT64_MAX) {
                p.metrics.clear_deleted_erased += p.orders.size();
                reset(true);
            } else if (e.raw_table->name != "info") {
                const unsigned source = e.raw_table->name == "orders_log" ? 1 : 0;
                p.metrics.clear_deleted_erased += std::erase_if(p.orders, [&](const auto& item) {
                    const auto& o = item.second;
                    const auto& row = o.source[source];
                    if (!row.row || row.revision >= e.signed_value || (!source && o.current != source))
                        return false;
                    p.retire(o);
                    return true;
                });
            }
            break;
        }
        case Kind::Close:
            reset();
            p.bound = false;
            break;
        default:
            break;
        }
    } catch (const std::bad_alloc&) {
        reset();
        p.bound = false;
        return failure("Full Order Log bounded storage exhausted; fresh snapshot required");
    } catch (const std::exception& ex) {
        auto error = failure(ex.what());
        if (e.kind == Plaza2ListenerEventKind::Open)
            error.code = Plaza2ErrorCode::IncompatibleScheme;
        reset();
        p.bound = false;
        return error;
    }
    return {};
}
bool Plaza2FullOrderLog::needs_fresh_snapshot() const noexcept {
    return impl_->waiting_snapshot;
}
bool Plaza2FullOrderLog::valid() const noexcept {
    return impl_->valid;
}
bool Plaza2FullOrderLog::crossed(std::int32_t isin) const noexcept {
    const auto n = impl_->instrument(isin);
    return n < impl_->books.size() && impl_->books[n].crossed;
}
std::uint64_t Plaza2FullOrderLog::exchange_moment_ns(std::int32_t isin) const noexcept {
    const auto n = impl_->instrument(isin);
    return n < impl_->books.size() ? impl_->books[n].committed_moment : 0;
}
std::int32_t Plaza2FullOrderLog::committed_session_id(std::int32_t isin) const noexcept {
    const auto n = impl_->instrument(isin);
    if (!impl_->valid || n == impl_->books.size())
        return 0;
    const auto& b = impl_->books[n];
    return b.published[0].empty() && b.published[1].empty() ? 0 : b.committed_session;
}
FullOrderLogMetrics Plaza2FullOrderLog::metrics() const noexcept {
    return impl_->metrics;
}
std::optional<std::uint64_t> Plaza2FullOrderLog::committed_log_lifenum() const noexcept {
    return impl_->have_info ? std::optional{impl_->info_log_life} : std::nullopt;
}
bool Plaza2FullOrderLog::should_log_listener_event(const Plaza2ListenerEvent& e) const noexcept {
    using Kind = Plaza2ListenerEventKind;
    return e.kind != Kind::TransactionBegin && e.kind != Kind::TransactionCommit && e.kind != Kind::ReplState &&
           e.kind != Kind::Timeout &&
           (e.kind != Kind::StreamData || (e.raw_table && e.raw_table->name == "sys_events"));
}
std::uint64_t Plaza2FullOrderLog::epoch() const noexcept {
    return impl_->epoch;
}
std::uint64_t Plaza2FullOrderLog::revision(std::int32_t isin) const noexcept {
    const auto n = impl_->instrument(isin);
    return n == impl_->books.size() ? 0 : impl_->books[n].revision;
}
Plaza2FullOrderLog::Clock::time_point Plaza2FullOrderLog::committed_at() const noexcept {
    return impl_->committed_at;
}
std::span<const std::int32_t> Plaza2FullOrderLog::instruments() const noexcept {
    return impl_->isins;
}
std::span<const std::int32_t> Plaza2FullOrderLog::committed_instruments() const noexcept {
    return impl_->committed_instruments;
}
const Plaza2FullOrderLog::LevelMap& Plaza2FullOrderLog::levels(std::int32_t isin, bool bid) const {
    const auto n = impl_->instrument(isin);
    if (n == impl_->books.size())
        throw std::out_of_range("Full Order Log instrument not configured");
    return impl_->books[n].published[bid ? 0 : 1];
}
std::size_t Plaza2FullOrderLog::memory_bytes() const noexcept {
    return impl_->arena.bytes() + impl_->books.capacity() * sizeof(Impl::Instrument) +
           (impl_->isins.capacity() + impl_->committed_instruments.capacity()) * sizeof(std::int32_t) +
           impl_->pending_instruments.capacity() * sizeof(std::size_t) + sizeof(Impl);
}
std::size_t Plaza2FullOrderLog::order_count() const noexcept {
    return impl_->committed_count;
}
bool Plaza2FullOrderLog::inspect_committed_orders(const std::function<void(const FullOrderLogOrder&)>& visitor) const {
    if (!impl_->valid || impl_->transaction || impl_->dirty_levels)
        return false;
    for (const auto& [id, order] : impl_->orders)
        visitor({id, order.price, order.quantity, impl_->isins[order.instrument], order.session, order.bid});
    return true;
}
std::optional<FullOrderLogOrder> Plaza2FullOrderLog::inspect_staged_order_for_replay(std::int64_t id) const {
    const auto i = impl_->orders.find(id);
    if (i == impl_->orders.end())
        return std::nullopt;
    const auto& o = i->second;
    return FullOrderLogOrder{id, o.price, o.quantity, impl_->isins[o.instrument], o.session, o.bid};
}
void Plaza2FullOrderLog::inspect_staged_orders_for_replay(
    const std::function<void(const FullOrderLogOrder&)>& visitor) const {
    for (const auto& [id, o] : impl_->orders)
        visitor({id, o.price, o.quantity, impl_->isins[o.instrument], o.session, o.bid});
}
} // namespace moex::plaza2::cgate
