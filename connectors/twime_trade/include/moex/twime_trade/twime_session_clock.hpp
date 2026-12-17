#pragma once

#include <cstdint>

namespace moex::twime_trade {

// The session's time base: milliseconds that only move forward when the owner advances them.
//
// The session never reads the system clock itself, which keeps its timing deterministic. The live runner
// sets the clock to wall-clock time once at start and then advances it from a monotonic source; tests and
// synthetic scenarios advance it by hand.
class TwimeSessionClock {
  public:
    explicit TwimeSessionClock(std::uint64_t now_ms = 0) noexcept : now_ms_(now_ms) {}

    [[nodiscard]] std::uint64_t now_ms() const noexcept {
        return now_ms_;
    }

    [[nodiscard]] std::uint64_t now_ns() const noexcept {
        return now_ms_ * 1'000'000ULL;
    }

    void advance(std::uint64_t milliseconds) noexcept {
        now_ms_ += milliseconds;
    }

  private:
    std::uint64_t now_ms_{0};
};

} // namespace moex::twime_trade
