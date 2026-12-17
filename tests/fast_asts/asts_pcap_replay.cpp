// Offline check of the ASTS connector against a packet capture. Not a CTest: run it by hand.
//
//   asts_pcap_replay <capture.pcap>
//       survey: per destination group, packet counts, sequence range, template ids, undecodable packets
//   asts_pcap_replay <capture.pcap> --market curr|fond --kind orders|trades --incr G:P --snap G:P
//                    [--join-after SECONDS] [--drop-every N] [--replay-dropped PACKETS]
//       replay one stream pair and audit the result against the capture's own snapshots.
//       --join-after withholds the first seconds of incrementals (a late join);
//       --drop-every discards every Nth incremental packet (forced loss);
//       --replay-dropped hands each lost range back, as a TCP replay would, that many
//       incremental packets after the loss was noticed.

#include "asts_level_check.hpp"
#include "moex/fast/asts/asts_order_book.hpp"
#include "moex/fast/asts/asts_stream.hpp"
#include "moex/fast/fast_udp.hpp"
#include "pcap_reader.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <tuple>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

using namespace moex::fast;
using namespace moex::fast::asts;

namespace {

int survey(const pcap::File& file) {
    struct Group {
        std::uint64_t packets{}, bad{}, leftover{}, backwards{}, jumps{};
        std::uint32_t first{}, last{};
        std::map<std::uint32_t, std::uint64_t> templates;
    };
    std::map<std::pair<std::uint32_t, std::uint16_t>, Group> groups;
    const auto ignore = [](const auto&, const auto&) {};
    if (!file.for_each([&](const pcap::Datagram& d) {
            Group& group = groups[{d.destination, d.port}];
            if (d.size <= kPreambleSize) {
                ++group.bad;
                return;
            }
            const std::uint32_t seq = read_preamble(d.data);
            Reader r{d.data + kPreambleSize, d.data + d.size};
            std::uint64_t pmap;
            const std::uint32_t id = read_header(r, pmap);
            bool ok = false;
#define ASTS_PLAIN(Type)                                                                                               \
    case Type::kTemplateId: {                                                                                          \
        Type m;                                                                                                        \
        ok = decode(r, pmap, m) && m.MsgSeqNum == seq;                                                                 \
        break;                                                                                                         \
    }
#define ASTS_GROUPS(Type)                                                                                              \
    case Type::kTemplateId: {                                                                                          \
        Type m;                                                                                                        \
        ok = decode(r, pmap, m, ignore) && m.MsgSeqNum == seq;                                                         \
        break;                                                                                                         \
    }
            switch (id) {
                ASTS_PLAIN(Logon)
                ASTS_PLAIN(Logout)
                ASTS_PLAIN(Heartbeat)
                ASTS_PLAIN(SecurityStatus)
                ASTS_PLAIN(TradingSessionStatus)
                ASTS_GROUPS(SecurityDefinition)
                ASTS_GROUPS(W_Generic)
                ASTS_GROUPS(X_Generic)
                ASTS_GROUPS(W_OLS_FOND)
                ASTS_GROUPS(W_OLS_CURR)
                ASTS_GROUPS(W_TLS_FOND)
                ASTS_GROUPS(W_TLS_CURR)
                ASTS_GROUPS(X_MSR_FOND)
                ASTS_GROUPS(X_MSR_CURR)
                ASTS_GROUPS(X_OLR_FOND)
                ASTS_GROUPS(X_OLR_CURR)
                ASTS_GROUPS(X_TLR_FOND)
                ASTS_GROUPS(X_TLR_CURR)
            default:
                break;
            }
            // A correct decode consumes the packet exactly and reproduces the preamble's sequence number.
            if (!ok)
                ++group.bad;
            else if (r.p != r.end)
                ++group.leftover;
            if (group.packets == 0)
                group.first = seq;
            else if (seq < group.last)
                ++group.backwards;
            else if (seq > group.last + 1)
                ++group.jumps;
            group.last = seq;
            ++group.packets;
            ++group.templates[id];
        }))
        return 1;
    for (const auto& [key, group] : groups) {
        std::printf("%-22s packets=%-8" PRIu64 " seq=%u..%u backwards=%" PRIu64 " jumps=%" PRIu64
                    " undecodable=%" PRIu64 " leftover=%" PRIu64 " templates:",
                    pcap::address(key.first, key.second).c_str(), group.packets, group.first, group.last,
                    group.backwards, group.jumps, group.bad, group.leftover);
        for (const auto& [id, count] : group.templates)
            std::printf(" %s=%" PRIu64, std::string(template_name(id)).c_str(), count);
        std::printf("\n");
    }
    if (groups.empty()) {
        std::puts("survey=PARTIAL (no UDP datagrams)");
        return 3;
    }
    const bool clean = std::all_of(groups.begin(), groups.end(), [](const auto& pair) {
        const auto& g = pair.second;
        return g.packets != 0 && g.bad == 0 && g.leftover == 0;
    });
    std::printf("survey=%s\n", clean ? "PASS" : "FAIL");
    return clean ? 0 : 1;
}

struct Options {
    std::unordered_map<std::uint64_t, int> roles; // (ip << 16 | port) -> 1 incremental, 2 snapshot
    double join_after{};
    std::uint64_t drop_every{};
    std::uint64_t replay_after{}; // 0: no replay
};

// Copy the exchange fields while the source packet still owns their bytes. Decimal
// representations with the same mathematical value compare equal in the audit.
template <class T> std::optional<T> field(const Opt<T>& x) {
    return x.present ? std::optional<T>(x.value) : std::nullopt;
}
std::optional<std::string> field(const Opt<Ascii>& x) {
    return x.present ? std::optional<std::string>(x.value.str()) : std::nullopt;
}
Decimal normalized(Decimal d) {
    if (d.mantissa == 0)
        return Decimal{};
    while (d.mantissa % 10 == 0) {
        d.mantissa /= 10;
        ++d.exponent;
    }
    return d;
}
std::optional<Decimal> field(const Opt<Decimal>& x) {
    return x.present ? std::optional<Decimal>(normalized(x.value)) : std::nullopt;
}
template <class E> std::optional<Decimal> amount(const E& e) {
    if constexpr (requires { e.TotalVolume; })
        return field(e.TotalVolume);
    return std::nullopt;
}
template <class E> auto trade_fields(const E& e) {
    return std::make_tuple(field(e.MDEntryPx), field(e.MDEntrySize), field(e.OrderSide), field(e.TradeValue),
                           field(e.MDEntryDate), field(e.MDEntryTime), field(e.OrigTime), field(e.RefOrderID),
                           field(e.SettlDate), field(e.SettleType), field(e.Price), field(e.PriceType),
                           field(e.RepoToPx), field(e.BuyBackPx), field(e.BuyBackDate), field(e.TradingSession),
                           field(e.SecurityStatistics), field(e.TradingSessionSubID));
}
using TradeFields = decltype(trade_fields(X_TLR_CURR::GroupMDEntries{}));
struct ExpectedOrder {
    std::string id;
    char side, status;
    Decimal price, size;
    std::optional<Decimal> total_volume;
};
struct ExpectedTrade {
    std::string id;
    TradeFields fields;
};
struct ReplayRange {
    std::uint32_t first, last;
    std::uint64_t generation;
};
template <class Incremental, class Snapshot, bool Orders> struct ReplaySink : StreamSink<Incremental, Snapshot> {
    using IncrementalEntry = typename Incremental::GroupMDEntries;
    using SnapshotEntry = typename Snapshot::GroupMDEntries;

    OrderBook book;
    std::vector<std::map<std::string, TradeFields>> trades;
    std::vector<std::uint32_t> since_sync; // incrementals applied since the instrument was last rebuilt
    std::uint64_t incrementals{}, snapshot_entries{}, clears{}, all_stale{}, rejected{}, session_status{};
    std::map<std::string, std::uint64_t> kinds;
    std::vector<ReplayRange> losses;

    void on_loss(std::uint32_t first, std::uint32_t last, std::uint64_t generation) {
        losses.push_back({first, last, generation});
    }

    template <class E> void record_trade(std::uint32_t slot, const E& e) {
        if (e.MDEntryType.front() == 'J') {
            trades[slot].clear();
            return;
        }
        if (e.MDEntryType.front() != 'z' || !e.MDEntryID.present || e.MDEntryID.value.empty()) {
            ++rejected;
            return;
        }
        rejected += !trades[slot].emplace(e.MDEntryID.value.str(), trade_fields(e)).second;
    }

    void on_instrument(std::uint32_t, std::string_view, std::string_view) {
        if constexpr (!Orders)
            trades.emplace_back();
        since_sync.push_back(0);
    }
    void on_clear(std::uint32_t slot) {
        if constexpr (Orders)
            book.clear(slot);
        else
            trades[slot].clear();
        since_sync[slot] = 0;
        ++clears;
    }
    void on_snapshot(std::uint32_t slot, const Snapshot&, const SnapshotEntry& e) {
        ++snapshot_entries;
        if constexpr (Orders)
            rejected += !book.apply_snapshot(slot, e);
        else
            record_trade(slot, e);
    }
    void on_incremental(std::uint32_t slot, const Incremental&, const IncrementalEntry& e) {
        ++incrementals;
        ++since_sync[slot];
        if constexpr (Orders) {
            ++kinds[std::string(1, e.MDEntryType.value.front()) + (e.MDUpdateAction.value_or(0) == 0 ? " add"
                                                                   : e.MDUpdateAction.value == 1     ? " change"
                                                                                                     : " delete")];
            rejected += !book.apply(slot, e);
        } else {
            ++kinds[std::string(1, e.MDEntryType.front())];
            record_trade(slot, e);
        }
    }
    void on_all_stale() {
        ++all_stale;
    }
    void on_session_status(const TradingSessionStatus&) {
        ++session_status;
    }
};

template <class Incremental, class Snapshot, bool Orders> int replay(const pcap::File& file, const Options& options) {
    using Sink = ReplaySink<Incremental, Snapshot, Orders>;
    Sink sink;
    StreamConfig config;
    config.tcp_replay = options.replay_after != 0;
    Stream<Incremental, Snapshot, Sink> stream(sink, config);
    // Stand-in for the gate's replay service: the packets this run withheld, by sequence number.
    std::unordered_map<std::uint32_t, pcap::Datagram> withheld_packets;
    struct Request {
        std::uint32_t first, last;
        std::uint64_t due, generation;
    };
    std::vector<Request> requests;
    std::size_t losses_seen = 0;
    std::uint64_t ranges_recovered = 0, ranges_failed = 0;
    std::uint64_t incremental = 0, withheld = 0, dropped = 0, snapshot = 0, first_ns = 0, last_ns = 0, synced_ns = 0;
    std::size_t max_unsynced = 0;

    // Independent audit. A snapshot states an instrument as of its RptSeq; when our
    // instrument is in sync at exactly that RptSeq the two must hold the same thing.
    std::uint64_t audited = 0, audited_independent = 0, audit_mismatch = 0, audited_items = 0;
    std::uint64_t level_mismatch = 0; // instruments whose maintained levels differ from a from-scratch aggregation
    using Expected = std::conditional_t<Orders, ExpectedOrder, ExpectedTrade>;
    std::vector<Expected> expected;
    std::uint64_t nonempty = 0, independent_nonempty = 0, audit_bad = 0, auction_amount_checks = 0;
    std::uint32_t expected_seq = 0;
    std::int32_t expected_rpt = 0;
    std::string expected_key;
    bool expected_open = false, printed = false;
    const auto audit = [&](const pcap::Datagram& d) {
        Reader r{d.data + kPreambleSize, d.data + d.size};
        std::uint64_t pmap;
        const std::uint32_t seq = read_preamble(d.data);
        if (expected_open && seq != expected_seq + 1)
            expected_open = false;
        expected_seq = seq;
        const auto id = read_header(r, pmap);
        if (!r.ok) {
            ++audit_bad;
            expected_open = false;
            return;
        }
        if (id != Snapshot::kTemplateId)
            return;
        Snapshot message;
        std::vector<Expected> entries;
        if (!decode(r, pmap, message,
                    [&](const auto&, const auto& e) {
                        if constexpr (Orders) {
                            if (e.MDEntryType.value.front() != 'J')
                                entries.push_back({e.MDEntryID.value.str(), e.MDEntryType.value.front(),
                                                   e.OrderStatus.value.front(), e.MDEntryPx.value, e.MDEntrySize.value,
                                                   amount(e)});
                        } else if (e.MDEntryType.front() != 'J') {
                            if (e.MDEntryType.front() != 'z' || !e.MDEntryID.present || e.MDEntryID.value.empty())
                                ++audit_bad;
                            entries.push_back({e.MDEntryID.value.str(), trade_fields(e)});
                        }
                    }) ||
            r.p != r.end || message.MsgSeqNum != seq) {
            ++audit_bad;
            expected_open = false;
            return;
        }
        const std::string symbol = message.Symbol.str();
        const std::string board =
            message.TradingSessionID.present ? message.TradingSessionID.value.str() : std::string();
        const std::string key = symbol + "|" + board;
        if (message.RouteFirst.value_or(1) != 0) {
            expected.clear();
            expected_key = key;
            expected_rpt = message.RptSeq;
            expected_open = true;
        } else if (!expected_open || expected_key != key || expected_rpt != message.RptSeq) {
            expected_open = false;
            return;
        }
        expected.insert(expected.end(), entries.begin(), entries.end());
        if (message.LastFragment.value_or(1) == 0)
            return;
        expected_open = false;
        const std::uint32_t slot = stream.find(symbol, board);
        if (slot == UINT32_MAX || !stream.synced(slot) ||
            stream.rpt_seq(slot) != static_cast<std::uint32_t>(message.RptSeq))
            return;
        std::sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
        const bool unique = std::adjacent_find(expected.begin(), expected.end(), [](const auto& a, const auto& b) {
                                return a.id == b.id;
                            }) == expected.end();
        bool same = unique;
        if constexpr (Orders) {
            same = same && sink.book.orders(slot) == expected.size();
            for (std::size_t i = 0; same && i < expected.size(); ++i) {
                auction_amount_checks += expected[i].total_volume.has_value();
                const Order* order = sink.book.find(slot, expected[i].id);
                same = order && order->side == expected[i].side &&
                       normalized(order->price) == normalized(expected[i].price) &&
                       normalized(order->size) == normalized(expected[i].size) && order->status == expected[i].status &&
                       field(order->total_volume) == expected[i].total_volume;
            }
        } else {
            const auto& trades = sink.trades[slot];
            same = same && trades.size() == expected.size();
            auto actual = trades.begin();
            for (const auto& trade : expected) {
                if (!same)
                    break;
                same = actual->first == trade.id && actual->second == trade.fields;
                ++actual;
            }
        }
        nonempty += !expected.empty();
        independent_nonempty += !expected.empty() && sink.since_sync[slot] > 0;
        // The price levels are checked at the same moments, against the orders they are derived from.
        if constexpr (Orders)
            level_mismatch += !asts_test::levels_match(sink.book, slot);
        ++audited;
        audited_independent += sink.since_sync[slot] > 0;
        audited_items += expected.size();
        audit_mismatch += !same;
        if (!same && !printed) {
            printed = true;
            std::printf("first audit mismatch: %s RptSeq %d: snapshot holds %zu, we hold %zu\n", key.c_str(),
                        message.RptSeq, expected.size(), Orders ? sink.book.orders(slot) : sink.trades[slot].size());
        }
    };

    if (!file.for_each([&](const pcap::Datagram& d) {
            const auto role = options.roles.find(std::uint64_t{d.destination} << 16 | d.port);
            if (role == options.roles.end())
                return;
            if (d.size <= kPreambleSize) {
                ++audit_bad;
                return;
            }
            if (!first_ns)
                first_ns = d.time_ns;
            last_ns = d.time_ns;
            if (role->second == 1) {
                if (double(d.time_ns - first_ns) / 1e9 < options.join_after) {
                    ++withheld;
                    return;
                }
                if (options.drop_every && ++incremental % options.drop_every == 0) {
                    ++dropped;
                    withheld_packets[read_preamble(d.data)] = d;
                    return;
                }
                incremental += options.drop_every == 0;
                stream.on_incremental(d.data, d.size, d.time_ns);
                for (; losses_seen < sink.losses.size(); ++losses_seen)
                    requests.push_back({sink.losses[losses_seen].first, sink.losses[losses_seen].last,
                                        incremental + options.replay_after, sink.losses[losses_seen].generation});
                for (std::size_t i = 0; i < requests.size();) {
                    if (requests[i].due > incremental) {
                        ++i;
                        continue;
                    }
                    // The capture itself has holes; only what this run withheld can be "replayed".
                    bool ok = true;
                    for (std::uint64_t seq = requests[i].first; ok && seq <= requests[i].last; ++seq)
                        ok = withheld_packets.count(static_cast<std::uint32_t>(seq)) != 0;
                    for (std::uint64_t seq = requests[i].first; ok && seq <= requests[i].last; ++seq) {
                        const auto& packet = withheld_packets.at(static_cast<std::uint32_t>(seq));
                        stream.on_recovered(requests[i].generation, packet.data + kPreambleSize,
                                            packet.size - kPreambleSize);
                    }
                    stream.replay_finished(requests[i].generation, requests[i].first, requests[i].last, ok);
                    ++(ok ? ranges_recovered : ranges_failed);
                    requests.erase(requests.begin() + static_cast<std::ptrdiff_t>(i));
                }
            } else {
                ++snapshot;
                audit(d);
                stream.on_snapshot(d.data, d.size);
            }
            stream.on_timer(d.time_ns);
            max_unsynced = std::max(max_unsynced, stream.unsynced());
            if (stream.needs_snapshot())
                synced_ns = 0;
            else if (!synced_ns && stream.instruments())
                synced_ns = d.time_ns;
        }))
        return 1;

    const StreamStats& s = stream.stats();
    std::printf("capture span %.1f s; incremental packets fed %" PRIu64 " (withheld %" PRIu64 ", dropped %" PRIu64
                "), snapshot packets %" PRIu64 "\n",
                double(last_ns - first_ns) / 1e9, incremental, withheld, dropped, snapshot);
    std::printf("stream: packets=%" PRIu64 " malformed=%" PRIu64 " unknown_templates=%" PRIu64 " unkeyed=%" PRIu64
                " losses=%" PRIu64 " restarts=%" PRIu64 " instrument_gaps=%" PRIu64 " duplicates=%" PRIu64 "\n",
                s.packets, s.malformed, s.unknown_templates, s.unkeyed_entries, s.losses, s.restarts, s.instrument_gaps,
                stream.arbiter().duplicates);
    std::printf("recovery: queued=%" PRIu64 " replayed=%" PRIu64 " passes=%" PRIu64 " queue_dropped=%" PRIu64
                " resumed_without_snapshot=%" PRIu64 " confirmed_by_snapshot=%" PRIu64 "\n",
                s.queued, s.replayed, s.replay_passes, s.queue_dropped, s.resumed_without_snapshot,
                s.confirmed_by_snapshot);
    std::printf("tcp replay: ranges recovered=%" PRIu64 " failed=%" PRIu64 " packets=%" PRIu64
                " instruments confirmed=%" PRIu64 "\n",
                ranges_recovered, ranges_failed, s.recovered_packets, s.confirmed_by_replay);
    std::printf("snapshots: packets=%" PRIu64 " cycles=%" PRIu64 " resyncs=%" PRIu64 " applied=%" PRIu64
                " too_old=%" PRIu64 "\n",
                s.snapshot_packets, s.snapshot_cycles, s.snapshot_resyncs, s.snapshots_applied, s.snapshots_too_old);
    std::printf("instruments=%zu unsynced_at_end=%zu max_unsynced=%zu needs_snapshot_at_end=%d", stream.instruments(),
                stream.unsynced(), max_unsynced, stream.needs_snapshot());
    if (synced_ns)
        std::printf(" in_sync_since=%.2fs", double(synced_ns - first_ns) / 1e9);
    std::printf("\nsink: incrementals=%" PRIu64 " snapshot_entries=%" PRIu64 " clears=%" PRIu64 " all_stale=%" PRIu64
                " rejected=%" PRIu64 " live_orders=%zu\n",
                sink.incrementals, sink.snapshot_entries, sink.clears, sink.all_stale, sink.rejected,
                sink.book.orders());
    std::printf("audit against exchange snapshots: instruments compared=%" PRIu64 " (built from incrementals: %" PRIu64
                "), items compared=%" PRIu64 ", mismatches=%" PRIu64 "\nentries:",
                audited, audited_independent, audited_items, audit_mismatch);
    for (const auto& [kind, count] : sink.kinds)
        std::printf(" '%s'=%" PRIu64, kind.c_str(), count);
    std::printf("\n");
    if constexpr (Orders) {
        // Every instrument at the end of the replay, to full depth.
        const std::uint64_t during = level_mismatch;
        asts_test::LevelTotals totals;
        std::size_t with_levels = 0, deeper_than_default = 0;
        for (std::uint32_t slot = 0; slot < stream.instruments(); ++slot) {
            const std::size_t before = totals.levels;
            level_mismatch += !asts_test::levels_match(sink.book, slot, OrderBook::kDefaultDepth, &totals);
            with_levels += totals.levels > before;
            deeper_than_default += sink.book.levels(slot, '0') > OrderBook::kDefaultDepth ||
                                   sink.book.levels(slot, '1') > OrderBook::kDefaultDepth;
        }
        const auto excluded = sink.book.excluded();
        std::printf(
            "orders outside levels: dormant=%zu auction_market=%zu precision=%zu; auction amounts compared=%" PRIu64
            "\n",
            excluded.dormant, excluded.market, excluded.precision, auction_amount_checks);
        std::printf("price levels against brute-force aggregation: instruments at end=%zu (with orders in levels: %zu, "
                    "deeper than %zu on a side: %zu), levels=%zu, deepest side=%zu, checks during replay=%" PRIu64
                    ", mismatches=%" PRIu64 " (during replay: %" PRIu64 "), orders in no level for precision=%zu\n",
                    stream.instruments(), with_levels, OrderBook::kDefaultDepth, deeper_than_default, totals.levels,
                    totals.deepest, audited, level_mismatch, during, sink.book.unlevelled());
    }
    const bool evidence = incremental && snapshot && independent_nonempty && stream.instruments();
    const bool clean = s.malformed == 0 && s.unknown_templates == 0 && s.unkeyed_entries == 0 && audit_bad == 0 &&
                       sink.rejected == 0 && audit_mismatch == 0 && level_mismatch == 0;
    const bool synced = stream.instruments() != 0 && stream.unsynced() == 0 && !stream.needs_snapshot();
    std::printf("nonempty snapshot comparisons=%" PRIu64 " after incremental updates=%" PRIu64
                " invalid audit messages=%" PRIu64 " final_sync=%d audit=%s\n",
                nonempty, independent_nonempty, audit_bad, synced,
                !clean               ? "FAIL"
                : evidence && synced ? "PASS"
                                     : "PARTIAL");
    return !clean ? 1 : evidence && synced ? 0 : 3;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fputs("usage: asts_pcap_replay <capture.pcap> [--market curr|fond --kind orders|trades --incr G:P "
                   "--snap G:P [--join-after SECONDS] [--drop-every N]]\n",
                   stderr);
        return 2;
    }
    if (argc % 2 != 0) {
        std::fputs("every option needs a value\n", stderr);
        return 2;
    }
    Options options;
    std::string market = "curr", kind = "orders";
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string_view flag = argv[i];
        if (flag == "--market") {
            market = argv[i + 1];
        } else if (flag == "--kind") {
            kind = argv[i + 1];
        } else if (flag == "--join-after") {
            char* end = nullptr;
            errno = 0;
            options.join_after = std::strtod(argv[i + 1], &end);
            if (end == argv[i + 1] || *end != '\0' || errno || !std::isfinite(options.join_after) ||
                options.join_after < 0)
                return 2;
        } else if (flag == "--drop-every" || flag == "--replay-dropped") {
            auto& out = flag == "--drop-every" ? options.drop_every : options.replay_after;
            const std::string_view value = argv[i + 1];
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), out);
            if (error != std::errc{} || end != value.data() + value.size())
                return 2;
        } else {
            UdpEndpoint endpoint;
            in_addr parsed{};
            if ((flag != "--incr" && flag != "--snap") || !parse_endpoint(argv[i + 1], endpoint) ||
                inet_pton(AF_INET, endpoint.group.c_str(), &parsed) != 1) {
                std::fprintf(stderr, "bad argument: %s %s\n", argv[i], argv[i + 1]);
                return 2;
            }
            if (!options.roles
                     .emplace(std::uint64_t{ntohl(parsed.s_addr)} << 16 | endpoint.port, flag == "--incr" ? 1 : 2)
                     .second) {
                std::fprintf(stderr, "duplicate endpoint: %s\n", argv[i + 1]);
                return 2;
            }
        }
    }
    pcap::File file;
    if (!file.open(argv[1]))
        return 1;
    if (argc == 2)
        return survey(file);
    if (options.roles.empty()) {
        std::fputs("replay needs incremental and snapshot endpoints\n", stderr);
        return 2;
    }
    if (market == "curr" && kind == "orders")
        return replay<X_OLR_CURR, W_OLS_CURR, true>(file, options);
    if (market == "curr" && kind == "trades")
        return replay<X_TLR_CURR, W_TLS_CURR, false>(file, options);
    if (market == "fond" && kind == "orders")
        return replay<X_OLR_FOND, W_OLS_FOND, true>(file, options);
    if (market == "fond" && kind == "trades")
        return replay<X_TLR_FOND, W_TLS_FOND, false>(file, options);
    std::fputs("unknown --market/--kind\n", stderr);
    return 2;
}
