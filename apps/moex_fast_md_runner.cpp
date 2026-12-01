// Read-only FAST market-data runner: joins one stream's incremental and snapshot
// feeds, keeps aggregated books (or, with --orders-log, a per-order book) and
// reports feed health once a second.

#include "fast_run_report.hpp"
#include "moex/fast/fast_book.hpp"
#include "moex/fast/fast_market_stream.hpp"
#include "moex/fast/fast_order_book.hpp"
#include "moex/fast/fast_udp.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace moex::fast;

std::atomic<bool> stop_requested{false};

void on_signal(int) {
    stop_requested.store(true, std::memory_order_relaxed);
}

struct Sink : StreamSink {
    std::uint32_t depth{20};
    std::vector<AggregateBook<50>> books;
    std::uint64_t book_updates{}, trades{};

    void on_instrument(std::uint32_t, std::uint64_t) {
        books.emplace_back().set_depth(depth);
    }
    void on_book_clear(std::uint32_t slot) noexcept {
        books[slot].clear();
    }
    void on_snapshot(std::uint32_t slot, const Snapshot&, const Snapshot::MDEntries& e) noexcept {
        books[slot].apply(e);
    }
    void on_incremental(std::uint32_t slot, const Incremental&, const Incremental::MDEntries& e) noexcept {
        if (books[slot].apply(e))
            ++book_updates;
        else
            trades += e.MDEntryType.front() == '2';
    }
    void on_sequence_reset() noexcept {
        for (auto& book : books)
            book.clear();
    }
};

struct OrdersSink : OrderBookSink {
    std::uint64_t updates{};
    void on_incremental(std::uint32_t slot, const Incremental& m, const Incremental::MDEntries& e) {
        ++updates;
        OrderBookSink::on_incremental(slot, m, e);
    }
};

int usage() {
    std::fputs(
        "usage: moex_fast_md_runner --incr-a GROUP:PORT[@SOURCE] [--incr-b ...]\n"
        "                           [--snap-a GROUP:PORT[@SOURCE]] [--snap-b ...]\n"
        "                           [--interface LOCAL_IP] [--security-id ID] [--spin]\n"
        "                           [--seconds N] [--stop-epoch UNIX_SECONDS] [--orders-log | --depth N] [--verify]\n"
        "Depth is the subscribed book depth (1/5/20/50, default 20). --verify requires full A/B coverage.\n"
        "Addresses come from the feed's configuration.xml (<ip>, <port>, <src-ip>).\n",
        stderr);
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    std::vector<fast_run::Feed> endpoints;
    std::string interface;
    std::uint64_t watch_id = 0;
    fast_run::RunLimits limits;
    std::uint32_t depth = 20;
    bool verify = false;
    bool spin = false;
    bool orders_log = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        const char* value = i + 1 < argc ? argv[i + 1] : nullptr;
        if (arg == "--spin") {
            spin = true;
            continue;
        }
        if (arg == "--verify") {
            verify = true;
            continue;
        }
        if (arg == "--orders-log") {
            orders_log = true;
            continue;
        }
        if (!value)
            return usage();
        ++i;
        if (arg == "--incr-a" || arg == "--incr-b" || arg == "--snap-a" || arg == "--snap-b") {
            if (!fast_run::add_feed(endpoints, arg, value)) {
                std::fprintf(stderr, "bad endpoint: %s\n", value);
                return 2;
            }
        } else if (arg == "--interface") {
            interface = value;
        } else if (arg == "--security-id") {
            if (!fast_run::number(value, watch_id))
                return usage();
        } else if (arg == "--depth") {
            if (!fast_run::number(value, depth) || (depth != 1 && depth != 5 && depth != 20 && depth != 50))
                return usage();
        } else if (arg == "--seconds") {
            if (!fast_run::number(value, limits.seconds) || !limits.seconds)
                return usage();
        } else if (arg == "--stop-epoch") {
            if (!fast_run::number(value, limits.stop_epoch) || limits.stop_epoch <= 0)
                return usage();
        } else {
            return usage();
        }
    }
    bool have_incremental = false;
    for (const auto& endpoint : endpoints)
        have_incremental |= !endpoint.snapshot();
    if (!have_incremental)
        return usage();

    if (limits.deadline_reached()) {
        std::fputs("--stop-epoch has already passed\n", stderr);
        return 2;
    }
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    fast_run::Receipt receipt(endpoints, verify);
    if (!receipt.open(interface))
        return 1;

    // One loop for both kinds of stream; `describe` prints what is specific to the sink.
    const auto run = [&](auto& stream, auto&& describe, auto&& get_health) {
        const std::uint64_t started = fast_run::now_ns();
        std::uint64_t next_report = started + 1'000'000'000ull;
        for (;;) {
            bool ok = receipt.poll(stream, spin);
            const std::uint64_t now = fast_run::now_ns();
            stream.on_timer(now);
            fast_run::Health health = get_health();
            health.batch_complete = stream.batch_complete();
            health.waiting_for_gap = stream.waiting_for_gap();
            ok = ok && receipt.update(stream, now, health.batch_complete && !health.waiting_for_gap && health.applied);
            const char* reason = limits.stop_reason(ok, stop_requested.load(std::memory_order_relaxed), now - started);
            if (!reason && now < next_report)
                continue;
            next_report += 1'000'000'000ull;
            const StreamStats& stats = stream.stats();
            std::printf(
                "packets=%llu dup=%llu reordered=%llu gaps=%llu malformed=%llu unknown=%llu instruments=%zu "
                "unsynced=%zu snapshots=%llu snapshot_feed=%s\n",
                static_cast<unsigned long long>(stats.packets), static_cast<unsigned long long>(stats.duplicates),
                static_cast<unsigned long long>(stats.reordered), static_cast<unsigned long long>(stats.gaps),
                static_cast<unsigned long long>(stats.malformed),
                static_cast<unsigned long long>(stats.unknown_templates), stream.instruments(), stream.unsynced(),
                static_cast<unsigned long long>(stats.snapshots_applied), receipt.snapshot_status());
            std::printf("  recovery: too_old=%llu resyncs=%llu empty=%llu queued=%llu replayed=%llu dropped=%llu "
                        "instrument_gaps=%llu market_clears=%llu sequence_resets=%llu next_seq=%u\n",
                        static_cast<unsigned long long>(stats.snapshots_too_old),
                        static_cast<unsigned long long>(stats.snapshot_resyncs),
                        static_cast<unsigned long long>(stats.empty_adopted),
                        static_cast<unsigned long long>(stats.queued), static_cast<unsigned long long>(stats.replayed),
                        static_cast<unsigned long long>(stats.queue_dropped),
                        static_cast<unsigned long long>(stats.instrument_gaps),
                        static_cast<unsigned long long>(stats.market_clears),
                        static_cast<unsigned long long>(stats.sequence_resets), stream.next_sequence());
            receipt.print_datagrams();
            describe();
            std::fflush(stdout);
            if (reason) {
                health.instruments = stream.instruments();
                health.unsynced = stream.unsynced();
                health.needs_snapshot = stream.needs_snapshot();
                health.snapshot_packets = stats.snapshot_packets;
                health.malformed = stats.malformed;
                health.unknown_templates = stats.unknown_templates;
                health.unkeyed = stats.unkeyed_entries;
                health.gaps = stats.gaps;
                health.instrument_gaps = stats.instrument_gaps;
                health.dropped = stats.queue_dropped;
                return receipt.finish(health, verify, reason);
            }
        }
    };

    if (orders_log) {
        OrdersSink sink;
        OrdersLogStream<OrdersSink> stream(sink);
        return run(
            stream,
            [&] {
                const OrderBook::Stats& book = sink.book.stats();
                std::printf("  orders active=%zu added=%llu changed=%llu deleted=%llu unknown_change=%llu "
                            "unknown_delete=%llu\n",
                            sink.book.size(), static_cast<unsigned long long>(book.added),
                            static_cast<unsigned long long>(book.changed),
                            static_cast<unsigned long long>(book.deleted),
                            static_cast<unsigned long long>(book.unknown_change),
                            static_cast<unsigned long long>(book.unknown_delete));
                for (std::uint32_t slot = 0; watch_id && slot < stream.instruments(); ++slot)
                    if (stream.security_id(slot) == watch_id)
                        std::printf("  %llu %s active orders %zu\n", static_cast<unsigned long long>(watch_id),
                                    stream.synced(slot) && stream.batch_complete() ? "synced" : "STALE",
                                    sink.book.count(slot));
            },
            [&] {
                fast_run::Health health;
                health.applied = sink.updates;
                health.unknown_changes = sink.book.stats().unknown_change;
                health.unknown_deletes = sink.book.stats().unknown_delete;
                return health;
            });
    }
    Sink sink;
    sink.depth = depth;
    MarketStream<Sink> stream(sink);
    return run(
        stream,
        [&] {
            std::printf("  book_updates=%llu trades=%llu\n", static_cast<unsigned long long>(sink.book_updates),
                        static_cast<unsigned long long>(sink.trades));
            for (std::uint32_t slot = 0; watch_id && slot < stream.instruments(); ++slot) {
                if (stream.security_id(slot) != watch_id)
                    continue;
                const auto* bid = sink.books[slot].bids().best();
                const auto* ask = sink.books[slot].asks().best();
                std::printf("  %llu %s bid %.5f x %lld | ask %.5f x %lld\n", static_cast<unsigned long long>(watch_id),
                            stream.synced(slot) && stream.batch_complete() ? "synced" : "STALE",
                            bid ? bid->price.to_double() : 0.0, bid ? static_cast<long long>(bid->size) : 0,
                            ask ? ask->price.to_double() : 0.0, ask ? static_cast<long long>(ask->size) : 0);
            }
        },
        [&] {
            fast_run::Health health;
            health.applied = sink.book_updates + sink.trades;
            return health;
        });
}
