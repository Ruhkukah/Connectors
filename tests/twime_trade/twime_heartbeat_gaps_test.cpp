#include "moex/twime_trade/twime_heartbeat_gaps.hpp"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {
void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
} // namespace

int main() {
    try {
        moex::twime_trade::TwimeHeartbeatGaps gaps;
        // Counter 0 at the start; heartbeats seen at 500, 1000, 1500, 2600 (a late one), 3100 ms; polls between.
        std::uint64_t counter = 0;
        for (std::uint64_t t = 0; t <= 3200; t += 10) {
            if (t == 500 || t == 1000 || t == 1500 || t == 2600 || t == 3100) {
                ++counter;
            }
            gaps.observe(t, counter);
        }
        require(gaps.count() == 4, "four gaps between five heartbeats, got " + std::to_string(gaps.count()));
        require(gaps.max_ms() == 1100,
                "the late heartbeat makes the largest gap, got " + std::to_string(gaps.max_ms()));
        require(gaps.count_above(900) == 1, "one gap above 900 ms");
        require(gaps.percentile_ms(0.5) == 500, "median 500 ms, got " + std::to_string(gaps.percentile_ms(0.5)));
        require(gaps.percentile_ms(0.99) == 1100, "p99 is the late gap");

        moex::twime_trade::TwimeHeartbeatGaps empty;
        empty.observe(0, 7);
        empty.observe(10, 7);
        require(empty.count() == 0 && empty.max_ms() == 0 && empty.percentile_ms(0.99) == 0, "no heartbeat, no gap");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
