#pragma once

// Common receipt and readiness evidence for both receive-only FAST runners.
#include "moex/fast/fast_udp.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <optional>
#include <string_view>
#include <utility>

namespace fast_run {

inline std::uint64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

template <class T> bool number(std::string_view text, T& out) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    return error == std::errc{} && end == text.data() + text.size();
}

struct RunLimits {
    unsigned seconds{};
    std::int64_t stop_epoch{};

    bool deadline_reached() const {
        if (!stop_epoch)
            return false;
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return std::chrono::floor<std::chrono::seconds>(now).count() >= stop_epoch;
    }

    const char* stop_reason(bool ok, bool signalled, std::uint64_t elapsed_ns) const {
        if (!ok)
            return "io_error";
        if (deadline_reached())
            return "deadline";
        if (signalled)
            return "signal";
        if (seconds && elapsed_ns >= std::uint64_t{seconds} * 1'000'000'000ull)
            return "seconds";
        return nullptr;
    }
};

struct Feed {
    std::string_view role; // points into argv
    moex::fast::UdpEndpoint endpoint;
    bool snapshot() const {
        return role.starts_with("--snap");
    }
};

inline bool add_feed(std::vector<Feed>& feeds, std::string_view role, const char* text) {
    moex::fast::UdpEndpoint endpoint;
    if (!moex::fast::parse_endpoint(text, endpoint))
        return false;
    for (const Feed& feed : feeds)
        if (feed.role == role || (feed.endpoint.group == endpoint.group && feed.endpoint.port == endpoint.port &&
                                  feed.endpoint.source == endpoint.source))
            return false;
    feeds.push_back({role, std::move(endpoint)});
    return true;
}

struct Health {
    std::size_t instruments{}, unsynced{};
    std::uint64_t applied{}, malformed{}, unknown_templates{}, unkeyed{}, gaps{}, instrument_gaps{}, dropped{};
    std::uint64_t unknown_changes{}, unknown_deletes{}, rejected{};
    std::uint64_t dormant{}, market{}, precision{}, snapshot_packets{};
    bool needs_snapshot{}, waiting_for_gap{}, batch_complete{true}, ladder_required{}, ladder_printed{},
        watched_synced{};
};

class Receipt {
  public:
    explicit Receipt(const std::vector<Feed>& feeds, bool verify)
        : feeds_(feeds), received_(feeds.size()), last_packet_ns_(feeds.size()), verify_(verify) {}

    bool open(std::string_view interface) {
        for (auto feed : feeds_) {
            feed.endpoint.interface = interface;
            int index = receiver_.add(feed.endpoint);
            if (index < 0)
                return io_error();
            std::printf("socket %.*s %s:%u rcvbuf=%d\n", static_cast<int>(feed.role.size() - 2), feed.role.data() + 2,
                        feed.endpoint.group.c_str(), feed.endpoint.port, receiver_.receive_buffer(index));
        }
        std::fflush(stdout);
        return true;
    }

    template <class Stream> bool poll(Stream& stream, bool spin) {
        int result = receiver_.poll(spin ? 0 : 1, [&](int index, const std::uint8_t* data, std::size_t size) {
            if (verify_ && !received_[index] && !feeds_[index].snapshot() && !stream.valid_incremental_copy(data, size))
                ++invalid_first_incrementals_;
            ++received_[index];
            last_packet_ns_[index] = now_ns();
            if (feeds_[index].snapshot())
                stream.on_snapshot(data, size);
            else
                stream.on_incremental(data, size, last_packet_ns_[index]);
        });
        return result >= 0 || io_error();
    }

    template <class Stream> bool update(Stream& stream, std::uint64_t now, bool publishable) {
        // The stream's reorder timer declares losses. An open fragment alone can
        // last arbitrarily long on a quiet feed while the book stays in sync.
        if (!stream.instruments() || stream.needs_snapshot() || stream.unsynced()) {
            synced_since_.reset();
        } else {
            // Every instrument is whole, whether or not an update has been applied yet.
            // On a quiet feed this can come long before first_sync_ms.
            if (!book_synced_ms_)
                book_synced_ms_ = (now - started_) / 1'000'000;
            // first_sync_ms and the continuous clock also need an applied update.
            if (publishable) {
                if (!first_sync_ms_)
                    first_sync_ms_ = (now - started_) / 1'000'000;
                if (!synced_since_)
                    synced_since_ = now;
            }
        }
        if (snapshots_joined_ == stream.needs_snapshot() || (!stream.needs_snapshot() && !stream.instruments()))
            return true;
        if (verify_ && !stream.needs_snapshot()) {
            for (std::size_t i = 0; i < feeds_.size(); ++i)
                if (feeds_[i].snapshot() && !received_[i])
                    return true; // Keep listening for a slower B leg during a verified run.
        }
        for (std::size_t i = 0; i < feeds_.size(); ++i)
            if (feeds_[i].snapshot() && !receiver_.set_joined(static_cast<int>(i), stream.needs_snapshot()))
                return io_error(); // Each receiver socket retains its acknowledged membership.
        snapshots_joined_ = stream.needs_snapshot();
        return true;
    }

    void print_datagrams() const {
        std::printf("  datagrams");
        for (std::size_t i = 0; i < feeds_.size(); ++i)
            std::printf(" %s:%u=%" PRIu64, feeds_[i].endpoint.group.c_str(), feeds_[i].endpoint.port, received_[i]);
        std::putchar('\n');
    }

    const char* snapshot_status() const {
        if (!io_ok_)
            return "error";
        return snapshots_joined_ ? "joined" : "left";
    }

    // Runner exit status: 0 PASS, kIdleExit IDLE, 1 anything else.
    static constexpr int kIdleExit = 3; // 2 is left to usage errors

    int finish(const Health& h, bool verify, const char* stop_reason) const {
        const bool dual_feed =
            feeds_.size() == 4 && std::all_of(received_.begin(), received_.end(), [](auto n) { return n > 0; });
        // Both legs heard, every instrument whole at the end, and nothing wrong seen.
        const bool clean = io_ok_ && dual_feed && !invalid_first_incrementals_ && h.instruments && h.batch_complete &&
                           !h.needs_snapshot && !h.waiting_for_gap && !h.unsynced && !h.malformed &&
                           !h.unknown_templates && !h.unkeyed && !h.unknown_changes && !h.unknown_deletes &&
                           !h.rejected && !h.precision;
        const bool healthy =
            clean && h.applied && first_sync_ms_ && (!h.ladder_required || (h.ladder_printed && h.watched_synced));
        // IDLE: the same, except the market sent no update to apply, so the run proves the
        // book was built and held but not that live updates decode. Not a pass. An empty
        // book prints no ladder, so only the watched instrument's sync is required.
        const bool idle =
            !healthy && clean && !h.applied && book_synced_ms_ && (!h.ladder_required || h.watched_synced);
        std::printf(
            "RESULT {\"verdict\":\"%s\",\"stop_reason\":\"%s\",\"io_ok\":%s,\"all_four_legs\":%s,\"first_sync_ms\":",
            healthy ? "PASS"
            : idle  ? "IDLE"
                    : "FAIL",
            stop_reason, io_ok_ ? "true" : "false", dual_feed ? "true" : "false");
        print_ms(first_sync_ms_);
        std::fputs(",\"book_synced_ms\":", stdout);
        print_ms(book_synced_ms_);
        std::printf(
            ",\"applied\":%" PRIu64 ",\"instruments\":%zu,\"unsynced\":%zu,\"needs_snapshot\":%s,"
            "\"malformed\":%" PRIu64 ",\"unknown_templates\":%" PRIu64 ",\"unkeyed\":%" PRIu64 ",\"gaps\":%" PRIu64
            ",\"instrument_gaps\":%" PRIu64 ",\"queue_dropped\":%" PRIu64 ",\"unknown_changes\":%" PRIu64
            ",\"unknown_deletes\":%" PRIu64 ",\"rejected\":%" PRIu64
            ",\"batch_complete\":%s,\"ladder_required\":%s,\"ladder_printed\":%s,\"watched_synced\":%s,\"feeds\":{",
            h.applied, h.instruments, h.unsynced, h.needs_snapshot ? "true" : "false", h.malformed, h.unknown_templates,
            h.unkeyed, h.gaps, h.instrument_gaps, h.dropped, h.unknown_changes, h.unknown_deletes, h.rejected,
            h.batch_complete ? "true" : "false", h.ladder_required ? "true" : "false",
            h.ladder_printed ? "true" : "false", h.watched_synced ? "true" : "false");
        const auto finished = now_ns();
        for (std::size_t i = 0; i < feeds_.size(); ++i) {
            std::printf("%s\"%.*s\":{\"datagrams\":%" PRIu64 ",\"rcvbuf\":%d,\"joined\":%s,\"last_datagram_age_ms\":",
                        i ? "," : "", static_cast<int>(feeds_[i].role.size() - 2), feeds_[i].role.data() + 2,
                        received_[i], receiver_.receive_buffer(static_cast<int>(i)),
                        receiver_.joined(static_cast<int>(i)) ? "true" : "false");
            if (received_[i])
                std::printf("%" PRIu64 "}", (finished - last_packet_ns_[i]) / std::uint64_t{1'000'000});
            else
                std::fputs("null}", stdout);
        }
        std::printf("},\"invalid_first_incrementals\":%" PRIu64 ",\"waiting_for_gap\":%s,\"final_sync_ms\":%" PRIu64
                    ",\"snapshot_packets\":%" PRIu64 ",\"outside_levels\":{\"dormant\":%" PRIu64 ",\"market\":%" PRIu64
                    ",\"precision\":%" PRIu64 "}}\n",
                    invalid_first_incrementals_, h.waiting_for_gap ? "true" : "false",
                    synced_since_ ? (finished - *synced_since_) / std::uint64_t{1'000'000} : std::uint64_t{0},
                    h.snapshot_packets, h.dormant, h.market, h.precision);
        if (io_ok_ && h.applied && (!verify || healthy))
            return 0;
        return idle ? kIdleExit : 1;
    }

    [[nodiscard]] std::optional<std::uint64_t> synced_since() const {
        return synced_since_;
    }
    [[nodiscard]] std::optional<std::uint64_t> first_sync_ms() const {
        return first_sync_ms_;
    }
    [[nodiscard]] std::optional<std::uint64_t> book_synced_ms() const {
        return book_synced_ms_;
    }
    [[nodiscard]] std::uint64_t started() const {
        return started_;
    }

  private:
    static void print_ms(const std::optional<std::uint64_t>& ms) {
        if (ms)
            std::printf("%" PRIu64, *ms);
        else
            std::fputs("null", stdout);
    }
    bool io_error() {
        std::fprintf(stderr, "%s\n", receiver_.error().c_str());
        io_ok_ = false;
        return false;
    }

    const std::vector<Feed>& feeds_;
    std::vector<std::uint64_t> received_, last_packet_ns_;
    moex::fast::UdpReceiver receiver_;
    std::uint64_t started_{now_ns()}, invalid_first_incrementals_{};
    std::optional<std::uint64_t> first_sync_ms_, book_synced_ms_, synced_since_;
    bool verify_;
    bool snapshots_joined_{true}, io_ok_{true};
};

} // namespace fast_run
