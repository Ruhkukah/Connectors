#pragma once

// Sequencing and recovery for one MOEX ASTS FAST stream pair: an incremental
// feed (OLR orders, TLR trades, MSR statistics) and its snapshot feed (OLS,
// TLS, MSS). Feed it the raw datagrams of the incremental A/B feeds and, while
// needs_snapshot() is true, of the snapshot A/B feeds.
//
// How this differs from the Spectra stream, following the ASTS user guide and
// what the production captures show:
//  - An instrument is a Symbol on a trading board (TradingSessionID).
//  - RptSeq rises by exactly one per entry and per instrument, so it alone
//    decides what to apply: the next number is applied, lower ones are already
//    reflected, a jump means entries were missed.
//  - A snapshot states an instrument as of its RptSeq. It is usable when the
//    entries after it are all retained. Tag 369 can cover a transport hole directly.
//    Quiet instruments can also recover from a later snapshot cycle after the
//    preceding cycle has been observed beyond the exchange-time boundary.
//  - Packet loss makes every instrument suspect but does not discard what is
//    held: an instrument whose next entry carries the next RptSeq missed
//    nothing and resumes at once; a quiet one is confirmed by a snapshot from a
//    later cycle showing the same RptSeq. Only instruments that really lost
//    entries are rebuilt.
//  - With StreamConfig::tcp_replay the sink is told which packets were lost
//    (on_loss) so the caller can fetch them over TCP replay and hand them back
//    through on_recovered / replay_finished. Once the range is back, all
//    instruments are whole again without waiting for snapshots. Replay repairs
//    one outage at a time: if the request fails, or another loss arrives
//    before it completes, the instruments involved fall back to snapshots.
//  - Snapshot cycles restart at sequence number 1, fragments of one instrument
//    run from RouteFirst to LastFragment, and empty instruments are still sent
//    (as an Empty Book entry), so a complete cycle names every instrument.
//
// Single-threaded. The steady-state path performs no allocation; memory grows
// only when an instrument is seen for the first time.

#include "asts_arbiter.hpp"
#include "asts_recovery_queue.hpp"
#include "asts_messages.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

namespace moex::fast::asts {

struct StreamConfig {
    std::uint32_t reorder_window{64};            // packets held while waiting for a missing one; rounded to 2^n
    std::uint64_t reorder_timeout_ns{2'000'000}; // how long to wait before declaring the packet lost
    std::size_t recovery_queue_bytes{std::size_t{32} << 20};
    // Retained for source compatibility. A completed snapshot now drains its instrument immediately.
    std::uint64_t replay_interval_ns{5'000'000};
    bool tcp_replay{}; // report lost ranges through Sink::on_loss and accept them back
    std::size_t expected_instruments{4096};
};

struct StreamStats {
    std::uint64_t packets{}, malformed{}, unknown_templates{}, unkeyed_entries{};
    std::uint64_t instrument_gaps{}, losses{}, restarts{};
    std::uint64_t queued{}, queue_dropped{}, replayed{}, replay_passes{};
    std::uint64_t snapshot_packets{}, snapshot_cycles{}, snapshot_resyncs{}, snapshots_applied{}, snapshots_too_old{};
    std::uint64_t resumed_without_snapshot{}, confirmed_by_snapshot{};
    std::uint64_t recovered_packets{}, confirmed_by_replay{}, replay_ranges_failed{};
};

// Default no-op sink; derive and shadow what you need. `slot` is a dense,
// stable per-stream instrument index, so a sink can keep its state in a vector.
template <class Incremental, class Snapshot> struct StreamSink {
    using IncrementalEntry = typename Incremental::GroupMDEntries;
    using SnapshotEntry = typename Snapshot::GroupMDEntries;

    void on_instrument(std::uint32_t /*slot*/, std::string_view /*symbol*/, std::string_view /*board*/) noexcept {}
    // Discard everything known about the instrument; snapshot entries or fresh incrementals follow.
    void on_clear(std::uint32_t /*slot*/) noexcept {}
    void on_snapshot(std::uint32_t /*slot*/, const Snapshot&, const SnapshotEntry&) noexcept {}
    void on_incremental(std::uint32_t /*slot*/, const Incremental&, const IncrementalEntry&) noexcept {}
    // false: the instrument's state is no longer trustworthy until true is reported again.
    // true without a preceding on_clear means what the sink already holds was right all along.
    void on_instrument_state(std::uint32_t /*slot*/, bool /*synced*/) noexcept {}
    // Packet loss: every instrument is untrusted until its own on_instrument_state(slot, true).
    // Keep the data: most instruments are confirmed rather than rebuilt.
    void on_all_stale() noexcept {}
    // With StreamConfig::tcp_replay: packets first_seq..last_seq were lost on both feeds.
    // Fetch them (TCP replay), pass each to Stream::on_recovered, then call
    // Stream::replay_finished; call it with ok = false if the range will not be fetched.
    // Implement on_loss(first_seq, last_seq, generation) to bind asynchronous responses to
    // this loss, including when sequence numbers recur after a restart. Pass the generation
    // into on_recovered and replay_finished. A newer loss supersedes the older request.
    // While a range is being recovered, on_incremental can arrive for an instrument
    // still reported as not in sync; its on_instrument_state(slot, true) follows.
    void on_loss(std::uint32_t /*first_seq*/, std::uint32_t /*last_seq*/) noexcept {}
    // End of an incremental message: everything it changed is now consistent.
    void on_batch_end() noexcept {}
    void on_session_status(const TradingSessionStatus&) noexcept {}
};

template <class Incremental, class Snapshot, class Sink> class Stream {
  public:
    explicit Stream(Sink& sink, StreamConfig config = {})
        : sink_(sink), arbiter_(config.reorder_window, config.reorder_timeout_ns), tcp_replay_(config.tcp_replay),
          queue_(config.recovery_queue_bytes) {
        std::size_t buckets = 16;
        while (buckets < config.expected_instruments * 2)
            buckets <<= 1;
        table_.assign(buckets, 0);
        instruments_.reserve(config.expected_instruments);
    }

    // Verify a socket's first receipt independently of A/B arbitration. A redundant
    // packet may otherwise never enter the decoder. This check has no stream side effects.
    [[nodiscard]] static bool valid_incremental_copy(const std::uint8_t* data, std::size_t size) noexcept {
        if (size <= kPreambleSize)
            return false;
        Reader r{data + kPreambleSize, data + size};
        std::uint64_t pmap;
        const auto id = read_header(r, pmap);
        const auto seq = read_preamble(data);
        if (!r.ok)
            return false;
        if (id == Incremental::kTemplateId) {
            Incremental message;
            bool valid = true;
            return decode(r, pmap, message,
                          [&](const auto&, const auto& e) { valid &= valid_entry_key(e) && valid_update(e); }) &&
                   valid && r.p == r.end && message.MsgSeqNum == seq;
        }
        if (id == Heartbeat::kTemplateId) {
            Heartbeat heartbeat;
            return decode(r, pmap, heartbeat) && r.p == r.end && heartbeat.MsgSeqNum == seq;
        }
        if (id == TradingSessionStatus::kTemplateId) {
            TradingSessionStatus status;
            return decode(r, pmap, status) && r.p == r.end && status.MsgSeqNum == seq;
        }
        return false;
    }

    void on_incremental(const std::uint8_t* data, std::size_t size, std::uint64_t now_ns) noexcept {
        if (size <= kPreambleSize) {
            ++stats_.malformed;
            return;
        }
        const auto seq = read_preamble(data);
        if (reset_time_ || (arbiter_.started() && seq != arbiter_.next())) {
            Reader prefix{data + kPreambleSize, data + size};
            std::uint64_t pmap;
            const auto id = read_header(prefix, pmap);
            if (id == TradingSessionStatus::kTemplateId) {
                TradingSessionStatus status;
                if (decode(prefix, pmap, status) && prefix.p == prefix.end && status.MsgSeqNum == seq &&
                    status.TradSesStatus == 103) {
                    if (status.SendingTime > reset_time_) {
                        ++stats_.packets;
                        session_status(status);
                    }
                    return; // the status can itself be the first message with restarted numbering
                }
                if (reset_time_) {
                    prefix = {data + kPreambleSize, data + size};
                    (void)read_header(prefix, pmap);
                }
            }
            if (reset_time_) {
                (void)read_u32(prefix);
                const auto time = read_u64(prefix);
                if (prefix.ok && time < reset_time_)
                    return;
            }
        }
        arbiter_.push(data, size, now_ns, deliver_, lost_);
    }

    void on_snapshot(const std::uint8_t* data, std::size_t size) noexcept {
        if (size <= kPreambleSize) {
            bad_snapshot();
            return;
        }
        Reader r{data + kPreambleSize, data + size};
        std::uint64_t pmap;
        const auto id = read_header(r, pmap);
        Reader prefix = r;
        const auto seq = read_u32(prefix);
        const auto time = read_u64(prefix);
        if (!prefix.ok || seq != read_preamble(data)) {
            bad_snapshot();
            return;
        }
        // A socket can deliver extra packets after leaving the snapshot group. Check
        // their bodies as well: receipt of an undecodable A/B copy is not feed evidence.
        const auto validate_unused_snapshot = [&] {
            if (id == Snapshot::kTemplateId) {
                Reader check = r;
                Snapshot snapshot;
                if (!decode(check, pmap, snapshot, [](const auto&, const auto&) {}) || check.p != check.end ||
                    !valid_snapshot_header(snapshot))
                    ++stats_.malformed;
            }
        };
        if (time < reset_time_) {
            validate_unused_snapshot();
            return;
        }
        if (id == TradingSessionStatus::kTemplateId) {
            Reader check = r;
            TradingSessionStatus status;
            if (!decode(check, pmap, status) || check.p != check.end) {
                bad_snapshot();
                return;
            }
            if (status.TradSesStatus == 103) {
                if (time > reset_time_)
                    session_status(status);
                return; // a restart is authoritative even when intervening OLS packets are missing
            }
        }
        if (time < cycle_time_) {
            validate_unused_snapshot();
            return;
        }
        const bool needed = needs_snapshot();
        if (id == Snapshot::kTemplateId) {
            // Tag 340 is a snapshot header field as well as a session-status message.
            (void)read_opt_u32(prefix); // LastMsgSeqNumProcessed
            (void)read_i32(prefix);     // RptSeq
            (void)read_opt_u32(prefix); // LastFragment
            (void)read_opt_u32(prefix); // RouteFirst
            const auto status = read_opt_i32(prefix);
            if (!prefix.ok) {
                bad_snapshot();
                return;
            }
            if (status.present && status.value == 103 && !snapshot_reset_latched_ && time > reset_time_) {
                Snapshot complete;
                if (!decode(r, pmap, complete, [](const auto&, const auto&) {}) || r.p != r.end)
                    bad_snapshot();
                else
                    restart(time);
                return;
            }
            if (!needed) {
                validate_unused_snapshot();
                snapshot_expected_ = 0;
                return;
            }
        }
        if (id != Snapshot::kTemplateId && id != TradingSessionStatus::kTemplateId && id != Heartbeat::kTemplateId) {
            ++stats_.unknown_templates;
            cycle_clean_ = fragment_active_ = false;
            return;
        }
        if (id == Heartbeat::kTemplateId && prefix.p != prefix.end) {
            bad_snapshot();
            return;
        }
        if (seq == 1) {
            // The marker closes the preceding cycle. Validate it before letting it certify coverage.
            Reader check = r;
            Snapshot snap;
            TradingSessionStatus status;
            if ((id == Snapshot::kTemplateId && (!decode(check, pmap, snap, [](const auto&, const auto&) {}) ||
                                                 check.p != check.end || !valid_snapshot_header(snap))) ||
                (id == TradingSessionStatus::kTemplateId && (!decode(check, pmap, status) || check.p != check.end))) {
                bad_snapshot();
                return;
            }
        }
        ++stats_.snapshot_packets;
        if (seq != snapshot_expected_) {
            const Seen& seen = snapshot_seen_[seq % kSnapshotSeen];
            if (seen.seq == seq && seen.time == time) {
                validate_unused_snapshot();
                return;
            }
            if (seq > snapshot_expected_ && snapshot_expected_ != 0 && ++snapshot_miss_run_ < kSnapshotMissRun) {
                validate_unused_snapshot();
                return;
            }
            if (fragment_active_)
                cycle_clean_ = false; // the preceding instrument never reached LastFragment
            fragment_active_ = false;
            if (seq != 1) {
                ++stats_.snapshot_resyncs;
                cycle_clean_ = false;
            }
        }
        snapshot_miss_run_ = 0;
        snapshot_expected_ = seq + 1;
        snapshot_seen_[seq % kSnapshotSeen] = {seq, time};
        if (seq == 1)
            begin_cycle(time);
        const auto malformed_before = stats_.malformed;
        const auto generation_before = generation_;
        switch (id) {
        case Snapshot::kTemplateId:
            process_snapshot(r, pmap);
            break;
        case TradingSessionStatus::kTemplateId: {
            TradingSessionStatus status;
            if (decode(r, pmap, status) && r.p == r.end)
                session_status(status);
            else
                bad_snapshot();
            break;
        }
        default: // validated heartbeat
            break;
        }
        if (stats_.malformed == malformed_before && generation_ == generation_before)
            latest_snapshot_time_ = std::max(latest_snapshot_time_, time);
    }

    // Bind this generation to the TCP request. Sequence numbers can recur after a restart.
    [[nodiscard]] std::uint64_t replay_generation() const noexcept {
        return generation_;
    }

    void on_recovered(std::uint64_t generation, const std::uint8_t* message, std::size_t size) noexcept {
        if (!open_loss_ || generation != generation_)
            return;
        Reader r{message, message + size};
        std::uint64_t pmap;
        (void)read_header(r, pmap);
        const auto seq = read_u32(r);
        const auto time = read_u64(r);
        if (!r.ok || seq != replay_next_ || seq > open_last_ || time < reset_time_)
            return;
        ++replay_next_;
        const auto malformed_before = stats_.malformed, unknown_before = stats_.unknown_templates;
        process_message(message, size, seq, true);
        if (stats_.malformed == malformed_before && stats_.unknown_templates == unknown_before)
            ++stats_.recovered_packets;
    }
    void on_recovered(const std::uint8_t* message, std::size_t size) noexcept {
        on_recovered(generation_, message, size);
    }

    void replay_finished(std::uint64_t generation, std::uint32_t first_seq, std::uint32_t last_seq, bool ok) noexcept {
        if (!open_loss_ || generation != generation_ || open_first_ != first_seq || open_last_ != last_seq)
            return;
        open_loss_ = false;
        if (!ok || replay_next_ != static_cast<std::uint64_t>(last_seq) + 1) {
            ++stats_.replay_ranges_failed;
            return;
        }
        for (std::uint32_t slot = 0; slot < instruments_.size(); ++slot) {
            auto& inst = instruments_[slot];
            if (!inst.stale || !inst.intact || inst.barred)
                continue;
            const bool had_queue = !inst.chain.empty();
            if (finish(slot)) {
                if (had_queue)
                    ++stats_.resumed_without_snapshot;
                else
                    ++stats_.confirmed_by_replay;
            }
        }
    }
    void replay_finished(std::uint32_t first_seq, std::uint32_t last_seq, bool ok) noexcept {
        replay_finished(generation_, first_seq, last_seq, ok);
    }

    // True while the range reported by the latest on_loss is still outstanding.
    [[nodiscard]] bool recovery_pending() const noexcept {
        return open_loss_;
    }

    // Release held packets if the other feed did not fill the gap before its deadline.
    void on_timer(std::uint64_t now_ns) noexcept {
        arbiter_.on_timer(now_ns, deliver_, lost_);
    }

    // True while the snapshot feed is needed; leave its multicast groups otherwise.
    [[nodiscard]] bool needs_snapshot() const noexcept {
        return (arbiter_.started() || reset_time_) && (!covered_ || stale_ > 0);
    }
    [[nodiscard]] std::uint32_t next_sequence() const noexcept {
        return arbiter_.next();
    }
    [[nodiscard]] std::size_t instruments() const noexcept {
        return instruments_.size();
    }
    [[nodiscard]] std::size_t unsynced() const noexcept {
        return stale_;
    }
    [[nodiscard]] bool synced(std::uint32_t slot) const noexcept {
        return !instruments_[slot].stale;
    }
    // RptSeq of the last entry reflected in a synced instrument.
    [[nodiscard]] std::uint32_t rpt_seq(std::uint32_t slot) const noexcept {
        return instruments_[slot].rpt_seq;
    }
    [[nodiscard]] std::string_view symbol(std::uint32_t slot) const noexcept {
        const char* text = instruments_[slot].key.data();
        return {text, ::strnlen(text, kSymbolSize)};
    }
    [[nodiscard]] std::string_view board(std::uint32_t slot) const noexcept {
        const char* text = instruments_[slot].key.data() + kSymbolSize;
        return {text, ::strnlen(text, kBoardSize)};
    }
    // Slot of a known instrument, or UINT32_MAX.
    [[nodiscard]] std::uint32_t find(std::string_view symbol, std::string_view board) const noexcept {
        Key key{};
        if (symbol.size() > kSymbolSize || board.size() > kBoardSize)
            return UINT32_MAX;
        std::memcpy(key.data(), symbol.data(), symbol.size());
        std::memcpy(key.data() + kSymbolSize, board.data(), board.size());
        const std::size_t mask = table_.size() - 1;
        for (std::size_t bucket = hash(key) & mask; table_[bucket]; bucket = (bucket + 1) & mask)
            if (instruments_[table_[bucket] - 1].key == key)
                return table_[bucket] - 1;
        return UINT32_MAX;
    }
    [[nodiscard]] const StreamStats& stats() const noexcept {
        return stats_;
    }
    [[nodiscard]] const SequenceArbiter& arbiter() const noexcept {
        return arbiter_;
    }

  private:
    static constexpr std::size_t kSymbolSize = 16;
    static constexpr std::size_t kBoardSize = 8;
    using Key = std::array<char, kSymbolSize + kBoardSize>; // zero-padded symbol, then zero-padded board

    struct Instrument {
        Key key{};
        RecoveryQueue::Chain chain;
        std::uint32_t rpt_seq{}, first_rpt{}, highest_rpt{}, stale_cycle{};
        bool stale{true}, intact{}, barred{};
    };
    struct Seen {
        std::uint32_t seq{};
        std::uint64_t time{};
    };
    static constexpr std::uint32_t kSnapshotMissRun = 8, kSnapshotSeen = 64;

    void deliver(const std::uint8_t* data, std::size_t size, std::uint32_t seq) noexcept {
        ++stats_.packets;
        process_message(data + kPreambleSize, size - kPreambleSize, seq, false);
    }

    void invalidate_message(std::uint32_t seq, bool recovered) {
        const auto boundary = recovered ? open_last_ : seq;
        if (recovered)
            ++stats_.replay_ranges_failed;
        mark_all_stale(false);
        last_missing_ = boundary;
        // The entire packet must be treated as unknown. Do not extend or confirm a
        // previously held book from a prefix of a failed decode.
        for (auto& inst : instruments_) {
            inst.intact = false;
            inst.barred = true;
        }
    }

    void bad_incremental(std::uint32_t seq, bool recovered) {
        ++stats_.malformed;
        invalidate_message(seq, recovered);
    }
    void bad_snapshot() {
        ++stats_.malformed;
        fragment_active_ = cycle_clean_ = false;
    }

    void observe_incremental_time(std::uint64_t time, bool recovered) {
        if (awaiting_loss_time_ && !recovered) {
            epoch_time_ = time;
            awaiting_loss_time_ = false;
        }
    }

    void process_message(const std::uint8_t* message, std::size_t size, std::uint32_t seq, bool recovered) {
        Reader r{message, message + size};
        std::uint64_t pmap;
        const auto id = read_header(r, pmap);
        if (!r.ok) {
            bad_incremental(seq, recovered);
            return;
        }
        switch (id) {
        case Incremental::kTemplateId: {
            Incremental m;
            bool queued = false;
            const auto apply = [&](const auto& header, const auto& e) {
                const auto slot = find_or_add(e.Symbol.value, optional_text(e.TradingSessionID));
                if (slot == UINT32_MAX)
                    return;
                auto& inst = instruments_[slot];
                const auto rpt = static_cast<std::uint32_t>(e.RptSeq.value);
                if (!inst.stale && rpt == inst.rpt_seq + 1) [[likely]] {
                    inst.rpt_seq = rpt;
                    sink_.on_incremental(slot, header, e);
                    return;
                }
                if (!inst.stale) {
                    if (rpt <= inst.rpt_seq)
                        return;
                    ++stats_.instrument_gaps;
                    if (!needs_snapshot())
                        snapshot_expected_ = 0;
                    inst.stale = true;
                    inst.intact = true;
                    inst.stale_cycle = cycle_id_;
                    inst.highest_rpt = inst.first_rpt = 0;
                    ++stale_;
                    sink_.on_instrument_state(slot, false);
                }
                if (inst.intact && rpt <= inst.rpt_seq)
                    return;
                const bool natural = (rpt == 1 || entry_type(e) == 'J') && rpt >= inst.highest_rpt;
                if (natural || (inst.intact && rpt == inst.rpt_seq + 1)) {
                    if (fragment_active_ && fragment_slot_ == slot)
                        fragment_use_ = fragment_confirm_ = false; // still track fragment continuity on the wire
                    if (natural) {
                        sink_.on_clear(slot);
                        queue_.discard(inst.chain);
                        inst.first_rpt = 0;
                    }
                    inst.rpt_seq = rpt;
                    inst.intact = true;
                    sink_.on_incremental(slot, header, e);
                    if (!recovered && finish(slot))
                        ++stats_.resumed_without_snapshot;
                    return;
                }
                if (recovered) {
                    inst.barred = true;
                    inst.chain.dropped_through = std::max(inst.chain.dropped_through, rpt);
                } else {
                    if (!inst.first_rpt)
                        inst.first_rpt = rpt;
                    queue_.push(instruments_, slot, seq, rpt, message, size, stats_.queue_dropped);
                    queued = true;
                }
                inst.highest_rpt = std::max(inst.highest_rpt, rpt);
            };
            // The common one-entry message can commit directly at its known end. For short
            // multi-entry batches retain the decoded entries until every field and key is valid.
            // Longer batches get a validation pass instead of allocating during a burst.
            std::size_t count = 0;
            bool valid = true;
            const auto fields = r;
            const bool ok = decode(r, pmap, m, [&](const auto& header, const auto& e) {
                if (!valid_entry_key(e)) {
                    ++stats_.unkeyed_entries;
                    valid = false;
                } else if (!valid_update(e)) {
                    valid = false;
                }
                if (header.NoMDEntries == 1) {
                    if (valid && header.MsgSeqNum == seq && r.ok && r.p == r.end) {
                        observe_incremental_time(header.SendingTime, recovered);
                        apply(header, e);
                    }
                } else if (header.NoMDEntries <= staged_.size()) {
                    staged_[count++] = e;
                }
            });
            if (!ok || !valid || r.p != r.end || m.MsgSeqNum != seq) {
                bad_incremental(seq, recovered);
                return;
            }
            observe_incremental_time(m.SendingTime, recovered);
            if (m.NoMDEntries > staged_.size()) {
                r = fields;
                (void)decode(r, pmap, m, apply);
            } else {
                for (std::size_t i = 0; i < count; ++i)
                    apply(m, staged_[i]);
            }
            stats_.queued += queued;
            sink_.on_batch_end();
            return;
        }
        case Heartbeat::kTemplateId: {
            Heartbeat heartbeat;
            if (!decode(r, pmap, heartbeat) || r.p != r.end || heartbeat.MsgSeqNum != seq)
                bad_incremental(seq, recovered);
            else
                observe_incremental_time(heartbeat.SendingTime, recovered);
            return;
        }
        case TradingSessionStatus::kTemplateId: {
            TradingSessionStatus status;
            if (!decode(r, pmap, status) || r.p != r.end || status.MsgSeqNum != seq)
                bad_incremental(seq, recovered);
            else {
                observe_incremental_time(status.SendingTime, recovered);
                session_status(status);
            }
            return;
        }
        default:
            ++stats_.unknown_templates;
            invalidate_message(seq, recovered);
        }
    }

    void session_status(const TradingSessionStatus& status) {
        if (status.TradSesStatus == 103 && status.SendingTime > reset_time_)
            restart(status.SendingTime);
        else if (status.TradSesStatus >= 100 && status.TradSesStatus <= 102)
            snapshot_reset_latched_ = false;
        sink_.on_session_status(std::as_const(status));
    }

    void restart(std::uint64_t time) {
        ++stats_.restarts;
        reset_time_ = time;
        snapshot_reset_latched_ = true;
        mark_all_stale(true);
        epoch_time_ = time;
        awaiting_loss_time_ = false;
        arbiter_.reset();
        std::fill(std::begin(snapshot_seen_), std::end(snapshot_seen_), Seen{});
    }

    void process_snapshot(Reader& r, std::uint64_t pmap) {
        Snapshot message;
        bool begun = false, use = false;
        std::uint32_t slot = UINT32_MAX;
        const auto begin = [&](const Snapshot& m) {
            begun = true;
            if (m.TradSesStatus.present) {
                if (m.TradSesStatus.value >= 100 && m.TradSesStatus.value <= 102)
                    snapshot_reset_latched_ = false;
            }
            if (!valid_snapshot_header(m)) {
                bad_snapshot();
                return;
            }
            if (generation_needs_cycle_ && !prior_cycle_after_loss_)
                return;
            slot = find_or_add(m.Symbol, optional_text(m.TradingSessionID));
            if (slot == UINT32_MAX)
                return;
            auto& inst = instruments_[slot];
            const auto rpt = static_cast<std::uint32_t>(m.RptSeq);
            if (m.RouteFirst.value_or(1) == 0) {
                if (!fragment_active_ || fragment_slot_ != slot || fragment_rpt_ != rpt) {
                    fragment_active_ = cycle_clean_ = false;
                    return;
                }
                if (!inst.stale)
                    fragment_use_ = fragment_confirm_ = false;
                use = fragment_use_;
                return;
            }
            if (fragment_active_)
                cycle_clean_ = false; // a new RouteFirst interrupted the preceding instrument
            fragment_active_ = true;
            fragment_slot_ = slot;
            fragment_rpt_ = rpt;
            fragment_use_ = false;
            fragment_confirm_ = false;
            if (!inst.stale)
                return;
            // Tag 369 can directly cover an observed hole. For a quiet instrument its value
            // can be old forever. In that case use a cycle following one observed beyond the
            // exchange-time boundary; arrival of an independently delayed cycle start is insufficient.
            const bool covered_loss = last_missing_ && m.LastMsgSeqNumProcessed.value_or(0) >= last_missing_;
            const bool fresh_cycle =
                cycle_id_ > inst.stale_cycle && cycle_time_ > epoch_time_ && (!post_loss_ || prior_cycle_after_loss_);
            const bool can_bridge = inst.first_rpt ? inst.first_rpt <= rpt + 1 : fresh_cycle || covered_loss;
            if (!can_bridge || rpt < inst.chain.dropped_through || (inst.intact && rpt < inst.rpt_seq)) {
                ++stats_.snapshots_too_old;
                return;
            }
            fragment_confirm_ = inst.intact && rpt == inst.rpt_seq;
            if (!fragment_confirm_) {
                inst.intact = false;
                sink_.on_clear(slot);
                use = fragment_use_ = true;
            }
        };
        const bool ok = decode(r, pmap, message, [&](const auto& m, const auto& e) {
            if (!begun)
                begin(m);
            if (use)
                sink_.on_snapshot(slot, m, e);
        });
        if (!ok || r.p != r.end || message.RptSeq < 0) {
            bad_snapshot();
            return;
        }
        if (!begun)
            begin(message);
        if (message.LastFragment.value_or(1) == 0)
            return;
        if (fragment_active_ && slot == fragment_slot_)
            cycle_has_snapshot_ = true;
        if (fragment_active_ && slot == fragment_slot_ && (use || fragment_confirm_)) {
            auto& inst = instruments_[slot];
            inst.rpt_seq = fragment_rpt_;
            inst.intact = true;
            if (finish(slot)) {
                if (fragment_confirm_)
                    ++stats_.confirmed_by_snapshot;
                else
                    ++stats_.snapshots_applied;
            }
        }
        fragment_active_ = false;
    }

    // Only the restored instrument's retained packets are decoded. Notify the consumer
    // after the full contiguous suffix has been applied, including the last batch boundary.
    bool finish(std::uint32_t slot) {
        auto& inst = instruments_[slot];
        if (!inst.intact || inst.rpt_seq < inst.chain.dropped_through)
            return false;
        if (!inst.chain.empty()) {
            ++stats_.replay_passes;
            const auto sym = symbol(slot), session = board(slot);
            bool gap = false;
            queue_.drain(inst.chain, [&](const std::uint8_t* data, std::size_t size, std::uint32_t last_rpt) {
                if (gap || last_rpt <= inst.rpt_seq)
                    return;
                ++stats_.replayed;
                Reader r{data, data + size};
                std::uint64_t pmap;
                (void)read_header(r, pmap);
                Incremental message;
                (void)decode(r, pmap, message, [&](const auto& m, const auto& e) {
                    if (gap || !e.Symbol.present || !(e.Symbol.value == sym) ||
                        !(optional_text(e.TradingSessionID) == session) || !e.RptSeq.present || e.RptSeq.value <= 0)
                        return;
                    const auto rpt = static_cast<std::uint32_t>(e.RptSeq.value);
                    if (rpt <= inst.rpt_seq)
                        return;
                    if (rpt != inst.rpt_seq + 1) {
                        gap = true;
                        return;
                    }
                    inst.rpt_seq = rpt;
                    sink_.on_incremental(slot, m, e);
                });
                sink_.on_batch_end();
            });
            if (gap) {
                inst.chain.dropped_through = inst.highest_rpt;
                return false;
            }
        }
        if (inst.rpt_seq < inst.highest_rpt)
            return false;
        inst.chain.dropped_through = inst.first_rpt = inst.highest_rpt = 0;
        inst.stale = inst.barred = false;
        --stale_;
        sink_.on_instrument_state(slot, true);
        return true;
    }

    void begin_cycle(std::uint64_t time) {
        ++stats_.snapshot_cycles;
        if (cycle_clean_ && cycle_has_snapshot_ && cycle_id_ > epoch_cycle_ && cycle_time_ > epoch_time_)
            covered_ = true;
        if (latest_snapshot_time_ > epoch_time_ && latest_snapshot_time_ < time && !awaiting_loss_time_)
            prior_cycle_after_loss_ = true;
        if (prior_cycle_after_loss_)
            generation_needs_cycle_ = false;
        ++cycle_id_;
        cycle_time_ = time;
        cycle_clean_ = true;
        cycle_has_snapshot_ = false;
    }

    void lost(std::uint32_t first_seq, std::uint32_t last_seq, bool restarted) {
        mark_all_stale(restarted);
        last_missing_ = restarted ? 0 : last_seq;
        open_loss_ = tcp_replay_ && !restarted;
        if (!open_loss_)
            return;
        open_first_ = first_seq;
        open_last_ = last_seq;
        replay_next_ = first_seq;
        if constexpr (requires { sink_.on_loss(first_seq, last_seq, generation_); })
            sink_.on_loss(first_seq, last_seq, generation_);
        else
            sink_.on_loss(first_seq, last_seq);
    }

    void mark_all_stale(bool restarted) {
        ++generation_;
        open_loss_ = false;
        for (std::uint32_t slot = 0; slot < instruments_.size(); ++slot) {
            auto& inst = instruments_[slot];
            inst.barred = inst.stale;
            inst.intact = !restarted && (!inst.stale || inst.intact);
            const auto floor = restarted ? 0 : std::max(inst.chain.dropped_through, inst.highest_rpt);
            if (restarted) {
                sink_.on_clear(slot);
                inst.rpt_seq = 0;
            }
            inst.chain = {};
            inst.chain.dropped_through = floor;
            inst.stale = true;
            inst.first_rpt = inst.highest_rpt = 0;
            inst.stale_cycle = cycle_id_;
        }
        stale_ = instruments_.size();
        queue_.reset();
        covered_ = false;
        epoch_cycle_ = cycle_id_;
        fragment_active_ = cycle_clean_ = prior_cycle_after_loss_ = false;
        snapshot_expected_ = 0;
        last_missing_ = 0;
        cycle_time_ = latest_snapshot_time_ = 0;
        generation_needs_cycle_ = restarted || (generation_needs_cycle_ && !prior_cycle_after_loss_);
        post_loss_ = awaiting_loss_time_ = true;
        sink_.on_all_stale();
    }

    static bool valid_key(Ascii symbol, Ascii board) {
        return !symbol.empty() && symbol.size() <= kSymbolSize && !board.empty() && board.size() <= kBoardSize;
    }
    template <class Entry> static bool valid_entry_key(const Entry& e) {
        return e.RptSeq.present && e.RptSeq.value > 0 && valid_key(e.Symbol.value, optional_text(e.TradingSessionID));
    }

    template <class Entry> static bool valid_update(const Entry& e) {
        const auto type = entry_type(e);
        if (!type || (e.MDUpdateAction.present && e.MDUpdateAction.value > 2))
            return false;
        if constexpr (Incremental::kTemplateId == X_OLR_FOND::kTemplateId ||
                      Incremental::kTemplateId == X_OLR_CURR::kTemplateId) {
            if (type == 'J')
                return true;
            return (type == '0' || type == '1' || type == 'f' || type == 'g') && e.MDEntryID.present &&
                   !e.MDEntryID.value.empty();
        }
        if constexpr (Incremental::kTemplateId == X_TLR_FOND::kTemplateId ||
                      Incremental::kTemplateId == X_TLR_CURR::kTemplateId) {
            return type == 'J' || (type == 'z' && e.MDEntryID.present && !e.MDEntryID.value.empty() &&
                                   e.MDUpdateAction.value_or(0) == 0);
        }
        return true;
    }

    bool valid_snapshot_header(const Snapshot& m) {
        if (!valid_key(m.Symbol, optional_text(m.TradingSessionID))) {
            ++stats_.unkeyed_entries;
            return false;
        }
        return m.RptSeq >= 0 && m.RouteFirst.value_or(1) <= 1 && m.LastFragment.value_or(1) <= 1;
    }

    template <class Text> static Ascii optional_text(const Text& text) noexcept {
        return text.present ? text.value : Ascii{};
    }
    template <class Entry> static char entry_type(const Entry& e) noexcept {
        if constexpr (requires { e.MDEntryType.present; })
            return e.MDEntryType.value.front();
        else
            return e.MDEntryType.front();
    }

    static std::size_t hash(const Key& key) noexcept {
        std::uint64_t words[3];
        std::memcpy(words, key.data(), sizeof(words));
        std::uint64_t h = words[0] * 0x9E3779B97F4A7C15ull;
        h = (h ^ (h >> 29) ^ words[1]) * 0xBF58476D1CE4E5B9ull;
        h = (h ^ (h >> 32) ^ words[2]) * 0x94D049BB133111EBull;
        return static_cast<std::size_t>(h >> 24);
    }

    std::uint32_t find_or_add(Ascii symbol, Ascii board) noexcept {
        if (symbol.size() > kSymbolSize || board.size() > kBoardSize) {
            ++stats_.unkeyed_entries;
            return UINT32_MAX;
        }
        Key key{};
        symbol.copy(key.data(), kSymbolSize);
        board.copy(key.data() + kSymbolSize, kBoardSize);
        if (last_slot_ < instruments_.size() && instruments_[last_slot_].key == key) [[likely]]
            return last_slot_;
        const std::size_t mask = table_.size() - 1;
        std::size_t bucket = hash(key) & mask;
        while (const std::uint32_t entry = table_[bucket]) {
            if (instruments_[entry - 1].key == key)
                return last_slot_ = entry - 1;
            bucket = (bucket + 1) & mask;
        }
        const auto slot = static_cast<std::uint32_t>(instruments_.size());
        Instrument inst;
        inst.key = key;
        // Until a whole cycle has been seen, an unknown instrument has been out of sync
        // since the last loss; afterwards it is new as of now.
        inst.stale_cycle = covered_ ? cycle_id_ : epoch_cycle_;
        instruments_.push_back(inst);
        ++stale_;
        table_[bucket] = slot + 1;
        if (instruments_.size() * 2 > table_.size())
            rehash();
        sink_.on_instrument(slot, this->symbol(slot), this->board(slot));
        return last_slot_ = slot;
    }

    void rehash() noexcept {
        table_.assign(table_.size() * 2, 0);
        const std::size_t mask = table_.size() - 1;
        for (std::uint32_t slot = 0; slot < instruments_.size(); ++slot) {
            std::size_t bucket = hash(instruments_[slot].key) & mask;
            while (table_[bucket])
                bucket = (bucket + 1) & mask;
            table_[bucket] = slot + 1;
        }
    }

    Sink& sink_;
    StreamStats stats_;
    SequenceArbiter arbiter_;

    // Bound once so the arbiter calls straight into this object.
    struct Deliver {
        Stream* self;
        void operator()(const std::uint8_t* data, std::size_t size, std::uint32_t seq) const noexcept {
            self->deliver(data, size, seq);
        }
    } deliver_{this};
    struct Lost {
        Stream* self;
        void operator()(std::uint32_t first_missing, std::uint32_t next_seq, bool restarted) const noexcept {
            ++(restarted ? self->stats_.restarts : self->stats_.losses);
            self->lost(first_missing, next_seq - 1, restarted);
        }
    } lost_{this};

    // Instruments.
    std::vector<Instrument> instruments_;
    std::vector<std::uint32_t> table_;
    std::uint32_t last_slot_{};
    std::size_t stale_{};
    bool covered_{};
    bool post_loss_{}, generation_needs_cycle_{}, awaiting_loss_time_{true}, prior_cycle_after_loss_{},
        snapshot_reset_latched_{};
    std::uint32_t last_missing_{}, open_first_{}, open_last_{};
    std::uint64_t epoch_time_{}, cycle_time_{}, latest_snapshot_time_{}, reset_time_{}, generation_{}, replay_next_{};
    bool open_loss_{}, tcp_replay_{};
    RecoveryQueue queue_;
    std::array<typename Incremental::GroupMDEntries, 16> staged_;

    // Snapshot feed.
    std::uint32_t snapshot_expected_{};
    std::uint32_t snapshot_miss_run_{};
    Seen snapshot_seen_[kSnapshotSeen]{}; // recently processed snapshot packets
    std::uint32_t cycle_id_{1};
    std::uint32_t epoch_cycle_{1}; // cycle in flight at the last loss (or at start)
    bool cycle_clean_{}, cycle_has_snapshot_{};
    bool fragment_active_{};
    bool fragment_use_{}, fragment_confirm_{};
    std::uint32_t fragment_rpt_{};
    std::uint32_t fragment_slot_{};
};

// The four order and trade streams.
template <class Sink> using CurrencyOrders = Stream<X_OLR_CURR, W_OLS_CURR, Sink>;
template <class Sink> using CurrencyTrades = Stream<X_TLR_CURR, W_TLS_CURR, Sink>;
template <class Sink> using EquityOrders = Stream<X_OLR_FOND, W_OLS_FOND, Sink>;
template <class Sink> using EquityTrades = Stream<X_TLR_FOND, W_TLS_FOND, Sink>;

} // namespace moex::fast::asts
