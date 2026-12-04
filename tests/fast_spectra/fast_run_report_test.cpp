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
            throw std::runtime_error(std::string(__func__) + ":" + std::to_string(__LINE__) + ": " #condition);       \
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

// An open fragment (or a held reordered packet) for less than the grace period is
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
    REQUIRE(f.step(1, false)); // one long fragment wait, still inside the grace period
    REQUIRE(f.step(899, false));
    REQUIRE(f.step(1, true));
    REQUIRE(f.receipt.synced_since() == since);
}

// Nothing complete to publish for longer than the grace period does restart the clock,
// from the moment publication resumes.
void long_hold_restarts_clock() {
    Fixture f;
    REQUIRE(f.step(10, true));
    const auto since = f.receipt.synced_since();
    REQUIRE(f.step(1, false));
    REQUIRE(f.step(600, false));
    REQUIRE(f.receipt.synced_since() == since);
    REQUIRE(f.step(600, false)); // 1.2 s on hold
    REQUIRE(!f.receipt.synced_since());
    REQUIRE(f.step(5, true));
    REQUIRE(f.receipt.synced_since() && *f.receipt.synced_since() == f.t);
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

// No instruments is never synced.
void empty_stream_is_not_synced() {
    Fixture f;
    f.stream.instrument_count = 0;
    REQUIRE(f.step(10, true));
    REQUIRE(!f.receipt.first_sync_ms() && !f.receipt.synced_since());
}

} // namespace

int main() {
    try {
        brief_hold_keeps_clock();
        long_hold_restarts_clock();
        lost_sync_restarts_clock();
        first_sync_needs_publication();
        empty_stream_is_not_synced();
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "fast_run_report_test passed\n";
    return EXIT_SUCCESS;
}
