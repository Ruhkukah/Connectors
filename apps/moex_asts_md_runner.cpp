// Read-only ASTS FAST market-data runner for the securities and FX markets: joins
// one order (OLR/OLS) or trade (TLR/TLS) stream pair, keeps an order-by-order
// book and reports feed health once a second.

#include "fast_run_report.hpp"
#include "moex/fast/asts/asts_order_book.hpp"
#include "moex/fast/asts/asts_replay_client.hpp"
#include "moex/fast/asts/asts_stream.hpp"
#include "moex/fast/fast_udp.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace moex::fast;
using namespace moex::fast::asts;

std::atomic<bool> stop_requested{false};

void on_signal(int) {
    stop_requested.store(true, std::memory_order_relaxed);
}

struct Options {
    std::vector<fast_run::Feed> endpoints;
    std::string interface, symbol, board;
    UdpEndpoint replay; // the channel's TCP replay address; empty group disables replay
    std::string channel;
    long replay_budget{20}; // requests this run may make; the gate caps connections per day
    fast_run::RunLimits limits;
    long depth{5}; // price levels printed per side for the watched instrument
    bool spin{}, verify{};
};

template <class Incremental, class Snapshot, bool Orders> struct Sink : StreamSink<Incremental, Snapshot> {
    OrderBook book;
    std::uint64_t updates{}, trades{}, rejected{}, unknown_changes{}, unknown_deletes{};
    struct Loss {
        std::uint32_t first, last;
        std::uint64_t generation;
    };
    std::optional<Loss> loss;

    void on_loss(std::uint32_t first, std::uint32_t last, std::uint64_t generation) {
        loss = Loss{first, last, generation}; // Each new loss supersedes the pending request.
    }

    void on_clear(std::uint32_t slot) {
        if constexpr (Orders)
            book.clear(slot);
    }
    void on_snapshot(std::uint32_t slot, const Snapshot&, const typename Snapshot::GroupMDEntries& e) {
        if constexpr (Orders)
            rejected += !book.apply_snapshot(slot, e);
    }
    void on_incremental(std::uint32_t slot, const Incremental&, const typename Incremental::GroupMDEntries& e) {
        if constexpr (Orders) {
            ++updates;
            if (!book.apply(slot, e)) {
                ++rejected;
                if (e.MDEntryID.present && e.MDEntryID.value.size() <= Order::kMaxId) {
                    unknown_changes += e.MDUpdateAction.value_or(0) == 1;
                    unknown_deletes += e.MDUpdateAction.value_or(0) == 2;
                }
            }
        } else {
            trades += e.MDEntryType.front() == 'z';
        }
    }
};

template <class Incremental, class Snapshot, bool Orders> int run(const Options& options) {
    if (options.limits.deadline_reached()) {
        std::fputs("--stop-epoch has already passed\n", stderr);
        return 2;
    }
    fast_run::Receipt receipt(options.endpoints, options.verify);
    if (!receipt.open(options.interface))
        return 1;
    Sink<Incremental, Snapshot, Orders> sink;
    StreamConfig stream_config;
    stream_config.tcp_replay = !options.replay.group.empty();
    Stream<Incremental, Snapshot, Sink<Incremental, Snapshot, Orders>> stream(sink, stream_config);
    ReplayConfig replay_config;
    replay_config.host = options.replay.group;
    replay_config.port = options.replay.port;
    ReplayClient replay(replay_config);
    long replay_budget = options.replay_budget;
    std::uint64_t replays_done = 0, replays_failed = 0;
    const std::uint64_t started = fast_run::now_ns();
    std::uint64_t next_report = started + 1'000'000'000ull, active_generation = 0;
    bool ladder_seen = false;
    for (;;) {
        bool ok = receipt.poll(stream, options.spin);
        const std::uint64_t now = fast_run::now_ns();
        stream.on_timer(now);
        // One replay request at a time; a range that cannot be fetched is left to the snapshots.
        if (replay.busy()) {
            const auto state = replay.poll(now, [&](std::uint32_t, const std::uint8_t* data, std::size_t size) {
                stream.on_recovered(active_generation, data, size);
            });
            if (state == ReplayClient::State::Done || state == ReplayClient::State::Failed) {
                const bool ok = state == ReplayClient::State::Done;
                ++(ok ? replays_done : replays_failed);
                std::printf("replay %u..%u: %s%s\n", replay.first_seq(), replay.last_seq(),
                            ok ? "recovered" : "failed: ", ok ? "" : replay.error().c_str());
                stream.replay_finished(active_generation, replay.first_seq(), replay.last_seq(), ok);
            }
        } else if (sink.loss && sink.loss->generation == stream.replay_generation() && stream.recovery_pending()) {
            const auto [first, last, generation] = *sink.loss;
            sink.loss.reset();
            active_generation = generation;
            if (replay_budget > 0 && replay.start(options.channel, first, last, now)) {
                --replay_budget;
            } else {
                ++replays_failed;
                std::printf("replay %u..%u: not requested: %s\n", first, last,
                            replay_budget > 0 ? replay.error().c_str() : "request budget for this run is spent");
                stream.replay_finished(generation, first, last, false);
            }
        }
        ok = ok && receipt.update(stream, now,
                                  (sink.updates || sink.trades) && !stream.recovery_pending() &&
                                      !stream.arbiter().waiting_for_gap());
        const char* reason =
            options.limits.stop_reason(ok, stop_requested.load(std::memory_order_relaxed), now - started);
        if (!reason && now < next_report)
            continue;
        next_report += 1'000'000'000ull;
        const StreamStats& stats = stream.stats();
        std::printf("packets=%llu dup=%llu losses=%llu malformed=%llu instruments=%zu unsynced=%zu rebuilt=%llu "
                    "confirmed=%llu orders=%zu updates=%llu trades=%llu rejected=%llu replays=%llu/%llu "
                    "snapshot_feed=%s\n",
                    static_cast<unsigned long long>(stats.packets),
                    static_cast<unsigned long long>(stream.arbiter().duplicates),
                    static_cast<unsigned long long>(stats.losses), static_cast<unsigned long long>(stats.malformed),
                    stream.instruments(), stream.unsynced(), static_cast<unsigned long long>(stats.snapshots_applied),
                    static_cast<unsigned long long>(stats.confirmed_by_snapshot + stats.confirmed_by_replay),
                    sink.book.orders(), static_cast<unsigned long long>(sink.updates),
                    static_cast<unsigned long long>(sink.trades), static_cast<unsigned long long>(sink.rejected),
                    static_cast<unsigned long long>(replays_done),
                    static_cast<unsigned long long>(replays_done + replays_failed), receipt.snapshot_status());
        std::printf("  unknown=%" PRIu64 " instrument_gaps=%" PRIu64 " dropped=%" PRIu64 " unknown_change=%" PRIu64
                    " unknown_delete=%" PRIu64 "\n",
                    stats.unknown_templates, stats.instrument_gaps, stats.queue_dropped, sink.unknown_changes,
                    sink.unknown_deletes);
        receipt.print_datagrams();
        const std::uint32_t slot = options.symbol.empty() ? UINT32_MAX : stream.find(options.symbol, options.board);
        if (Orders && slot != UINT32_MAX) {
            // The top of the price-level book the connector derives from the order log.
            Level bids[OrderBook::kDefaultDepth], offers[OrderBook::kDefaultDepth];
            const std::size_t depth = static_cast<std::size_t>(options.depth);
            const std::size_t bid_count = sink.book.top(slot, '0', bids, depth);
            const std::size_t offer_count = sink.book.top(slot, '1', offers, depth);
            std::printf("  %s/%s %s orders=%zu levels=%zu/%zu best bid %.9f x %.6f | best offer %.9f x %.6f\n",
                        options.symbol.c_str(), options.board.c_str(), stream.synced(slot) ? "synced" : "STALE",
                        sink.book.orders(slot), sink.book.levels(slot, '0'), sink.book.levels(slot, '1'),
                        bid_count ? bids[0].price_value() : 0.0, bid_count ? bids[0].size_value() : 0.0,
                        offer_count ? offers[0].price_value() : 0.0, offer_count ? offers[0].size_value() : 0.0);
            auto excluded = sink.book.excluded(slot);
            std::printf("    outside_levels dormant=%zu market=%zu precision=%zu\n", std::size_t(excluded.dormant),
                        std::size_t(excluded.market), std::size_t(excluded.precision));
            ladder_seen |= stream.synced(slot) && (bid_count || offer_count);
            for (std::size_t row = 1; row < bid_count || row < offer_count; ++row) {
                if (row < bid_count)
                    std::printf("    %2zu %14.9f x %-12.6f", row + 1, bids[row].price_value(), bids[row].size_value());
                else
                    std::printf("    %2zu %14s   %-10s", row + 1, "-", "");
                if (row < offer_count)
                    std::printf(" | %14.9f x %.6f\n", offers[row].price_value(), offers[row].size_value());
                else
                    std::printf(" | %14s\n", "-");
            }
        }
        std::fflush(stdout);
        if (reason) {
            fast_run::Health health;
            health.instruments = stream.instruments();
            health.unsynced = stream.unsynced();
            health.applied = sink.updates + sink.trades;
            health.malformed = stats.malformed;
            health.unknown_templates = stats.unknown_templates;
            health.unkeyed = stats.unkeyed_entries;
            health.gaps = stats.losses;
            health.instrument_gaps = stats.instrument_gaps;
            health.dropped = stats.queue_dropped;
            health.rejected = sink.rejected;
            health.unknown_changes = sink.unknown_changes;
            health.unknown_deletes = sink.unknown_deletes;
            const auto excluded = sink.book.excluded();
            health.dormant = excluded.dormant;
            health.market = excluded.market;
            health.precision = excluded.precision;
            health.snapshot_packets = stats.snapshot_packets;
            health.waiting_for_gap = stream.arbiter().waiting_for_gap();
            health.needs_snapshot = stream.needs_snapshot() || stream.recovery_pending();
            health.ladder_required = Orders && !options.symbol.empty();
            health.ladder_printed = ladder_seen;
            health.watched_synced = slot != UINT32_MAX && stream.synced(slot);
            return receipt.finish(health, options.verify, reason);
        }
    }
}

int usage() {
    std::fputs(
        "usage: moex_asts_md_runner --market curr|fond --kind orders|trades\n"
        "                           --incr-a GROUP:PORT[@SOURCE] [--incr-b ...]\n"
        "                           [--snap-a GROUP:PORT[@SOURCE]] [--snap-b ...]\n"
        "                           [--interface LOCAL_IP] [--symbol SYMBOL --board BOARD [--depth N]] [--seconds N] "
        "[--stop-epoch UNIX_SECONDS] [--spin] [--verify]\n"
        "                           [--replay HOST:PORT [--replay-budget N]]\n"
        "--depth sets how many price levels per side are printed for the watched instrument (1..20, default 5).\n"
        "Addresses come from the ASTS configuration file: OLR/OLS for orders, TLR/TLS for trades.\n"
        "--replay enables TCP replay of lost packets from the channel's H connection (off by default);\n"
        "the gate limits requests per day, so each run makes at most --replay-budget of them (default 20).\n",
        stderr);
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    Options options;
    std::string market, kind;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--verify") {
            options.verify = true;
            continue;
        }
        if (arg == "--spin") {
            options.spin = true;
            continue;
        }
        if (i + 1 >= argc)
            return usage();
        const char* value = argv[++i];
        if (arg == "--incr-a" || arg == "--incr-b" || arg == "--snap-a" || arg == "--snap-b") {
            if (!fast_run::add_feed(options.endpoints, arg, value)) {
                std::fprintf(stderr, "bad endpoint: %s\n", value);
                return 2;
            }
        } else if (arg == "--replay") {
            if (!parse_endpoint(value, options.replay)) {
                std::fprintf(stderr, "bad replay address: %s\n", value);
                return 2;
            }
        } else if (arg == "--replay-budget") {
            if (!fast_run::number(value, options.replay_budget) || options.replay_budget < 0)
                return usage();
        } else if (arg == "--market") {
            market = value;
        } else if (arg == "--kind") {
            kind = value;
        } else if (arg == "--interface") {
            options.interface = value;
        } else if (arg == "--symbol") {
            options.symbol = value;
        } else if (arg == "--board") {
            options.board = value;
        } else if (arg == "--depth") {
            if (!fast_run::number(value, options.depth) || options.depth < 1 ||
                options.depth > static_cast<long>(OrderBook::kDefaultDepth)) {
                std::fprintf(stderr, "--depth must be 1..%zu\n", OrderBook::kDefaultDepth);
                return 2;
            }
        } else if (arg == "--seconds") {
            if (!fast_run::number(value, options.limits.seconds) || !options.limits.seconds)
                return usage();
        } else if (arg == "--stop-epoch") {
            if (!fast_run::number(value, options.limits.stop_epoch) || options.limits.stop_epoch <= 0)
                return usage();
        } else {
            return usage();
        }
    }
    bool have_incremental = false;
    for (const auto& endpoint : options.endpoints)
        have_incremental |= !endpoint.snapshot();
    if (!have_incremental || options.symbol.empty() != options.board.empty() ||
        (kind == "trades" && !options.symbol.empty()))
        return usage();
    options.channel = kind == "trades" ? "TLR" : "OLR";
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    if (market == "curr" && kind == "orders")
        return run<X_OLR_CURR, W_OLS_CURR, true>(options);
    if (market == "curr" && kind == "trades")
        return run<X_TLR_CURR, W_TLS_CURR, false>(options);
    if (market == "fond" && kind == "orders")
        return run<X_OLR_FOND, W_OLS_FOND, true>(options);
    if (market == "fond" && kind == "trades")
        return run<X_TLR_FOND, W_TLS_FOND, false>(options);
    return usage();
}
