// The continuous-sync clock in the runners' receipt must survive the brief
// "nothing complete to publish" moments of normal traffic: a Spectra runner polled
// between two fragments of one message, or an ASTS runner holding a reordered packet.
#include "fast_run_report.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

#define REQUIRE(condition)                                                                                             \
    do {                                                                                                               \
        if (!(condition))                                                                                              \
            throw std::runtime_error(std::string(__func__) + ":" + std::to_string(__LINE__) + ": " #condition);        \
    } while (false)

// Only what Receipt::update reads from a stream.
struct FakeStream {
    std::size_t instrument_count{3}, unsynced_count{};
    bool snapshot_needed{};
    std::size_t instruments() const {
        return instrument_count;
    }
    std::size_t unsynced() const {
        return unsynced_count;
    }
    bool needs_snapshot() const {
        return snapshot_needed;
    }
};

constexpr std::uint64_t kMs = 1'000'000ull;
using Receipt = fast_run::Receipt;

struct Fixture {
    std::vector<fast_run::Feed> feeds;
    Receipt receipt{feeds, true};
    FakeStream stream;
    std::uint64_t t{receipt.started()};
    bool step(std::uint64_t ms, bool publishable) {
        t += ms * kMs;
        return receipt.update(stream, t, publishable);
    }
};

// An open fragment (or a held reordered packet) is
// ordinary traffic: the clock keeps its original start.
void brief_hold_keeps_clock() {
    Fixture f;
    REQUIRE(f.step(10, true));
    const auto since = f.receipt.synced_since();
    REQUIRE(since && *since == f.t);
    for (int i = 0; i < 500; ++i) { // a busy feed: alternating mid-message and complete polls
        REQUIRE(f.step(1, false));
        REQUIRE(f.step(1, true));
    }
    REQUIRE(f.step(1, false));
    REQUIRE(f.step(899, false));
    REQUIRE(f.step(1, true));
    REQUIRE(f.receipt.synced_since() == since);
}

// A quiet feed may leave a healthy incremental message open across many polls.
void long_fragment_keeps_clock() {
    Fixture f;
    REQUIRE(f.step(10, true));
    const auto since = f.receipt.synced_since();
    REQUIRE(since && *since == f.t);
    REQUIRE(f.step(1, false));
    REQUIRE(f.step(5000, false));
    REQUIRE(f.receipt.synced_since() == since);
    REQUIRE(f.step(1, true));
    REQUIRE(f.receipt.synced_since() == since);
}

// A real loss of sync restarts the clock at once, whatever the publish state.
void lost_sync_restarts_clock() {
    Fixture f;
    REQUIRE(f.step(10, true));
    f.stream.unsynced_count = 1;
    REQUIRE(f.step(1, true));
    REQUIRE(!f.receipt.synced_since());
    f.stream.unsynced_count = 0;
    REQUIRE(f.step(1, true));
    const auto since = f.receipt.synced_since();
    REQUIRE(since && *since == f.t);
    f.stream.snapshot_needed = true;
    REQUIRE(f.step(1, false));
    REQUIRE(!f.receipt.synced_since());
    f.stream.snapshot_needed = false;
    REQUIRE(f.step(1, false)); // synced again but mid-message: not yet counted
    REQUIRE(!f.receipt.synced_since());
    REQUIRE(f.step(1, true));
    REQUIRE(f.receipt.synced_since() && *f.receipt.synced_since() == f.t);
}

// First sync still needs a publishable moment: a fully synced stream that has
// applied nothing yet, or is mid-message, is not counted.
void first_sync_needs_publication() {
    Fixture f;
    REQUIRE(f.step(10, false));
    REQUIRE(f.step(2000, false));
    REQUIRE(!f.receipt.first_sync_ms() && !f.receipt.synced_since());
    REQUIRE(f.step(5, true));
    REQUIRE(f.receipt.first_sync_ms() && *f.receipt.first_sync_ms() == 2015);
    REQUIRE(f.step(10, false));
    REQUIRE(*f.receipt.first_sync_ms() == 2015);
}

// A quiet feed: the book is whole long before the first update is applied. The receipt
// records both moments, and the book time is not moved by later losses.
void quiet_feed_reports_book_sync() {
    Fixture f;
    REQUIRE(f.step(34, false));
    REQUIRE(f.receipt.book_synced_ms() && *f.receipt.book_synced_ms() == 34);
    REQUIRE(!f.receipt.first_sync_ms() && !f.receipt.synced_since());
    REQUIRE(f.step(2000, false));
    REQUIRE(f.step(5, true));
    REQUIRE(*f.receipt.first_sync_ms() == 2039 && *f.receipt.book_synced_ms() == 34);
    f.stream.unsynced_count = 1;
    REQUIRE(f.step(1, true));
    f.stream.unsynced_count = 0;
    REQUIRE(f.step(1, true));
    REQUIRE(*f.receipt.book_synced_ms() == 34);
}

// No instruments is never synced.
void empty_stream_is_not_synced() {
    Fixture f;
    f.stream.instrument_count = 0;
    REQUIRE(f.step(10, true));
    REQUIRE(!f.receipt.first_sync_ms() && !f.receipt.synced_since() && !f.receipt.book_synced_ms());
    f.stream.instrument_count = 3;
    f.stream.unsynced_count = 1;
    REQUIRE(f.step(10, false));
    REQUIRE(!f.receipt.book_synced_ms());
}

} // namespace

int main() {
    try {
        brief_hold_keeps_clock();
        long_fragment_keeps_clock();
        lost_sync_restarts_clock();
        first_sync_needs_publication();
        quiet_feed_reports_book_sync();
        empty_stream_is_not_synced();
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "fast_run_report_test passed\n";
    return EXIT_SUCCESS;
}
